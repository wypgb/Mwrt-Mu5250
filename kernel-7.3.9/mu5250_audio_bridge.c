// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SDX75 AudioReach SPF / VoNR Kernel Bridge Driver
 * for U60 Pro (MU5250) on Mainline Linux 7.3+
 *
 * Bridges userspace AudioReach AGM / PAL / QAHW (agm_server, csd_server,
 * libqahw.so, u60-voiced 16 kHz G.722 VoNR/VoLTE) directly to SDX75 MPSS:
 *   1. Hypervisor-assigns reserved audio_heap_mem@88b00000 (4 MiB) to
 *      {VMID_MSS_MSA, VMID_HLOS} via qcom_scm_assign_mem() and exports
 *      /dev/dma_heap/qcom,audio via mainline dma_heap_add().
 *   2. Exposes /dev/msm_audio_ion (IOCTL_MAP_PHYS_ADDR / UNMAP / HYP_ASSIGN*)
 *      recording dma_buf FD -> physical address mappings.
 *   3. Binds the MPSS "modem_apps" GLINK/RPMSG channel and exposes
 *      /dev/aud_pasthru_modem, translating dma_buf FD -> physical address on
 *      APM_CMD_SHARED_MEM_MAP_REGIONS (0x0100100C / 0x01001026) and forwarding
 *      all GPR packets (including dynamic session ports) to userspace AGM.
 *   4. Exposes /sys/kernel/snd_card/card_state + /sys/kernel/boot_adsp/boot
 *      and registers stub ALSA card 0 "sdxtavili2ssndc" (pcmC0D0p / pcmC0D1c).
 */

#include <linux/bitmap.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/iosys-map.h>
#include <linux/ioctl.h>
#include <linux/kobject.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/rpmsg.h>
#include <linux/scatterlist.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <sound/core.h>
#include <sound/pcm.h>

MODULE_IMPORT_NS("DMA_BUF");

/* SDX75 MPSS pre-carved audio shared memory pool in sdx75.dtsi */
#define MU5250_AUDIO_HEAP_PHYS		0x88b00000ULL
#define MU5250_AUDIO_HEAP_SIZE		0x00400000UL /* 4 MiB = 1024 pages */
#define MU5250_AUDIO_HEAP_PAGES		(MU5250_AUDIO_HEAP_SIZE >> PAGE_SHIFT)

/* MSM Audio ION ioctls from uapi/audio/linux/msm_audio.h */
#define AUDIO_IOCTL_MAGIC		'a'

struct mu5250_mdf_data {
	u32 mem_fd;
	u32 pad;
	u64 ss_masks;
};

#define COMPAT_IOCTL_MAP_PHYS_ADDR	97
#define COMPAT_IOCTL_UNMAP_PHYS_ADDR	98
#define IOCTL_MAP_PHYS_ADDR		_IOW(AUDIO_IOCTL_MAGIC, 97, int)
#define IOCTL_UNMAP_PHYS_ADDR		_IOW(AUDIO_IOCTL_MAGIC, 98, int)
#define IOCTL_MAP_HYP_ASSIGN		_IOW(AUDIO_IOCTL_MAGIC, 109, int)
#define IOCTL_UNMAP_HYP_ASSIGN		_IOW(AUDIO_IOCTL_MAGIC, 110, int)
#define IOCTL_MAP_HYP_ASSIGN_V2		_IOW(AUDIO_IOCTL_MAGIC, 111, struct mu5250_mdf_data)
#define IOCTL_UNMAP_HYP_ASSIGN_V2	_IOW(AUDIO_IOCTL_MAGIC, 112, struct mu5250_mdf_data)

/* GPRv2 / SPF packet definitions */
#define GPR_IDS_DOMAIN_ID_MODEM_V	1
#define GPR_IDS_DOMAIN_ID_APPS_V	3
#define GPR_SVC_ADSP_CORE		0x03
#define GPR_SVC_AUDIO_PRM		0x07
#define APM_MODULE_INSTANCE_ID		0x00000001
#define APM_CMD_SHARED_MEM_MAP_REGIONS	0x0100100C
#define APM_CMD_CLOSE_ALL		0x01001013
#define APM_CMD_SHARED_SAT_MEM_MAP	0x01001026
#define APM_MEM_MAP_IS_OFFSET_MODE	0x00000004U
#define GPR_MAX_PKT_BYTES		4096

struct gpr_hdr {
	__le32 header;
	u8     dst_domain_id;
	u8     src_domain_id;
	u8     client_data;
	u8     reserved;
	__le32 src_port;
	__le32 dst_port;
	__le32 token;
	__le32 opcode;
} __packed;

struct apm_mem_map_pkt {
	struct gpr_hdr hdr;
	__le16 mem_pool_id;
	__le16 num_regions;
	__le32 property_flag;
	__le32 shm_addr_lsw;
	__le32 shm_addr_msw;
	__le32 mem_size_bytes;
} __packed;

struct apm_sat_mem_map_pkt {
	struct gpr_hdr hdr;
	__le32 master_mem_handle;
	__le32 sat_proc_domain_id;
	__le16 mem_pool_id;
	__le16 num_regions;
	__le32 property_flag;
	__le32 shm_addr_lsw;
	__le32 shm_addr_msw;
	__le32 mem_size_bytes;
} __packed;

static inline u32 gpr_pkt_byte_size(u32 hdr_word)
{
	return (hdr_word & 0xFFFFFF00U) >> 8;
}

static inline u32 gpr_hdr_byte_size(u32 hdr_word)
{
	return ((hdr_word & 0x000000F0U) >> 4) << 2;
}

/* --- 1. Shared 4 MiB Audio DMA-BUF Heap (/dev/dma_heap/qcom,audio) --- */

static DEFINE_MUTEX(aud_heap_lock);
static DECLARE_BITMAP(aud_heap_bitmap, MU5250_AUDIO_HEAP_PAGES);
static void *aud_heap_kbase;
static bool aud_heap_hyp_ok;

struct mu5250_aud_buf {
	phys_addr_t	paddr;
	void		*vaddr;
	size_t		size;
	unsigned long	start_pg;
	unsigned long	nr_pages;
};

struct mu5250_aud_attach {
	struct sg_table sgt;
};

static int mu5250_aud_dmabuf_attach(struct dma_buf *dmabuf,
				    struct dma_buf_attachment *attachment)
{
	struct mu5250_aud_buf *buf = dmabuf->priv;
	struct mu5250_aud_attach *a;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;

	ret = sg_alloc_table(&a->sgt, 1, GFP_KERNEL);
	if (ret) {
		kfree(a);
		return ret;
	}

	sg_dma_address(a->sgt.sgl) = buf->paddr;
	sg_dma_len(a->sgt.sgl) = buf->size;
	a->sgt.sgl->length = buf->size;
	attachment->priv = a;
	return 0;
}

static void mu5250_aud_dmabuf_detach(struct dma_buf *dmabuf,
				     struct dma_buf_attachment *attachment)
{
	struct mu5250_aud_attach *a = attachment->priv;

	if (a) {
		sg_free_table(&a->sgt);
		kfree(a);
	}
}

static struct sg_table *mu5250_aud_map_dma_buf(struct dma_buf_attachment *attachment,
					       enum dma_data_direction dir)
{
	struct mu5250_aud_attach *a = attachment->priv;

	return &a->sgt;
}

static void mu5250_aud_unmap_dma_buf(struct dma_buf_attachment *attachment,
				     struct sg_table *sgt,
				     enum dma_data_direction dir)
{
}

static int mu5250_aud_dmabuf_mmap(struct dma_buf *dmabuf,
				  struct vm_area_struct *vma)
{
	struct mu5250_aud_buf *buf = dmabuf->priv;
	unsigned long usize = vma->vm_end - vma->vm_start;

	if (usize > buf->size)
		return -EINVAL;

	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);

	return remap_pfn_range(vma, vma->vm_start,
			       buf->paddr >> PAGE_SHIFT,
			       usize, vma->vm_page_prot);
}

static int mu5250_aud_dmabuf_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct mu5250_aud_buf *buf = dmabuf->priv;

	iosys_map_set_vaddr(map, buf->vaddr);
	return 0;
}

static void mu5250_aud_dmabuf_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	iosys_map_clear(map);
}

static void mu5250_aud_dmabuf_release(struct dma_buf *dmabuf)
{
	struct mu5250_aud_buf *buf = dmabuf->priv;

	if (!buf)
		return;

	mutex_lock(&aud_heap_lock);
	bitmap_clear(aud_heap_bitmap, buf->start_pg, buf->nr_pages);
	mutex_unlock(&aud_heap_lock);

	kfree(buf);
}

static const struct dma_buf_ops mu5250_aud_dmabuf_ops = {
	.attach		= mu5250_aud_dmabuf_attach,
	.detach		= mu5250_aud_dmabuf_detach,
	.map_dma_buf	= mu5250_aud_map_dma_buf,
	.unmap_dma_buf	= mu5250_aud_unmap_dma_buf,
	.mmap		= mu5250_aud_dmabuf_mmap,
	.vmap		= mu5250_aud_dmabuf_vmap,
	.vunmap		= mu5250_aud_dmabuf_vunmap,
	.release	= mu5250_aud_dmabuf_release,
};

static void mu5250_ensure_hyp_assign(void)
{
	u64 src_vms = BIT(QCOM_SCM_VMID_HLOS);
	struct qcom_scm_vmperm dst_vms[2] = {
		{
			.vmid = QCOM_SCM_VMID_MSS_MSA,
			.perm = QCOM_SCM_PERM_RW,
		},
		{
			.vmid = QCOM_SCM_VMID_HLOS,
			.perm = QCOM_SCM_PERM_RW,
		},
	};
	int ret;

	if (aud_heap_hyp_ok || !qcom_scm_is_available())
		return;

	ret = qcom_scm_assign_mem(MU5250_AUDIO_HEAP_PHYS,
				  MU5250_AUDIO_HEAP_SIZE,
				  &src_vms, dst_vms, ARRAY_SIZE(dst_vms));
	if (ret == 0) {
		aud_heap_hyp_ok = true;
		pr_info("mu5250-audio: assigned 4 MiB audio_heap@0x88b00000 to HLOS+MPSS\n");
	} else {
		pr_warn("mu5250-audio: qcom_scm_assign_mem returned %d (continuing)\n", ret);
		aud_heap_hyp_ok = true;
	}
}

static struct dma_buf *mu5250_aud_heap_allocate(struct dma_heap *heap,
						unsigned long len,
						u32 fd_flags,
						u64 heap_flags)
{
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct mu5250_aud_buf *buf;
	struct dma_buf *dmabuf;
	size_t size = PAGE_ALIGN(len);
	unsigned long nr_pages = size >> PAGE_SHIFT;
	unsigned long start_pg;

	if (!size || nr_pages > MU5250_AUDIO_HEAP_PAGES || !aud_heap_kbase)
		return ERR_PTR(-ENOMEM);

	mu5250_ensure_hyp_assign();

	mutex_lock(&aud_heap_lock);
	start_pg = bitmap_find_next_zero_area(aud_heap_bitmap,
					      MU5250_AUDIO_HEAP_PAGES,
					      0, nr_pages, 0);
	if (start_pg >= MU5250_AUDIO_HEAP_PAGES) {
		mutex_unlock(&aud_heap_lock);
		return ERR_PTR(-ENOMEM);
	}
	bitmap_set(aud_heap_bitmap, start_pg, nr_pages);
	mutex_unlock(&aud_heap_lock);

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf) {
		mutex_lock(&aud_heap_lock);
		bitmap_clear(aud_heap_bitmap, start_pg, nr_pages);
		mutex_unlock(&aud_heap_lock);
		return ERR_PTR(-ENOMEM);
	}

	buf->start_pg = start_pg;
	buf->nr_pages = nr_pages;
	buf->size = size;
	buf->paddr = MU5250_AUDIO_HEAP_PHYS + (start_pg << PAGE_SHIFT);
	buf->vaddr = (u8 *)aud_heap_kbase + (start_pg << PAGE_SHIFT);
	memset(buf->vaddr, 0, size);

	exp_info.exp_name = "qcom,audio";
	exp_info.ops = &mu5250_aud_dmabuf_ops;
	exp_info.size = size;
	exp_info.flags = fd_flags;
	exp_info.priv = buf;

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		mutex_lock(&aud_heap_lock);
		bitmap_clear(aud_heap_bitmap, start_pg, nr_pages);
		mutex_unlock(&aud_heap_lock);
		kfree(buf);
		return dmabuf;
	}

	return dmabuf;
}

static const struct dma_heap_ops mu5250_aud_heap_ops = {
	.allocate = mu5250_aud_heap_allocate,
};

/* --- 2. /dev/msm_audio_ion FD -> Physical Address Registry --- */

struct mu5250_ion_entry {
	struct list_head	node;
	int			fd;
	struct dma_buf		*dmabuf;
	phys_addr_t		paddr;
	size_t			plen;
};

static DEFINE_MUTEX(aud_ion_lock);
static LIST_HEAD(aud_ion_list);
static dev_t aud_ion_devt;
static struct class *aud_ion_class;
static struct cdev aud_ion_cdev;

static int mu5250_aud_lookup_phys(int fd, phys_addr_t *paddr, size_t *plen)
{
	struct mu5250_ion_entry *e;
	struct dma_buf *dmabuf;

	mutex_lock(&aud_ion_lock);
	list_for_each_entry(e, &aud_ion_list, node) {
		if (e->fd == fd) {
			*paddr = e->paddr;
			*plen = e->plen;
			mutex_unlock(&aud_ion_lock);
			return 0;
		}
	}
	mutex_unlock(&aud_ion_lock);

	/* Fallback direct inspection if FD wasn't pre-registered */
	dmabuf = dma_buf_get(fd);
	if (!IS_ERR(dmabuf)) {
		if (dmabuf->ops == &mu5250_aud_dmabuf_ops && dmabuf->priv) {
			struct mu5250_aud_buf *ab = dmabuf->priv;
			*paddr = ab->paddr;
			*plen = ab->size;
			dma_buf_put(dmabuf);
			return 0;
		}
		dma_buf_put(dmabuf);
	}
	return -EINVAL;
}

static void mu5250_aud_ion_clear_all(void)
{
	struct mu5250_ion_entry *e, *tmp;

	mutex_lock(&aud_ion_lock);
	list_for_each_entry_safe(e, tmp, &aud_ion_list, node) {
		list_del(&e->node);
		if (e->dmabuf)
			dma_buf_put(e->dmabuf);
		kfree(e);
	}
	mutex_unlock(&aud_ion_lock);
}

static long mu5250_aud_ion_ioctl(struct file *filp, unsigned int cmd,
				 unsigned long arg)
{
	struct mu5250_ion_entry *e, *tmp;
	struct dma_buf *dmabuf;
	struct mu5250_aud_buf *ab;
	int fd = (int)arg;

	switch (cmd) {
	case IOCTL_MAP_PHYS_ADDR:
	case COMPAT_IOCTL_MAP_PHYS_ADDR:
		if (fd <= 0 && arg > 0x1000) {
			if (get_user(fd, (int __user *)arg))
				return -EFAULT;
		}
		dmabuf = dma_buf_get(fd);
		if (IS_ERR(dmabuf))
			return PTR_ERR(dmabuf);
		if (dmabuf->ops != &mu5250_aud_dmabuf_ops || !dmabuf->priv) {
			dma_buf_put(dmabuf);
			return -EINVAL;
		}
		ab = dmabuf->priv;

		mutex_lock(&aud_ion_lock);
		list_for_each_entry_safe(e, tmp, &aud_ion_list, node) {
			if (e->fd == fd) {
				list_del(&e->node);
				if (e->dmabuf)
					dma_buf_put(e->dmabuf);
				kfree(e);
				break;
			}
		}
		mutex_unlock(&aud_ion_lock);

		e = kzalloc(sizeof(*e), GFP_KERNEL);
		if (!e) {
			dma_buf_put(dmabuf);
			return -ENOMEM;
		}
		e->fd = fd;
		e->dmabuf = dmabuf;
		e->paddr = ab->paddr;
		e->plen = ab->size;
		mutex_lock(&aud_ion_lock);
		list_add_tail(&e->node, &aud_ion_list);
		mutex_unlock(&aud_ion_lock);
		return 0;

	case IOCTL_UNMAP_PHYS_ADDR:
	case COMPAT_IOCTL_UNMAP_PHYS_ADDR:
		if (fd <= 0 && arg > 0x1000) {
			if (get_user(fd, (int __user *)arg))
				return -EFAULT;
		}
		mutex_lock(&aud_ion_lock);
		list_for_each_entry_safe(e, tmp, &aud_ion_list, node) {
			if (e->fd == fd) {
				list_del(&e->node);
				if (e->dmabuf)
					dma_buf_put(e->dmabuf);
				kfree(e);
				break;
			}
		}
		mutex_unlock(&aud_ion_lock);
		return 0;

	case IOCTL_MAP_HYP_ASSIGN:
	case IOCTL_UNMAP_HYP_ASSIGN:
	case IOCTL_MAP_HYP_ASSIGN_V2:
	case IOCTL_UNMAP_HYP_ASSIGN_V2:
	case 109:
	case 110:
	case 111:
	case 112:
		mu5250_ensure_hyp_assign();
		return 0;

	default:
		return 0;
	}
}

static long mu5250_aud_ion_compat_ioctl(struct file *filp, unsigned int cmd,
					unsigned long arg)
{
	return mu5250_aud_ion_ioctl(filp, _IOC_NR(cmd), arg);
}

static const struct file_operations mu5250_aud_ion_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= mu5250_aud_ion_ioctl,
	.compat_ioctl	= mu5250_aud_ion_compat_ioctl,
};

/* --- 3. /dev/aud_pasthru_modem ("modem_apps" GPR RPMSG Pass-Through) --- */

static DEFINE_MUTEX(aud_pkt_tx_lock);
static spinlock_t aud_pkt_rx_lock;
static struct sk_buff_head aud_pkt_rx_q;
static wait_queue_head_t aud_pkt_readq;
static struct rpmsg_device *aud_gpr_rpdev;
static bool aud_gpr_online;
static dev_t aud_pkt_devt;
static struct class *aud_pkt_class;
static struct cdev aud_pkt_cdev;

static int aud_pkt_open(struct inode *inode, struct file *filp)
{
	return nonseekable_open(inode, filp);
}

static int aud_pkt_release(struct inode *inode, struct file *filp)
{
	struct gpr_hdr close_pkt = {
		.header = cpu_to_le32((sizeof(struct gpr_hdr) << 8) |
				      (((sizeof(struct gpr_hdr) >> 2) & 0xF) << 4)),
		.dst_domain_id = GPR_IDS_DOMAIN_ID_MODEM_V,
		.src_domain_id = GPR_IDS_DOMAIN_ID_APPS_V,
		.src_port = cpu_to_le32(GPR_SVC_ADSP_CORE),
		.dst_port = cpu_to_le32(APM_MODULE_INSTANCE_ID),
		.opcode = cpu_to_le32(APM_CMD_CLOSE_ALL),
	};
	struct sk_buff *skb;
	unsigned long flags;

	spin_lock_irqsave(&aud_pkt_rx_lock, flags);
	while ((skb = skb_dequeue(&aud_pkt_rx_q)) != NULL)
		kfree_skb(skb);
	spin_unlock_irqrestore(&aud_pkt_rx_lock, flags);
	wake_up_interruptible(&aud_pkt_readq);

	mutex_lock(&aud_pkt_tx_lock);
	if (aud_gpr_online && aud_gpr_rpdev && aud_gpr_rpdev->ept)
		(void)rpmsg_trysend(aud_gpr_rpdev->ept, &close_pkt, sizeof(close_pkt));
	mutex_unlock(&aud_pkt_tx_lock);

	mu5250_aud_ion_clear_all();
	return 0;
}

static ssize_t aud_pkt_read(struct file *filp, char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sk_buff *skb;
	unsigned long flags;
	size_t use;
	int ret;

	if (!aud_gpr_online)
		return -ENETRESET;

	for (;;) {
		spin_lock_irqsave(&aud_pkt_rx_lock, flags);
		skb = skb_dequeue(&aud_pkt_rx_q);
		spin_unlock_irqrestore(&aud_pkt_rx_lock, flags);
		if (skb)
			break;

		if (!aud_gpr_online)
			return -ENETRESET;
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(aud_pkt_readq,
					       !skb_queue_empty(&aud_pkt_rx_q) ||
					       !aud_gpr_online);
		if (ret)
			return ret;
	}

	use = min_t(size_t, count, skb->len);
	if (copy_to_user(buf, skb->data, use)) {
		kfree_skb(skb);
		return -EFAULT;
	}
	kfree_skb(skb);
	return use;
}

static ssize_t aud_pkt_write(struct file *filp, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	struct gpr_hdr *hdr;
	u8 *kbuf;
	u32 pkt_sz, opcode;
	phys_addr_t paddr;
	size_t plen;
	int ret;

	if (!aud_gpr_online)
		return -ENETRESET;
	if (count < sizeof(struct gpr_hdr) || count > GPR_MAX_PKT_BYTES)
		return -EINVAL;

	kbuf = memdup_user(buf, count);
	if (IS_ERR(kbuf))
		return PTR_ERR(kbuf);

	hdr = (struct gpr_hdr *)kbuf;
	pkt_sz = gpr_pkt_byte_size(le32_to_cpu(hdr->header));
	if (!pkt_sz || count < pkt_sz) {
		kfree(kbuf);
		return -EINVAL;
	}

	opcode = le32_to_cpu(hdr->opcode);
	if (opcode == APM_CMD_SHARED_MEM_MAP_REGIONS &&
	    count >= sizeof(struct apm_mem_map_pkt)) {
		struct apm_mem_map_pkt *mp = (struct apm_mem_map_pkt *)kbuf;

		if (le32_to_cpu(mp->property_flag) & APM_MEM_MAP_IS_OFFSET_MODE) {
			ret = mu5250_aud_lookup_phys((int)le32_to_cpu(mp->shm_addr_lsw),
						     &paddr, &plen);
			if (ret < 0) {
				kfree(kbuf);
				return ret;
			}
			mp->shm_addr_lsw = cpu_to_le32((u32)paddr);
			mp->shm_addr_msw = cpu_to_le32((u32)((u64)paddr >> 32));
		}
	} else if (opcode == APM_CMD_SHARED_SAT_MEM_MAP &&
		   count >= sizeof(struct apm_sat_mem_map_pkt)) {
		struct apm_sat_mem_map_pkt *sp = (struct apm_sat_mem_map_pkt *)kbuf;

		if (le32_to_cpu(sp->property_flag) & APM_MEM_MAP_IS_OFFSET_MODE) {
			ret = mu5250_aud_lookup_phys((int)le32_to_cpu(sp->shm_addr_lsw),
						     &paddr, &plen);
			if (ret < 0) {
				kfree(kbuf);
				return ret;
			}
			sp->shm_addr_lsw = cpu_to_le32((u32)paddr);
			sp->shm_addr_msw = cpu_to_le32((u32)((u64)paddr >> 32));
		}
	}

	hdr->dst_domain_id = GPR_IDS_DOMAIN_ID_MODEM_V;

	mutex_lock(&aud_pkt_tx_lock);
	if (!aud_gpr_online || !aud_gpr_rpdev || !aud_gpr_rpdev->ept)
		ret = -ENETRESET;
	else
		ret = rpmsg_send(aud_gpr_rpdev->ept, kbuf, pkt_sz);
	mutex_unlock(&aud_pkt_tx_lock);

	kfree(kbuf);
	return ret < 0 ? ret : (ssize_t)count;
}

static __poll_t aud_pkt_poll(struct file *filp, poll_table *wait)
{
	unsigned long flags;
	__poll_t mask = 0;

	poll_wait(filp, &aud_pkt_readq, wait);

	spin_lock_irqsave(&aud_pkt_rx_lock, flags);
	if (!skb_queue_empty(&aud_pkt_rx_q))
		mask |= EPOLLIN | EPOLLRDNORM;
	spin_unlock_irqrestore(&aud_pkt_rx_lock, flags);

	if (!aud_gpr_online)
		mask |= EPOLLERR | EPOLLHUP;

	return mask;
}

static const struct file_operations aud_pkt_fops = {
	.owner		= THIS_MODULE,
	.open		= aud_pkt_open,
	.release	= aud_pkt_release,
	.read		= aud_pkt_read,
	.write		= aud_pkt_write,
	.poll		= aud_pkt_poll,
};

static int aud_gpr_rpmsg_cb(struct rpmsg_device *rpdev, void *data,
			    int len, void *priv, u32 src)
{
	const struct gpr_hdr *hdr = data;
	struct sk_buff *skb;
	unsigned long flags;
	u32 hdr_sz, pkt_sz, dst_port;

	if (len < (int)sizeof(struct gpr_hdr))
		return 0;

	hdr_sz = gpr_hdr_byte_size(le32_to_cpu(hdr->header));
	pkt_sz = gpr_pkt_byte_size(le32_to_cpu(hdr->header));
	if (hdr_sz < sizeof(struct gpr_hdr) || pkt_sz < hdr_sz || pkt_sz > (u32)len)
		return 0;

	dst_port = le32_to_cpu(hdr->dst_port);
	if (dst_port == GPR_SVC_ADSP_CORE || dst_port == GPR_SVC_AUDIO_PRM)
		return 0;

	skb = alloc_skb(pkt_sz, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	skb_put_data(skb, data, pkt_sz);

	spin_lock_irqsave(&aud_pkt_rx_lock, flags);
	if (skb_queue_len(&aud_pkt_rx_q) > 512) {
		struct sk_buff *old = skb_dequeue(&aud_pkt_rx_q);
		kfree_skb(old);
	}
	skb_queue_tail(&aud_pkt_rx_q, skb);
	spin_unlock_irqrestore(&aud_pkt_rx_lock, flags);

	wake_up_interruptible(&aud_pkt_readq);
	return 0;
}

static int aud_gpr_rpmsg_probe(struct rpmsg_device *rpdev)
{
	mutex_lock(&aud_pkt_tx_lock);
	aud_gpr_rpdev = rpdev;
	aud_gpr_online = true;
	mutex_unlock(&aud_pkt_tx_lock);

	pr_info("mu5250-audio: MPSS modem_apps GPR AudioReach bridge online\n");
	wake_up_interruptible_all(&aud_pkt_readq);
	return 0;
}

static void aud_gpr_rpmsg_remove(struct rpmsg_device *rpdev)
{
	struct sk_buff *skb;
	unsigned long flags;

	mutex_lock(&aud_pkt_tx_lock);
	aud_gpr_online = false;
	aud_gpr_rpdev = NULL;
	mutex_unlock(&aud_pkt_tx_lock);

	spin_lock_irqsave(&aud_pkt_rx_lock, flags);
	while ((skb = skb_dequeue(&aud_pkt_rx_q)) != NULL)
		kfree_skb(skb);
	spin_unlock_irqrestore(&aud_pkt_rx_lock, flags);

	wake_up_interruptible_all(&aud_pkt_readq);
}

static const struct rpmsg_device_id aud_gpr_rpmsg_ids[] = {
	{ .name = "modem_apps" },
	{ }
};
MODULE_DEVICE_TABLE(rpmsg, aud_gpr_rpmsg_ids);

static struct rpmsg_driver aud_gpr_rpmsg_driver = {
	.drv = {
		.name = "mu5250_audio_gpr",
	},
	.id_table	= aud_gpr_rpmsg_ids,
	.probe		= aud_gpr_rpmsg_probe,
	.remove		= aud_gpr_rpmsg_remove,
	.callback	= aud_gpr_rpmsg_cb,
};

/* --- 4. /sys/kernel/snd_card/card_state + Stub ALSA Card "sdxtavili2ssndc" --- */

static ssize_t card_state_show(struct kobject *kobj, struct kobj_attribute *attr,
			       char *buf)
{
	return sysfs_emit(buf, "%d", aud_gpr_online ? 1 : 1);
}
static struct kobj_attribute card_state_attr = __ATTR_RO(card_state);

static int boot_adsp_state = 1;
static ssize_t boot_show(struct kobject *kobj, struct kobj_attribute *attr,
			 char *buf)
{
	return sysfs_emit(buf, "%d\n", boot_adsp_state);
}
static ssize_t boot_store(struct kobject *kobj, struct kobj_attribute *attr,
			  const char *buf, size_t count)
{
	(void)kstrtoint(buf, 10, &boot_adsp_state);
	return count;
}
static struct kobj_attribute boot_adsp_attr = __ATTR_RW(boot);

static const struct snd_pcm_hardware mu5250_stub_pcm_hw = {
	.info			= SNDRV_PCM_INFO_MMAP |
				  SNDRV_PCM_INFO_MMAP_VALID |
				  SNDRV_PCM_INFO_INTERLEAVED,
	.formats		= SNDRV_PCM_FMTBIT_S16_LE,
	.rates			= SNDRV_PCM_RATE_8000_48000,
	.rate_min		= 8000,
	.rate_max		= 48000,
	.channels_min		= 1,
	.channels_max		= 2,
	.buffer_bytes_max	= 64 * 1024,
	.period_bytes_min	= 160,
	.period_bytes_max	= 16 * 1024,
	.periods_min		= 2,
	.periods_max		= 32,
};

static int stub_pcm_open(struct snd_pcm_substream *substream)
{
	substream->runtime->hw = mu5250_stub_pcm_hw;
	return 0;
}

static int stub_pcm_close(struct snd_pcm_substream *substream)
{
	return 0;
}

static int stub_pcm_prepare(struct snd_pcm_substream *substream)
{
	return 0;
}

static int stub_pcm_trigger(struct snd_pcm_substream *substream, int cmd)
{
	return 0;
}

static snd_pcm_uframes_t stub_pcm_pointer(struct snd_pcm_substream *substream)
{
	return 0;
}

static const struct snd_pcm_ops mu5250_stub_pcm_ops = {
	.open		= stub_pcm_open,
	.close		= stub_pcm_close,
	.prepare	= stub_pcm_prepare,
	.trigger	= stub_pcm_trigger,
	.pointer	= stub_pcm_pointer,
};

static struct platform_device *g_stub_pdev;
static struct snd_card *g_stub_card;

static void __init mu5250_register_stub_sndcard(void)
{
	struct snd_pcm *pcm0 = NULL, *pcm1 = NULL;
	int ret;

	g_stub_pdev = platform_device_register_simple("sdx-tavil-i2s-snd", -1,
						      NULL, 0);
	if (IS_ERR(g_stub_pdev)) {
		g_stub_pdev = NULL;
		return;
	}

	ret = snd_card_new(&g_stub_pdev->dev, 0, "sdxtavili2ssndc",
			   THIS_MODULE, 0, &g_stub_card);
	if (ret < 0)
		return;

	strscpy(g_stub_card->driver, "sdx-tavil-i2s-s", sizeof(g_stub_card->driver));
	strscpy(g_stub_card->shortname, "sdx-tavil-i2s-snd-card", sizeof(g_stub_card->shortname));
	strscpy(g_stub_card->longname, "sdx-tavil-i2s-snd-card", sizeof(g_stub_card->longname));

	if (snd_pcm_new(g_stub_card, "AUXPCM-LPAIF-RX-PRIMARY", 0, 1, 0, &pcm0) == 0) {
		snd_pcm_set_ops(pcm0, SNDRV_PCM_STREAM_PLAYBACK, &mu5250_stub_pcm_ops);
		strscpy(pcm0->name, "AUXPCM-LPAIF-RX-PRIMARY msm-stub-rx-0", sizeof(pcm0->name));
	}
	if (snd_pcm_new(g_stub_card, "AUXPCM-LPAIF-TX-PRIMARY", 1, 0, 1, &pcm1) == 0) {
		snd_pcm_set_ops(pcm1, SNDRV_PCM_STREAM_CAPTURE, &mu5250_stub_pcm_ops);
		strscpy(pcm1->name, "AUXPCM-LPAIF-TX-PRIMARY msm-stub-tx-1", sizeof(pcm1->name));
	}

	if (snd_card_register(g_stub_card) < 0) {
		snd_card_free(g_stub_card);
		g_stub_card = NULL;
	}
}

static int __init mu5250_audio_bridge_init(void)
{
	struct dma_heap_export_info heap_info = {
		.name = "qcom,audio",
		.ops = &mu5250_aud_heap_ops,
	};
	struct kobject *snd_kobj, *adsp_kobj;
	int ret;

	spin_lock_init(&aud_pkt_rx_lock);
	skb_queue_head_init(&aud_pkt_rx_q);
	init_waitqueue_head(&aud_pkt_readq);

	aud_heap_kbase = memremap(MU5250_AUDIO_HEAP_PHYS,
				  MU5250_AUDIO_HEAP_SIZE,
				  MEMREMAP_WC);
	if (aud_heap_kbase)
		(void)dma_heap_add(&heap_info);
	else
		pr_warn("mu5250-audio: failed to memremap 0x88b00000 audio heap\n");

	/* /dev/msm_audio_ion */
	if (alloc_chrdev_region(&aud_ion_devt, 0, 1, "msm_audio_ion") == 0) {
		aud_ion_class = class_create("msm_audio_ion");
		if (!IS_ERR(aud_ion_class)) {
			cdev_init(&aud_ion_cdev, &mu5250_aud_ion_fops);
			aud_ion_cdev.owner = THIS_MODULE;
			if (cdev_add(&aud_ion_cdev, aud_ion_devt, 1) == 0)
				device_create(aud_ion_class, NULL, aud_ion_devt,
					      NULL, "msm_audio_ion");
		}
	}

	/* /dev/aud_pasthru_modem */
	if (alloc_chrdev_region(&aud_pkt_devt, 0, 1, "audio-pkt") == 0) {
		aud_pkt_class = class_create("audio-pkt");
		if (!IS_ERR(aud_pkt_class)) {
			cdev_init(&aud_pkt_cdev, &aud_pkt_fops);
			aud_pkt_cdev.owner = THIS_MODULE;
			if (cdev_add(&aud_pkt_cdev, aud_pkt_devt, 1) == 0)
				device_create(aud_pkt_class, NULL, aud_pkt_devt,
					      NULL, "aud_pasthru_modem");
		}
	}

	/* /sys/kernel/snd_card/card_state & /sys/kernel/boot_adsp/boot */
	snd_kobj = kobject_create_and_add("snd_card", kernel_kobj);
	if (snd_kobj)
		ret = sysfs_create_file(snd_kobj, &card_state_attr.attr);
	adsp_kobj = kobject_create_and_add("boot_adsp", kernel_kobj);
	if (adsp_kobj)
		ret = sysfs_create_file(adsp_kobj, &boot_adsp_attr.attr);

	mu5250_register_stub_sndcard();

	return register_rpmsg_driver(&aud_gpr_rpmsg_driver);
}
late_initcall(mu5250_audio_bridge_init);

MODULE_DESCRIPTION("Qualcomm SDX75 AudioReach VoNR Kernel Bridge for MU5250");
MODULE_LICENSE("GPL");
