// SPDX-License-Identifier: GPL-2.0-only
/*
 * U60 Pro (MU5250 / SDX75 + WCN7850) Native IPAv6.0 + GSIv5.0 WDI3_V2 Offload
 *
 * Stage 1:
 *  - Dual-SMMU page-refcounted IOVA mirroring (WCN7850 PCIe SID 0x801 -> IPA WLAN SID 0x421)
 *  - GSIv5.0 WDI3_V2 TX (ch 3 -> ep 34) & RX (ch 0 -> ep 1) hardware ring & doorbell bring-up
 *  - IPAv6.0 64-bit DRBIP default catch-all Exception Filter rule on ep 1 -> AP_LAN_RX (ep 46)
 *  - Lockless RCU VDEV/STA MAC demux delivering WDI3 exception frames to ath12k netdevs
 *
 * Stage 2:
 *  - ath12k DP AST/peer_id/MAC synchronization & STA-disconnect hardware rule auto-purge
 *  - MPSS QMI INSTALL_FILTER_RULE (0x0023) UL route table index & mux_id capture
 *  - GSIv5.0 CH_0_SCRATCH_2 dynamic qmap_id (mux_id = 1) metadata injection into 0x111c
 *  - IPAv6.0 FnR SRAM hardware counters (0x0734..0x0740 -> IPA_MEM_STATS_FILTER_ROUTE 1..127)
 *  - Double-buffered 64-bit UL 5-tuple IPv4/IPv6 hardware filter table compiler on ep 1 -> ep 27
 */

#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/inetdevice.h>
#include <linux/iommu.h>
#include <linux/ip.h>
#include <linux/ipa_wdi3_u60.h>
#include <linux/ipv6.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/rcupdate.h>
#include <linux/scatterlist.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/tcp.h>
#include <linux/uaccess.h>
#include <linux/udp.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <net/addrconf.h>
#include <net/cfg80211.h>
#include <net/flow_offload.h>
#include <net/ipv6.h>
#include <net/pkt_cls.h>

#include "gsi.h"
#include "gsi_reg.h"
#include "gsi_trans.h"
#include "ipa.h"
#include "ipa_cmd.h"
#include "ipa_data.h"
#include "ipa_endpoint.h"
#include "ipa_mem.h"
#include "ipa_power.h"
#include "ipa_reg.h"
#include "ipa_table.h"
#include "reg.h"

#define U60_WDI3_EP_RX			1U	/* IPA_CLIENT_WLAN2_PROD */
#define U60_WDI3_CH_RX			0U	/* GSI ch 0 (TO_GSI) */
#define U60_WDI3_EP_MODEM_UL		2U	/* IPA_ENDPOINT_AP_MODEM_TX (MPSS SMEM flt) */
#define U60_WDI3_EP_TX			34U	/* IPA_CLIENT_WLAN2_CONS */
#define U60_WDI3_CH_TX			3U	/* GSI ch 3 (FROM_GSI) */
#define U60_WDI3_EP_EXC			46U	/* IPA_ENDPOINT_AP_LAN_RX */
#define U60_SMEM_HOST_MODEM		1U
#define U60_SMEM_IPA_FILTER_TABLE	497U

/* WCN7850 PCIe DMA window on SDX75: 0xa0000000 .. 0xb0010000 (65,552 4KB pages) */
#define U60_WLAN_IOVA_BASE		0xa0000000UL
#define U60_WLAN_IOVA_END		0xb0010000UL
#define U60_WLAN_IOVA_PAGES		((U60_WLAN_IOVA_END - U60_WLAN_IOVA_BASE) >> PAGE_SHIFT)

#define U60_WDI3_MAX_VDEVS		8
#define U60_WDI3_MAX_PEERS		64
#define U60_WDI3_MAX_QMI_SPECS		32
#define U60_WDI3_MAX_UL_V4_FLOWS	128
#define U60_WDI3_MAX_UL_V6_FLOWS	128

/* Double-buffered DMA rule workspace: 2 x 20KB banks + scratch/ptrs inside 64KB */
#define U60_WDI3_RULE_DMA_BYTES		(16 * PAGE_SIZE)
#define U60_WDI3_BANK_STRIDE		(5 * PAGE_SIZE)	/* 20480B per bank (128B-aligned) */
#define U60_WDI3_BANK_V4_OFF		0U		/* 6144B (> 128*40 + 32 = 5152B) */
#define U60_WDI3_BANK_V6_OFF		6144U		/* 14336B (> 128*88 + 32 = 11296B, 128B-aligned) */
#define U60_WDI3_PTRS_OFF		(10 * PAGE_SIZE)
#define U60_WDI3_ZERO_OFF		(10 * PAGE_SIZE + 256U)
#define U60_WDI3_DL_HDR_OFF		(11 * PAGE_SIZE)
#define U60_WDI3_DL_RT_RULES_OFF	(11 * PAGE_SIZE + 1024U)
#define U60_WDI3_DL_RT_PTRS_OFF		(12 * PAGE_SIZE + 1024U)

/* Stage 3: IPAv6.0 DDR IPv4 Hardware NAT table (512 base + 128 expansion = 24KB) */
#define U60_NAT_BASE_ENTRIES		512U	/* slots 1..511, size_base_tables = 511 */
#define U60_NAT_EXPN_ENTRIES		128U	/* slots 512..639 */
#define U60_NAT_TOTAL_ENTRIES		(U60_NAT_BASE_ENTRIES + U60_NAT_EXPN_ENTRIES)
#define U60_NAT_DMA_BYTES		(6 * PAGE_SIZE)
#define U60_NAT_BASE_OFF		0U
#define U60_NAT_EXPN_OFF		(U60_NAT_BASE_ENTRIES * 32U)	/* 16384 */
#define U60_NAT_INDX_BASE_OFF		(U60_NAT_EXPN_OFF + U60_NAT_EXPN_ENTRIES * 32U) /* 20480 */
#define U60_NAT_INDX_EXPN_OFF		(U60_NAT_INDX_BASE_OFF + U60_NAT_BASE_ENTRIES * 4U) /* 22528 */
#define U60_NAT_PDN_OFF			(U60_NAT_INDX_EXPN_OFF + U60_NAT_EXPN_ENTRIES * 4U) /* 23040 */

#define U60_NAT_TBL_BASE		0U
#define U60_NAT_TBL_EXPN		1U
#define U60_NAT_TBL_INDX		2U
#define U60_NAT_TBL_INDX_EXPN		3U

#define U60_NAT_FIELD_NEXT_OFF		8U
#define U60_NAT_FIELD_FLAGS_OFF		18U
#define U60_NAT_FIELD_PROTO_OFF		22U
#define U60_NAT_INDX_ENTRY_OFF		0U
#define U60_NAT_INDX_NEXT_OFF		2U
#define U60_NAT_FLAG_ENABLE		0x8000U
#define U60_NAT_PROTO_INVALID		0xffU
#define U60_NAT_PROTO_TOMBSTONE_DMA	0xff00U

/* Stage 3: AP DL 802.3 Header Insertion & Per-STA Route Slots (AP owns 16..30, use 17..30) */
#define U60_AP_DL_RT_BASE		17U
#define U60_AP_DL_RT_MAX_SLOTS		14U
#define U60_WDI3_MAX_BI_CONNS		128U
/* Q6 MPSS pipe=17 DRBIP DL SRAM filter table ceiling is ~32 rules; cap HW bi_conns at 24
 * so high-churn UDP hole-punch bursts (e.g. UU Remote / STUN) never overflow Q6 SRAM,
 * while excess flows seamlessly stay in Linux nf_flowtable (@ft) software fast-path.
 */
#define U60_WDI3_MAX_HW_BI_CONNS	24U

/* IPA_HW_v6_0 Filter/Route Stats Base registers (verified in ipahal_reg.c:5745-5756) */
#define U60_IPA60_STAT_FLT_V4_BASE_REG	0x00000734U
#define U60_IPA60_STAT_FLT_V6_BASE_REG	0x00000738U
#define U60_IPA60_STAT_RT_V4_BASE_REG	0x0000073cU
#define U60_IPA60_STAT_RT_V6_BASE_REG	0x00000740U

/* AP owns FnR counter indices 1..127 (MPSS owns 128..179 per QMI INIT_MODEM_DRIVER TLV 0x23) */
#define U60_AP_FNR_CNT_MAX		127U
#define U60_CNT_UL_V4_OFFLOAD_OVR	1U
#define U60_CNT_UL_V6_OFFLOAD_OVR	2U
#define U60_CNT_UL_V4_EXC		3U
#define U60_CNT_UL_V6_EXC		4U
#define U60_CNT_DL_V4_OFFLOAD		5U
#define U60_CNT_DL_V6_OFFLOAD		6U
#define U60_CNT_FLOW_BASE		8U
#define U60_CNT_FLOW_LAST		127U	/* 120 dedicated per-flow HW counters */

/* AP owns rule_ids 2..0x2ff (MPSS owns 0x300..0x3fe per QMI TLV 0x26; 0x3ff = MISS) */
#define U60_RULE_ID_EXC_V4		2U
#define U60_RULE_ID_EXC_V6		3U
#define U60_RULE_ID_TCP_CTRL_V4_BASE	4U	/* 4..6 (TCP FIN, SYN, RST -> EP 46) */
#define U60_RULE_ID_TCP_CTRL_V6_BASE	7U	/* 7..9 (TCP FIN, SYN, RST -> EP 46) */
#define U60_RULE_ID_UL_V4_BASE		16U	/* 16..143 */
#define U60_RULE_ID_UL_V6_BASE		144U	/* 144..271 */
#define U60_RULE_ID_DL_RT_BASE		272U	/* 272..299 (14 peers * V4/V6) */
#define U60_RULE_ID_BI_UL_BASE		304U	/* 304..431 */
#define U60_RULE_ID_BI_DL_BASE		512U	/* 512..639 (< 0x300) */

/* IPAv6.0 equation bits (verified in ipahal_fltrt.c:1547-1565) */
#define U60_FLT_EQ_PROTOCOL		BIT(1)
#define U60_FLT_EQ_OFFSET_MEQ128_0	BIT(3)
#define U60_FLT_EQ_OFFSET_MEQ128_1	BIT(4)
#define U60_FLT_EQ_OFFSET_MEQ32_0	BIT(5)
#define U60_FLT_EQ_OFFSET_MEQ32_1	BIT(6)
#define U60_FLT_EQ_IHL_MEQ32_0		BIT(7)
#define U60_FLT_EQ_IHL_RANGE16_0	BIT(10)
#define U60_FLT_EQ_IHL_RANGE16_1	BIT(11)

#define U60_FLT_EQ_TCP_CTRL		(U60_FLT_EQ_PROTOCOL | \
					 U60_FLT_EQ_IHL_MEQ32_0)

/* TCP control flags at L4 offset 12 big-endian 32-bit word (IPACM_Defs.h:137-139) */
#define U60_TCP_FLAG_FIN		BIT(16)
#define U60_TCP_FLAG_SYN		BIT(17)
#define U60_TCP_FLAG_RST		BIT(18)

#define U60_FLT_EQ_IPV4_5TUPLE		(U60_FLT_EQ_PROTOCOL | \
					 U60_FLT_EQ_OFFSET_MEQ32_0 | \
					 U60_FLT_EQ_OFFSET_MEQ32_1 | \
					 U60_FLT_EQ_IHL_RANGE16_0 | \
					 U60_FLT_EQ_IHL_RANGE16_1)

#define U60_FLT_EQ_IPV6_5TUPLE		(U60_FLT_EQ_PROTOCOL | \
					 U60_FLT_EQ_OFFSET_MEQ128_0 | \
					 U60_FLT_EQ_OFFSET_MEQ128_1 | \
					 U60_FLT_EQ_IHL_RANGE16_0 | \
					 U60_FLT_EQ_IHL_RANGE16_1)

/* IPAv6.0 hardware filter actions (ipahal_fltrt.c:934-945) */
#define U60_FLT_ACT_PASS_TO_ROUTING	0U
#define U60_FLT_ACT_PASS_TO_SRC_NAT	1U
#define U60_FLT_ACT_PASS_TO_DST_NAT	2U
#define U60_FLT_ACT_PASS_TO_EXCEPTION	3U

struct u60_wdi3_vdev_entry {
	struct net_device *ndev;
	u8 mac[ETH_ALEN];
	u8 vdev_id;
	bool is_sta;
	bool valid;
};

struct u60_wdi3_peer_entry {
	u8 mac[ETH_ALEN];
	u8 vdev_id;
	u16 peer_id;
	u16 ast_hash;
	unsigned long last_active_jiffies;
	bool is_sta;
	bool valid;
};

struct u60_qmi_ul_spec_record {
	u8 mux_id;
	bool is_ipv6;
	bool is_pure_ack;
	bool has_meta;
	u8 qmi_action;
	u8 rt_tbl_idx;
	u32 rule_id;
	u32 meta_mask;
	u32 meta_val;
	bool valid;
};

struct u60_ul_flow_entry {
	struct ipa_u60_ul_flow_spec spec;
	u16 rule_id;
	u8 cnt_id;
	u64 last_hw_pkts;
	u64 last_hw_bytes;
	u64 last_used_jiffies;
	bool active;
};

/* Exact 32-byte IPAv6.0 DDR IPv4 NAT entry (verified in ipahal_nat_i.h & ipa_nat_drvi.h) */
struct u60_ipa_nat_v4_entry {
	__le32 private_ip;
	__le32 target_ip;
	__le16 next_index;
	__le16 public_port;
	__le16 private_port;
	__le16 target_port;
	__le16 ip_chksum;
	__le16 flags;
	u8 time_stamp[3];
	u8 protocol;
	__le16 prev_index;
	__le16 indx_tbl_entry;
	u8 rsvd2;
	u8 pdn_info;
	__le16 tcp_udp_chksum;
} __packed;

struct u60_ipa_nat_indx_entry {
	__le16 tbl_entry;
	__le16 next_index;
} __packed;

struct u60_ipa_pdn_entry {
	__le32 public_ip;
	__le32 src_metadata;
	__le32 dst_metadata;
	__le32 reserved;
} __packed;

struct u60_dl_peer_rt_slot {
	u8 sta_mac[ETH_ALEN];
	u8 ap_mac[ETH_ALEN];
	u8 rt_tbl_idx;
	bool valid;
};

struct u60_bi_conn_entry {
	bool slot_used;
	bool ul_seen;
	bool dl_seen;
	bool hw_installed;
	bool is_ipv6;
	u8 ip_proto;
	unsigned long ul_cookie;
	unsigned long dl_cookie;
	int ul_ifindex;
	int dl_ifindex;
	u8 sta_mac[ETH_ALEN];
	u8 ap_mac[ETH_ALEN];
	__be16 priv_port;
	__be16 target_port;
	__be16 pub_port;
	union {
		struct {
			__be32 priv_ip;
			__be32 target_ip;
			__be32 pub_ip;
		} v4;
		struct {
			struct in6_addr sta_ip;
			struct in6_addr target_ip;
		} v6;
	};
	u16 ul_rule_id;
	u16 dl_rule_id;
	u8 ul_cnt_id;
	u8 ap_rt_idx;
	u16 nat_abs_idx;
	u16 indx_abs_idx;
	u64 last_ul_pkts;
	u64 last_ul_bytes;
	u64 last_dl_rt_pkts;
	u64 last_used_jiffies;
};

/* ---------- 1. SID 0x421 (qcom,sdx75-ipa-wlan-smmu) Page-Refcounted Mirror ---------- */
static struct {
	struct device *smmu_dev;
	struct iommu_domain *domain;
	u16 *fast_refcnt;		/* O(1) refcnt table for 0xa0000000..0xb0010000 */
	struct xarray slow_refcnt;	/* Fallback XArray outside fast window */
	spinlock_t lock;
	bool ready;
	atomic64_t mapped_pages;
	atomic64_t map_calls;
	atomic64_t unmap_calls;
	atomic64_t map_errors;
} g_wlan_smmu;

bool ipa_u60_wdi3_smmu_ready(void)
{
	return READ_ONCE(g_wlan_smmu.ready);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_smmu_ready);

int ipa_u60_wdi3_smmu_map(struct device *wlan_dev, dma_addr_t iova, size_t size)
{
	struct iommu_domain *pci_dom, *wlan_dom;
	unsigned long start, end, addr, flags;
	int ret = 0;

	if (!READ_ONCE(g_wlan_smmu.ready) || !wlan_dev || !size)
		return -ENODEV;

	wlan_dom = READ_ONCE(g_wlan_smmu.domain);
	pci_dom = iommu_get_domain_for_dev(wlan_dev);
	if (unlikely(!wlan_dom || !pci_dom))
		return -ENODEV;

	start = ALIGN_DOWN((unsigned long)iova, PAGE_SIZE);
	end = ALIGN((unsigned long)iova + size, PAGE_SIZE);

	atomic64_inc(&g_wlan_smmu.map_calls);
	spin_lock_irqsave(&g_wlan_smmu.lock, flags);

	for (addr = start; addr < end; addr += PAGE_SIZE) {
		phys_addr_t phys = iommu_iova_to_phys(pci_dom, addr);
		u16 cur = 0;
		bool in_fast = (addr >= U60_WLAN_IOVA_BASE && addr < U60_WLAN_IOVA_END);
		unsigned long idx = (addr - U60_WLAN_IOVA_BASE) >> PAGE_SHIFT;

		if (unlikely(!phys)) {
			atomic64_inc(&g_wlan_smmu.map_errors);
			ret = -EFAULT;
			break;
		}
		phys = ALIGN_DOWN(phys, PAGE_SIZE);

		if (likely(in_fast)) {
			cur = g_wlan_smmu.fast_refcnt[idx];
			if (cur > 0) {
				phys_addr_t old_phys = iommu_iova_to_phys(wlan_dom, addr);

				if (likely(ALIGN_DOWN(old_phys, PAGE_SIZE) == phys)) {
					if (likely(cur < U16_MAX))
						g_wlan_smmu.fast_refcnt[idx] = cur + 1;
					continue;
				}
				/* Stale PTE from a recycled IOVA: heal 0x421 in-place */
				if (old_phys) {
					iommu_unmap(wlan_dom, addr, PAGE_SIZE);
					atomic64_dec(&g_wlan_smmu.mapped_pages);
				}
				g_wlan_smmu.fast_refcnt[idx] = 0;
			}
		} else {
			void *ent = xa_load(&g_wlan_smmu.slow_refcnt, addr >> PAGE_SHIFT);

			if (ent) {
				phys_addr_t old_phys = iommu_iova_to_phys(wlan_dom, addr);

				if (likely(ALIGN_DOWN(old_phys, PAGE_SIZE) == phys)) {
					unsigned long v = xa_to_value(ent);

					(void)__xa_store(&g_wlan_smmu.slow_refcnt,
							 addr >> PAGE_SHIFT,
							 xa_mk_value(v + 1), GFP_ATOMIC);
					continue;
				}
				if (old_phys) {
					iommu_unmap(wlan_dom, addr, PAGE_SIZE);
					atomic64_dec(&g_wlan_smmu.mapped_pages);
				}
				__xa_erase(&g_wlan_smmu.slow_refcnt, addr >> PAGE_SHIFT);
			}
		}

		ret = iommu_map(wlan_dom, addr, phys, PAGE_SIZE,
				IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE,
				GFP_ATOMIC);
		if (unlikely(ret)) {
			if (iommu_iova_to_phys(wlan_dom, addr)) {
				iommu_unmap(wlan_dom, addr, PAGE_SIZE);
				ret = iommu_map(wlan_dom, addr, phys, PAGE_SIZE,
						IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE,
						GFP_ATOMIC);
			}
			if (unlikely(ret)) {
				atomic64_inc(&g_wlan_smmu.map_errors);
				break;
			}
		}

		if (likely(in_fast))
			g_wlan_smmu.fast_refcnt[idx] = 1;
		else
			(void)__xa_store(&g_wlan_smmu.slow_refcnt,
					 addr >> PAGE_SHIFT,
					 xa_mk_value(1), GFP_ATOMIC);

		atomic64_inc(&g_wlan_smmu.mapped_pages);
	}

	/* Roll back partial pages on error */
	if (unlikely(ret)) {
		unsigned long rb;

		for (rb = start; rb < addr; rb += PAGE_SIZE) {
			bool in_fast = (rb >= U60_WLAN_IOVA_BASE && rb < U60_WLAN_IOVA_END);
			unsigned long idx = (rb - U60_WLAN_IOVA_BASE) >> PAGE_SHIFT;

			if (likely(in_fast)) {
				u16 c = g_wlan_smmu.fast_refcnt[idx];

				if (c == 1) {
					g_wlan_smmu.fast_refcnt[idx] = 0;
					iommu_unmap(wlan_dom, rb, PAGE_SIZE);
					atomic64_dec(&g_wlan_smmu.mapped_pages);
				} else if (c > 1) {
					g_wlan_smmu.fast_refcnt[idx] = c - 1;
				}
			}
		}
	}

	spin_unlock_irqrestore(&g_wlan_smmu.lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_smmu_map);

void ipa_u60_wdi3_smmu_unmap(struct device *wlan_dev, dma_addr_t iova, size_t size)
{
	struct iommu_domain *wlan_dom;
	unsigned long start, end, addr, flags;

	if (!READ_ONCE(g_wlan_smmu.ready) || !size)
		return;

	wlan_dom = READ_ONCE(g_wlan_smmu.domain);
	if (unlikely(!wlan_dom))
		return;

	start = ALIGN_DOWN((unsigned long)iova, PAGE_SIZE);
	end = ALIGN((unsigned long)iova + size, PAGE_SIZE);

	atomic64_inc(&g_wlan_smmu.unmap_calls);
	spin_lock_irqsave(&g_wlan_smmu.lock, flags);

	for (addr = start; addr < end; addr += PAGE_SIZE) {
		bool in_fast = (addr >= U60_WLAN_IOVA_BASE && addr < U60_WLAN_IOVA_END);
		unsigned long idx = (addr - U60_WLAN_IOVA_BASE) >> PAGE_SHIFT;

		if (likely(in_fast)) {
			u16 cur = g_wlan_smmu.fast_refcnt[idx];

			if (unlikely(!cur))
				continue;
			if (cur > 1) {
				g_wlan_smmu.fast_refcnt[idx] = cur - 1;
				continue;
			}
			g_wlan_smmu.fast_refcnt[idx] = 0;
		} else {
			void *ent = xa_load(&g_wlan_smmu.slow_refcnt, addr >> PAGE_SHIFT);
			unsigned long v;

			if (!ent)
				continue;
			v = xa_to_value(ent);
			if (v > 1) {
				(void)__xa_store(&g_wlan_smmu.slow_refcnt,
						 addr >> PAGE_SHIFT,
						 xa_mk_value(v - 1), GFP_ATOMIC);
				continue;
			}
			__xa_erase(&g_wlan_smmu.slow_refcnt, addr >> PAGE_SHIFT);
		}

		iommu_unmap(wlan_dom, addr, PAGE_SIZE);
		atomic64_dec(&g_wlan_smmu.mapped_pages);
	}

	spin_unlock_irqrestore(&g_wlan_smmu.lock, flags);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_smmu_unmap);

static int u60_ipa_wlan_smmu_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct iommu_domain *dom;
	u16 *tbl;

	spin_lock_init(&g_wlan_smmu.lock);
	xa_init(&g_wlan_smmu.slow_refcnt);

	dom = iommu_get_domain_for_dev(dev);
	if (!dom) {
		dev_err(dev, "u60_wdi3: no IOMMU domain attached to 0x421/0x423/0x424\n");
		return -ENODEV;
	}

	tbl = vzalloc(U60_WLAN_IOVA_PAGES * sizeof(u16));
	if (!tbl)
		return -ENOMEM;

	g_wlan_smmu.smmu_dev = dev;
	g_wlan_smmu.domain = dom;
	g_wlan_smmu.fast_refcnt = tbl;
	smp_wmb();
	WRITE_ONCE(g_wlan_smmu.ready, true);

	dev_info(dev, "u60_wdi3: bound IPA WLAN SMMU SIDs 0x421/0x423/0x424 domain (type=%u)\n",
		 dom->type);
	return 0;
}

static const struct of_device_id u60_ipa_wlan_smmu_of_match[] = {
	{ .compatible = "qcom,sdx75-ipa-wlan-smmu" },
	{ }
};

static struct platform_driver u60_ipa_wlan_smmu_driver = {
	.probe	= u60_ipa_wlan_smmu_probe,
	.driver	= {
		.name		= "u60-ipa-wlan-smmu",
		.of_match_table	= u60_ipa_wlan_smmu_of_match,
	},
};

static int __init u60_ipa_wlan_smmu_drv_init(void)
{
	return platform_driver_register(&u60_ipa_wlan_smmu_driver);
}
subsys_initcall(u60_ipa_wlan_smmu_drv_init);

/* ---------- 2. IPAv6.0 + GSIv5.0 WDI3_V2 Pipe, QMI UL Route & Filter Manager ---------- */
struct u60_ap_iova_map {
	struct sg_table sgt;
	dma_addr_t gsi_iova;
	size_t mapped_len;
	bool mapped;
};

static struct {
	struct mutex lock;
	spinlock_t mac_lock;

	struct ipa *ipa;
	bool ipa_ready;

	struct ipa_u60_wdi3_wlan_params wlan;
	bool wlan_registered;

	bool pipes_allocated;
	bool pipes_paused;
	bool pipes_active;
	bool pm_held;
	bool suspended;
	bool pm_suspending;
	bool pm_nb_registered;
	struct notifier_block pm_nb;
	bool fnr_stats_ready;

	u32 rx_evt_ring_id;
	u32 tx_evt_ring_id;
	u32 rx_scratch2_cur;

	/* GSI ring & DDR doorbell mappings in IPA_SMMU_CB_AP (SID 0x420) */
	struct u60_ap_iova_map tx_xfer_ap_map;
	struct u60_ap_iova_map tx_evt_ap_map;
	struct u60_ap_iova_map rx_xfer_ap_map;
	struct u60_ap_iova_map rx_evt_ap_map;
	struct u60_ap_iova_map rx_evt_db_ap_map;

	/* Double-buffered 64KB coherent rule workspace */
	void *rule_virt;
	dma_addr_t rule_dma;
	u8 active_bank;
	u64 flt_commits;

	/* Modem UL routing info captured from QMI 0x0023 & live EP 2 HW tables */
	u8 wan_mux_id;			/* default 1 for rmnet_data0 */
	bool modem_v4_ul_valid;
	u8 modem_v4_ul_rt_idx;
	u16 modem_v4_ul_rule_id;
	bool modem_v6_ul_valid;
	u8 modem_v6_ul_rt_idx;
	u16 modem_v6_ul_rule_id;
	bool ul_v4_nat_en;		/* false in Stage 2 (ROUTING), true in Stage 3 (SRC_NAT) */
	u8 ul_v4_pdn_idx;

	u32 qmi_0x23_spec_cnt;
	struct u60_qmi_ul_spec_record qmi_0x23_specs[U60_WDI3_MAX_QMI_SPECS];
	u32 ep2_hw_spec_cnt;
	struct u60_qmi_ul_spec_record ep2_hw_specs[U60_WDI3_MAX_QMI_SPECS];
	u64 ep2_hw_ptrs[4];

	bool qmi_ul_0x24_notified;
	u64 qmi_ul_0x24_sig;
	u32 qmi_ul_0x24_last_cnt;
	int qmi_ul_0x24_last_rc;
	u64 qmi_ul_0x24_syncs;

	/* Active offloaded UL 5-tuple hardware flows on ep 1 (WLAN2_PROD) */
	DECLARE_BITMAP(flow_cnt_used, 128);
	u32 active_ul_v4_cnt;
	u32 active_ul_v6_cnt;
	struct u60_ul_flow_entry ul_v4_flows[U60_WDI3_MAX_UL_V4_FLOWS];
	struct u60_ul_flow_entry ul_v6_flows[U60_WDI3_MAX_UL_V6_FLOWS];

	struct work_struct peer_purge_work;
	bool purge_all_peers;
	bool purge_pending;

	/* Stage 3: DDR IPv4 Hardware NAT + AP DL 802.3 Routes + QMI 0x37 + TC_SETUP_FT */
	void *nat_virt;
	dma_addr_t nat_dma;
	bool nat_hw_ready;
	u32 nat_pub_ip_h;
	u32 nat_active_entries;
	u64 nat_inserts;
	u64 nat_deletes;

	struct u60_dl_peer_rt_slot dl_rt_slots[U60_AP_DL_RT_MAX_SLOTS];
	u32 active_bi_v4_cnt;
	u32 active_bi_v6_cnt;
	struct u60_bi_conn_entry bi_conns[U60_WDI3_MAX_BI_CONNS];

	struct work_struct qmi_dl_work;
	struct delayed_work qmi_ul_retry_work;
	u32 qmi_ul_retry_left;
	u32 qmi_dl_last_cnt;
	int qmi_dl_last_rc;
	u64 qmi_dl_syncs;
	bool ft_indr_registered;
	u64 tc_ft_replace_calls;
	u64 tc_ft_destroy_calls;
	u64 tc_ft_stats_calls;
	u64 cum_ul_v4_pkts;
	u64 cum_ul_v4_bytes;
	u64 cum_ul_v6_pkts;
	u64 cum_ul_v6_bytes;

	struct dentry *dbg_stats_file;
	struct dentry *dbg_ctrl_file;

	struct u60_wdi3_vdev_entry vdevs[U60_WDI3_MAX_VDEVS];
	struct u60_wdi3_peer_entry peers[U60_WDI3_MAX_PEERS];

	atomic64_t exc_rx_pkts;
	atomic64_t exc_rx_bytes;
	atomic64_t exc_rx_drops;
	atomic_t first_ethertype;
	atomic_t last_ethertype;
	atomic_t last_pkt_len;
} g_wdi3 = {
	.lock = __MUTEX_INITIALIZER(g_wdi3.lock),
	.mac_lock = __SPIN_LOCK_UNLOCKED(g_wdi3.mac_lock),
	.rx_evt_ring_id = U32_MAX,
	.tx_evt_ring_id = U32_MAX,
	.wan_mux_id = 1,
};

bool ipa_u60_wdi3_pipes_active(void)
{
	return READ_ONCE(g_wdi3.pipes_active);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_pipes_active);

bool ipa_u60_wdi3_ep1_owned(void)
{
	return READ_ONCE(g_wdi3.pipes_allocated);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_ep1_owned);

static void u60_wdi3_touch_peer_activity(const u8 *mac)
{
	int i;

	if (!mac || is_zero_ether_addr(mac))
		return;

	rcu_read_lock();
	for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
		if (READ_ONCE(g_wdi3.peers[i].valid) &&
		    !g_wdi3.peers[i].is_sta &&
		    ether_addr_equal(g_wdi3.peers[i].mac, mac)) {
			WRITE_ONCE(g_wdi3.peers[i].last_active_jiffies, jiffies);
			break;
		}
	}
	rcu_read_unlock();
}

unsigned long ipa_u60_wdi3_get_peer_last_active(const u8 *sta_mac)
{
	unsigned long last = 0;
	int i;

	if (!sta_mac || is_zero_ether_addr(sta_mac))
		return 0;

	rcu_read_lock();
	for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
		if (READ_ONCE(g_wdi3.peers[i].valid) &&
		    !g_wdi3.peers[i].is_sta &&
		    ether_addr_equal(g_wdi3.peers[i].mac, sta_mac)) {
			last = READ_ONCE(g_wdi3.peers[i].last_active_jiffies);
			break;
		}
	}
	rcu_read_unlock();
	return last;
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_get_peer_last_active);

static bool u60_wdi3_has_authorized_peer_mac(const u8 *mac)
{
	int i;

	if (!mac || is_zero_ether_addr(mac))
		return false;

	rcu_read_lock();
	for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
		if (READ_ONCE(g_wdi3.peers[i].valid) &&
		    !g_wdi3.peers[i].is_sta &&
		    ether_addr_equal(g_wdi3.peers[i].mac, mac)) {
			rcu_read_unlock();
			return true;
		}
	}
	rcu_read_unlock();
	return false;
}

static u64 u60_ipa55_flt_hdr_pack(u16 en_rule, u8 rt_tbl_idx, u8 stats_cnt_idx,
				  u8 priority, u16 rule_id, u8 action,
				  u8 pdn_idx, bool retain_hdr)
{
	u64 w = 0;

	w |= ((u64)en_rule & 0xffffULL);
	w |= ((u64)rt_tbl_idx & 0xffULL) << 16;
	w |= ((u64)stats_cnt_idx & 0xffULL) << 24;
	w |= ((u64)priority & 0xffULL) << 32;
	/* bit 40: ext_hdr = 0, bit 41: close_aggr_irq_mod = 0 */
	w |= ((u64)rule_id & 0x3ffULL) << 42;
	w |= ((u64)action & 0x1fULL) << 52;
	w |= ((u64)pdn_idx & 0x0fULL) << 57;
	/*
	 * bit 61: set_metadata = 1 on PASS_TO_SRC_NAT (IPACM_Wlan.cpp:8739 &
	 * ipahal_fltrt_i.h ipa5_5_flt_rule_hw_hdr) so the IPA NAT block stamps
	 * PDN[pdn_idx].src_metadata (0x00010000 = mux_id 1 in bits [23:16])
	 * required to match Q6 V4_ROUTE_HASHED[1] (dmux_hdr_v4_1 -> EP 27)!
	 */
	if (action == U60_FLT_ACT_PASS_TO_SRC_NAT)
		w |= BIT_ULL(61);
	if (retain_hdr)
		w |= BIT_ULL(62);
	return w;
}

/*
 * Emit priority-1 TCP FIN/SYN/RST exception rules on EP 1 -> EP 46 (3 x 24B = 72B),
 * matching Stock IPACM_Iface.cpp:1136-1160 & QMI 0x23 eq=0x0082 so Linux nf_flowtable
 * immediately observes TCP FIN/RST teardown and reused-5-tuple SYN packets.
 */
static __le64 *u60_emit_tcp_ctrl_exc_rules(__le64 *dst, u8 cnt_id, u16 base_rule_id)
{
	static const u32 tcp_flags[3] = {
		U60_TCP_FLAG_FIN,
		U60_TCP_FLAG_SYN,
		U60_TCP_FLAG_RST,
	};
	u8 extra[8] = {
		IPPROTO_TCP,	/* BIT(1): IPA_PROTOCOL_EQ */
		12,		/* BIT(7): IPA_IHL_OFFSET_MEQ32_0 (TCP hdr bytes 12..15) */
		0, 0, 0, 0, 0, 0
	};
	u64 extra_w = 0;
	u32 i;

	memcpy(&extra_w, extra, sizeof(extra_w));

	for (i = 0; i < ARRAY_SIZE(tcp_flags); i++) {
		u64 f = tcp_flags[i];

		dst[0] = cpu_to_le64(u60_ipa55_flt_hdr_pack(
			U60_FLT_EQ_TCP_CTRL, 0, cnt_id, 1,
			base_rule_id + (u16)i,
			U60_FLT_ACT_PASS_TO_EXCEPTION, 0, true));
		dst[1] = (__force __le64)extra_w;
		dst[2] = cpu_to_le64(f | (f << 32));
		dst += 3;
	}
	return dst;
}

/*
 * Emit one 32-byte (4 x u64) IPAv6.0 IPv4 5-tuple filter rule:
 *   en_rule = 0x0c62 (PROTOCOL | MEQ32_0(saddr@12) | MEQ32_1(daddr@16) |
 *                     IHL_RANGE16_0(sport@0) | IHL_RANGE16_1(dport@2))
 */
static __le64 *u60_emit_ipv4_5tuple_rule(__le64 *dst,
					 const struct ipa_u60_ul_flow_spec *s,
					 u8 rt_tbl_idx, u8 cnt_id, u8 prio,
					 u16 rule_id, u8 action, u8 pdn_idx,
					 bool retain_hdr)
{
	u8 extra[8] = {
		s->ip_proto,	/* BIT(1): IPA_PROTOCOL_EQ */
		12,		/* BIT(5): IPA_OFFSET_MEQ32_0 (IPv4 saddr) */
		16,		/* BIT(6): IPA_OFFSET_MEQ32_1 (IPv4 daddr) */
		0,		/* BIT(10): IPA_IHL_OFFSET_RANGE16_0 (sport) */
		2,		/* BIT(11): IPA_IHL_OFFSET_RANGE16_1 (dport) */
		0, 0, 0
	};
	u64 extra_w = 0;
	u32 saddr_h = ntohl(s->v4.saddr);
	u32 daddr_h = ntohl(s->v4.daddr);
	u16 sport_h = ntohs(s->sport);
	u16 dport_h = ntohs(s->dport);
	u64 meq_saddr = 0xffffffffULL | ((u64)saddr_h << 32);
	u64 meq_daddr = 0xffffffffULL | ((u64)daddr_h << 32);
	u64 ports_w = (u64)sport_h |
		      ((u64)sport_h << 16) |
		      ((u64)dport_h << 32) |
		      ((u64)dport_h << 48);

	memcpy(&extra_w, extra, sizeof(extra_w));

	dst[0] = cpu_to_le64(u60_ipa55_flt_hdr_pack(U60_FLT_EQ_IPV4_5TUPLE,
						    rt_tbl_idx, cnt_id, prio,
						    rule_id, action, pdn_idx,
						    retain_hdr));
	dst[1] = (__force __le64)extra_w;
	dst[2] = cpu_to_le64(meq_saddr);
	dst[3] = cpu_to_le64(meq_daddr);
	dst[4] = cpu_to_le64(ports_w);
	return dst + 5; /* 40 bytes (5 x u64): hdr + extra + saddr + daddr + ports */
}

/*
 * Emit one 88-byte (11 x u64) IPAv6.0 IPv6 5-tuple filter rule:
 *   en_rule = 0x0c1a (PROTOCOL | MEQ128_0(saddr@8) | MEQ128_1(daddr@24) |
 *                     IHL_RANGE16_0(sport@0) | IHL_RANGE16_1(dport@2))
 *   MEQ128 interleaved word layout verified from ipahal_fltrt.c:3411-3422:
 *     [mask0..7 (8B)] [val0..7 (8B)] [mask8..15 (8B)] [val8..15 (8B)]
 */
static __le64 *u60_emit_ipv6_5tuple_rule(__le64 *dst,
					 const struct ipa_u60_ul_flow_spec *s,
					 u8 rt_tbl_idx, u8 cnt_id, u8 prio,
					 u16 rule_id, u8 action, bool retain_hdr)
{
	u8 extra[8] = {
		s->ip_proto,	/* BIT(1): IPA_PROTOCOL_EQ (IPv6 next_hdr) */
		8,		/* BIT(3): IPA_OFFSET_MEQ128_0 (IPv6 saddr) */
		24,		/* BIT(4): IPA_OFFSET_MEQ128_1 (IPv6 daddr) */
		0,		/* BIT(10): IPA_IHL_OFFSET_RANGE16_0 (sport) */
		2,		/* BIT(11): IPA_IHL_OFFSET_RANGE16_1 (dport) */
		0, 0, 0
	};
	u64 extra_w = 0;
	u64 s_lsb = (u64)ntohl(s->v6.saddr.s6_addr32[3]) |
		    ((u64)ntohl(s->v6.saddr.s6_addr32[2]) << 32);
	u64 s_msb = (u64)ntohl(s->v6.saddr.s6_addr32[1]) |
		    ((u64)ntohl(s->v6.saddr.s6_addr32[0]) << 32);
	u64 d_lsb = (u64)ntohl(s->v6.daddr.s6_addr32[3]) |
		    ((u64)ntohl(s->v6.daddr.s6_addr32[2]) << 32);
	u64 d_msb = (u64)ntohl(s->v6.daddr.s6_addr32[1]) |
		    ((u64)ntohl(s->v6.daddr.s6_addr32[0]) << 32);
	u16 sport_h = ntohs(s->sport);
	u16 dport_h = ntohs(s->dport);
	u64 ports_w = (u64)sport_h |
		      ((u64)sport_h << 16) |
		      ((u64)dport_h << 32) |
		      ((u64)dport_h << 48);

	memcpy(&extra_w, extra, sizeof(extra_w));

	dst[0] = cpu_to_le64(u60_ipa55_flt_hdr_pack(U60_FLT_EQ_IPV6_5TUPLE,
						    rt_tbl_idx, cnt_id, prio,
						    rule_id, action, 0,
						    retain_hdr));
	dst[1] = (__force __le64)extra_w;
	/* MEQ128_0: saddr (LSB 64-bit word first, MSB 64-bit word second per ipahal_fltrt.c:2240) */
	dst[2] = cpu_to_le64(~0ULL);
	dst[3] = cpu_to_le64(s_lsb);
	dst[4] = cpu_to_le64(~0ULL);
	dst[5] = cpu_to_le64(s_msb);
	/* MEQ128_1: daddr */
	dst[6] = cpu_to_le64(~0ULL);
	dst[7] = cpu_to_le64(d_lsb);
	dst[8] = cpu_to_le64(~0ULL);
	dst[9] = cpu_to_le64(d_msb);
	/* IHL_RANGE16_0 + IHL_RANGE16_1: sport & dport */
	dst[10] = cpu_to_le64(ports_w);
	return dst + 11; /* 88 bytes (11 x u64) */
}

static int u60_wdi3_ensure_rule_workspace_locked(struct ipa *ipa)
{
	if (g_wdi3.rule_virt)
		return 0;

	g_wdi3.rule_virt = dma_alloc_coherent(ipa->dev, U60_WDI3_RULE_DMA_BYTES,
					      &g_wdi3.rule_dma, GFP_KERNEL);
	if (!g_wdi3.rule_virt)
		return -ENOMEM;

	if (WARN_ON(g_wdi3.rule_dma & 0x7f)) {
		dma_free_coherent(ipa->dev, U60_WDI3_RULE_DMA_BYTES,
				  g_wdi3.rule_virt, g_wdi3.rule_dma);
		g_wdi3.rule_virt = NULL;
		g_wdi3.rule_dma = 0;
		return -EINVAL;
	}
	return 0;
}

/*
 * Initialize IPAv6.0 Filter/Route hardware statistics SRAM slice (1..127)
 * without touching MPSS's reserved counter slice (128..179).
 */
static int u60_wdi3_init_fnr_stats_locked(struct ipa *ipa)
{
	const struct ipa_mem *fnr_mem = ipa_mem_find(ipa, IPA_MEM_STATS_FILTER_ROUTE);
	struct gsi_trans *trans;
	u32 base_addr, ap_bytes;
	void *zero_virt;
	dma_addr_t zero_dma;
	int ret;

	if (g_wdi3.fnr_stats_ready)
		return 0;
	if (!fnr_mem || fnr_mem->size < U60_AP_FNR_CNT_MAX * 16U)
		return 0;

	ret = u60_wdi3_ensure_rule_workspace_locked(ipa);
	if (ret)
		return ret;

	ap_bytes = U60_AP_FNR_CNT_MAX * 16U; /* 2032 bytes (counters 1..127) */
	zero_virt = g_wdi3.rule_virt + U60_WDI3_ZERO_OFF;
	zero_dma = g_wdi3.rule_dma + U60_WDI3_ZERO_OFF;
	memset(zero_virt, 0, ap_bytes);
	dma_wmb();

	base_addr = ipa->mem_offset + fnr_mem->offset;

	trans = ipa_cmd_trans_alloc(ipa, 5);
	if (!trans)
		return -EBUSY;

	ipa_cmd_register_write_add(trans, U60_IPA60_STAT_FLT_V4_BASE_REG,
				   base_addr, ~0U, false);
	ipa_cmd_register_write_add(trans, U60_IPA60_STAT_FLT_V6_BASE_REG,
				   base_addr, ~0U, false);
	ipa_cmd_register_write_add(trans, U60_IPA60_STAT_RT_V4_BASE_REG,
				   base_addr, ~0U, false);
	ipa_cmd_register_write_add(trans, U60_IPA60_STAT_RT_V6_BASE_REG,
				   base_addr, ~0U, false);
	ipa_cmd_dma_shared_mem_add(trans, fnr_mem->offset, ap_bytes,
				   zero_dma, true);
	gsi_trans_commit_wait(trans);

	g_wdi3.fnr_stats_ready = true;
	dev_info(ipa->dev,
		 "u60_wdi3: initialized IPAv6.0 FnR HW stats base=0x%x (AP cnt 1..%u)\n",
		 base_addr, U60_AP_FNR_CNT_MAX);
	return 0;
}

/*
 * Ensure 0x734..0x740 (STAT_FLT_V4/V6_BASE & STAT_RT_V4/V6_BASE) still point to
 * base_addr = ipa->mem_offset + fnr_mem->offset (0x75a8) after Q6 MPSS handles
 * QMI_IPA_INIT_MODEM_DRIVER_REQ_V01 (0x21), which can overwrite 0x734/0x738!
 */
static int u60_wdi3_ensure_fnr_base_regs_locked(struct ipa *ipa)
{
	const struct ipa_mem *fnr_mem;
	struct gsi_trans *trans;
	u32 base_addr, f4, f6, r4, r6;
	int ret;

	if (!ipa)
		return -EINVAL;
	if (!g_wdi3.pm_held || g_wdi3.suspended || g_wdi3.pm_suspending)
		return 0;
	if (!g_wdi3.fnr_stats_ready)
		return u60_wdi3_init_fnr_stats_locked(ipa);

	fnr_mem = ipa_mem_find(ipa, IPA_MEM_STATS_FILTER_ROUTE);
	if (!fnr_mem || fnr_mem->size < U60_AP_FNR_CNT_MAX * 16U)
		return 0;

	base_addr = ipa->mem_offset + fnr_mem->offset;
	f4 = ioread32(ipa->reg_virt + U60_IPA60_STAT_FLT_V4_BASE_REG) & 0x7ffffU;
	f6 = ioread32(ipa->reg_virt + U60_IPA60_STAT_FLT_V6_BASE_REG) & 0x7ffffU;
	r4 = ioread32(ipa->reg_virt + U60_IPA60_STAT_RT_V4_BASE_REG) & 0x7ffffU;
	r6 = ioread32(ipa->reg_virt + U60_IPA60_STAT_RT_V6_BASE_REG) & 0x7ffffU;
	if (f4 == base_addr && f6 == base_addr &&
	    r4 == base_addr && r6 == base_addr)
		return 0;

	trans = ipa_cmd_trans_alloc(ipa, 4);
	if (!trans)
		return -EBUSY;

	ipa_cmd_register_write_add(trans, U60_IPA60_STAT_FLT_V4_BASE_REG,
				   base_addr, ~0U, false);
	ipa_cmd_register_write_add(trans, U60_IPA60_STAT_FLT_V6_BASE_REG,
				   base_addr, ~0U, false);
	ipa_cmd_register_write_add(trans, U60_IPA60_STAT_RT_V4_BASE_REG,
				   base_addr, ~0U, false);
	ipa_cmd_register_write_add(trans, U60_IPA60_STAT_RT_V6_BASE_REG,
				   base_addr, ~0U, false);
	gsi_trans_commit_wait(trans);

	ret = 0;
	dev_info(ipa->dev,
		 "u60_wdi3: restored FnR stats base=0x%x (was flt4=0x%x flt6=0x%x rt4=0x%x rt6=0x%x)\n",
		 base_addr, f4, f6, r4, r6);
	return ret;
}

static bool u60_wdi3_read_fnr_counter(struct ipa *ipa, u8 cnt_id,
				      u64 *out_pkts, u64 *out_bytes)
{
	const struct ipa_mem *fnr_mem;
	u32 off, pkts_hash, pkts_nhash, bytes_lo, bytes_hi;

	if (!ipa || !READ_ONCE(g_wdi3.fnr_stats_ready) ||
	    READ_ONCE(g_wdi3.suspended) || !READ_ONCE(g_wdi3.pm_held) ||
	    cnt_id == 0 || cnt_id > U60_AP_FNR_CNT_MAX)
		return false;

	fnr_mem = ipa_mem_find(ipa, IPA_MEM_STATS_FILTER_ROUTE);
	if (!fnr_mem || (u32)cnt_id * 16U > fnr_mem->size)
		return false;

	off = ipa->mem_offset + fnr_mem->offset + ((u32)(cnt_id - 1U) * 16U);
	pkts_hash = ioread32(ipa->mem_virt + off + 0);
	pkts_nhash = ioread32(ipa->mem_virt + off + 4);
	bytes_lo = ioread32(ipa->mem_virt + off + 8);
	bytes_hi = ioread32(ipa->mem_virt + off + 12);

	if (out_pkts)
		*out_pkts = (u64)pkts_hash + (u64)pkts_nhash;
	if (out_bytes)
		*out_bytes = (u64)bytes_lo | ((u64)bytes_hi << 32);
	return true;
}

/*
 * Compile & atomically commit double-buffered 64-bit IPv4 + IPv6 filter rule-sets
 * on ep 1 (WLAN2_PROD):
 *   - Priority 10: Active offloaded UL 5-tuple hardware flows -> Modem UL rt_tbl_idx (ep 27)
 *   - Priority 255: Catch-all Exception Filter rule -> AP_LAN_RX (ep 46)
 *   - 8-byte 0ULL terminator
 */
static int u60_wdi3_commit_ep1_filters_locked(struct ipa *ipa)
{
	const struct ipa_mem *v4_mem = ipa_mem_find(ipa, IPA_MEM_V4_FILTER);
	const struct ipa_mem *v6_mem = ipa_mem_find(ipa, IPA_MEM_V6_FILTER);
	struct gsi_trans *trans;
	u8 next_bank;
	void *bank_virt;
	dma_addr_t bank_dma, v4_rule_dma, v6_rule_dma, ptrs_dma;
	__le64 *v4_p, *v6_p, *ptrs;
	u8 v4_cnt_exc, v6_cnt_exc;
	u32 ep1_slot, i;
	int ret, pm_ret;
	bool need_temp_pm = false;

	if (!ipa || !v4_mem || !v6_mem || !(ipa->filtered & BIT_ULL(U60_WDI3_EP_RX)))
		return -EINVAL;

	if (!g_wdi3.pm_held) {
		pm_ret = pm_runtime_get_sync(ipa->dev);
		if (pm_ret < 0) {
			pm_runtime_put_noidle(ipa->dev);
			return pm_ret;
		}
		need_temp_pm = true;
	}

	ret = u60_wdi3_ensure_rule_workspace_locked(ipa);
	if (ret)
		goto out_pm;

	(void)u60_wdi3_ensure_fnr_base_regs_locked(ipa);

	next_bank = g_wdi3.active_bank ^ 1U;
	bank_virt = g_wdi3.rule_virt + (size_t)next_bank * U60_WDI3_BANK_STRIDE;
	bank_dma = g_wdi3.rule_dma + (dma_addr_t)next_bank * U60_WDI3_BANK_STRIDE;
	memset(bank_virt, 0, U60_WDI3_BANK_STRIDE);

	v4_p = bank_virt + U60_WDI3_BANK_V4_OFF;
	v4_rule_dma = bank_dma + U60_WDI3_BANK_V4_OFF;

	v6_p = bank_virt + U60_WDI3_BANK_V6_OFF;
	v6_rule_dma = bank_dma + U60_WDI3_BANK_V6_OFF;

	v4_cnt_exc = g_wdi3.fnr_stats_ready ? U60_CNT_UL_V4_EXC : 0;
	v6_cnt_exc = g_wdi3.fnr_stats_ready ? U60_CNT_UL_V6_EXC : 0;

	/* 0. Prepend priority-1 TCP FIN/SYN/RST exception rules -> EP 46 */
	v4_p = u60_emit_tcp_ctrl_exc_rules(v4_p, v4_cnt_exc,
					   U60_RULE_ID_TCP_CTRL_V4_BASE);
	v6_p = u60_emit_tcp_ctrl_exc_rules(v6_p, v6_cnt_exc,
					   U60_RULE_ID_TCP_CTRL_V6_BASE);

	/* 1. Emit active IPv4 UL 5-tuple offload rules if Modem IPv4 UL route is ready */
	if (g_wdi3.modem_v4_ul_valid) {
		u32 emitted4 = 0;
		u8 manual_act = g_wdi3.ul_v4_nat_en ?
				U60_FLT_ACT_PASS_TO_SRC_NAT :
				U60_FLT_ACT_PASS_TO_ROUTING;
		bool has_q6_v4_rid = (g_wdi3.modem_v4_ul_rule_id >= 0x300U &&
				      g_wdi3.modem_v4_ul_rule_id < 0x3ffU);

		for (i = 0; i < U60_WDI3_MAX_BI_CONNS && emitted4 < 146U; i++) {
			struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[i];
			struct ipa_u60_ul_flow_spec sp = {};
			u16 rid;
			u8 cid;

			if (!c->slot_used || !c->hw_installed || c->is_ipv6)
				continue;
			rid = has_q6_v4_rid ? g_wdi3.modem_v4_ul_rule_id : c->ul_rule_id;
			c->ul_rule_id = rid;
			sp.is_ipv6 = false;
			sp.ip_proto = c->ip_proto;
			sp.v4.saddr = c->v4.priv_ip;
			sp.v4.daddr = c->v4.target_ip;
			sp.sport = c->priv_port;
			sp.dport = c->target_port;
			cid = g_wdi3.fnr_stats_ready ? c->ul_cnt_id : 0;
			v4_p = u60_emit_ipv4_5tuple_rule(v4_p, &sp,
							 g_wdi3.modem_v4_ul_rt_idx,
							 cid, 10, rid,
							 U60_FLT_ACT_PASS_TO_SRC_NAT,
							 g_wdi3.ul_v4_pdn_idx,
							 false);
			emitted4++;
		}

		for (i = 0; i < U60_WDI3_MAX_UL_V4_FLOWS && emitted4 < 146U; i++) {
			struct u60_ul_flow_entry *f = &g_wdi3.ul_v4_flows[i];
			u8 cid = g_wdi3.fnr_stats_ready ? f->cnt_id : 0;
			u16 rid;

			if (!f->active)
				continue;
			rid = has_q6_v4_rid ? g_wdi3.modem_v4_ul_rule_id : f->rule_id;
			f->rule_id = rid;
			v4_p = u60_emit_ipv4_5tuple_rule(v4_p, &f->spec,
							 g_wdi3.modem_v4_ul_rt_idx,
							 cid, 10, rid,
							 manual_act, g_wdi3.ul_v4_pdn_idx,
							 false);
			emitted4++;
		}
	}

	/* 2. Emit active IPv6 UL 5-tuple offload rules if Modem IPv6 UL route is ready */
	if (g_wdi3.modem_v6_ul_valid) {
		u32 emitted6 = 0;
		bool has_q6_v6_rid = (g_wdi3.modem_v6_ul_rule_id >= 0x300U &&
				      g_wdi3.modem_v6_ul_rule_id < 0x3ffU);

		for (i = 0; i < U60_WDI3_MAX_BI_CONNS && emitted6 < 154U; i++) {
			struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[i];
			struct ipa_u60_ul_flow_spec sp = {};
			u16 rid;
			u8 cid;

			if (!c->slot_used || !c->hw_installed || !c->is_ipv6)
				continue;
			rid = has_q6_v6_rid ? g_wdi3.modem_v6_ul_rule_id : c->ul_rule_id;
			c->ul_rule_id = rid;
			sp.is_ipv6 = true;
			sp.ip_proto = c->ip_proto;
			sp.v6.saddr = c->v6.sta_ip;
			sp.v6.daddr = c->v6.target_ip;
			sp.sport = c->priv_port;
			sp.dport = c->target_port;
			cid = g_wdi3.fnr_stats_ready ? c->ul_cnt_id : 0;
			v6_p = u60_emit_ipv6_5tuple_rule(v6_p, &sp,
							 g_wdi3.modem_v6_ul_rt_idx,
							 cid, 10, rid,
							 U60_FLT_ACT_PASS_TO_ROUTING,
							 false);
			emitted6++;
		}

		for (i = 0; i < U60_WDI3_MAX_UL_V6_FLOWS && emitted6 < 154U; i++) {
			struct u60_ul_flow_entry *f = &g_wdi3.ul_v6_flows[i];
			u8 cid = g_wdi3.fnr_stats_ready ? f->cnt_id : 0;
			u16 rid;

			if (!f->active)
				continue;
			rid = has_q6_v6_rid ? g_wdi3.modem_v6_ul_rule_id : f->rule_id;
			f->rule_id = rid;
			v6_p = u60_emit_ipv6_5tuple_rule(v6_p, &f->spec,
							 g_wdi3.modem_v6_ul_rt_idx,
							 cid, 10, rid,
							 U60_FLT_ACT_PASS_TO_ROUTING,
							 false);
			emitted6++;
		}
	}

	/* 3. Append priority-255 catch-all Exception rule -> ep 46 + 0ULL terminator */
	v4_p[0] = cpu_to_le64(u60_ipa55_flt_hdr_pack(U60_FLT_EQ_OFFSET_MEQ32_0,
						     0, v4_cnt_exc, 255,
						     U60_RULE_ID_EXC_V4,
						     U60_FLT_ACT_PASS_TO_EXCEPTION,
						     0, true));
	v4_p[1] = cpu_to_le64(0);
	v4_p[2] = cpu_to_le64(0);
	v4_p[3] = cpu_to_le64(0); /* terminator */

	v6_p[0] = cpu_to_le64(u60_ipa55_flt_hdr_pack(U60_FLT_EQ_OFFSET_MEQ32_0,
						     0, v6_cnt_exc, 255,
						     U60_RULE_ID_EXC_V6,
						     U60_FLT_ACT_PASS_TO_EXCEPTION,
						     0, true));
	v6_p[1] = cpu_to_le64(0);
	v6_p[2] = cpu_to_le64(0);
	v6_p[3] = cpu_to_le64(0); /* terminator */

	ptrs = g_wdi3.rule_virt + U60_WDI3_PTRS_OFF + (next_bank * 16U);
	ptrs_dma = g_wdi3.rule_dma + U60_WDI3_PTRS_OFF + (next_bank * 16U);
	ptrs[0] = cpu_to_le64(v4_rule_dma);
	ptrs[1] = cpu_to_le64(v6_rule_dma);
	dma_wmb();

	ep1_slot = hweight64(ipa->filtered & (BIT_ULL(U60_WDI3_EP_RX) - 1));

	trans = ipa_cmd_trans_alloc(ipa, 2);
	if (!trans) {
		ret = -EBUSY;
		goto out_pm;
	}

	ipa_cmd_dma_shared_mem_add(trans,
				   v4_mem->offset + (1 + ep1_slot) * sizeof(__le64),
				   sizeof(__le64), ptrs_dma, true);
	ipa_cmd_dma_shared_mem_add(trans,
				   v6_mem->offset + (1 + ep1_slot) * sizeof(__le64),
				   sizeof(__le64), ptrs_dma + sizeof(__le64), true);
	gsi_trans_commit_wait(trans);

	ret = ipa_table_hash_flush(ipa);
	if (!ret) {
		g_wdi3.active_bank = next_bank;
		g_wdi3.flt_commits++;
	}

out_pm:
	if (need_temp_pm)
		pm_runtime_put_autosuspend(ipa->dev);
	return ret;
}

static u32 u60_wdi3_build_rx_scratch2(const struct ipa_u60_wdi3_wlan_params *w,
				      u8 qmap_id)
{
	u32 meta_reg_words = (0x101cU + 0x100U * U60_WDI3_EP_RX) / 4U; /* 0x447 */

	return 8U |
	       (((u32)qmap_id & 0xffU) << 5) |
	       ((w->rx_metadata_v1a ? 1U : 0U) << 13) |
	       (meta_reg_words << 16);
}

static void u60_wdi3_update_rx_qmap_id_locked(void)
{
	struct ipa *ipa = g_wdi3.ipa;
	const struct reg *reg;
	u32 s2;

	if (!ipa || !g_wdi3.pipes_active || g_wdi3.suspended)
		return;

	s2 = u60_wdi3_build_rx_scratch2(&g_wdi3.wlan, g_wdi3.wan_mux_id);
	mutex_lock(&ipa->gsi.mutex);
	reg = gsi_reg(&ipa->gsi, CH_C_SCRATCH_2);
	iowrite32(s2, ipa->gsi.virt + reg_n_offset(reg, U60_WDI3_CH_RX));
	mutex_unlock(&ipa->gsi.mutex);
	g_wdi3.rx_scratch2_cur = s2;
}

/*
 * Parse a live 64-bit IPAv6.0 hardware filter rule list created by MPSS for
 * EP 2 (AP_MODEM_TX, modem_cfg_emb_pipe_flt = true) in SMEM_IPA_FILTER_TABLE
 * (497) or IPA local SRAM to discover the exact live Modem UL rt_tbl_idx and
 * Q6 UL rule_id for wan_mux_id (1 for rmnet_data0) across IPv4 and IPv6 PDNs.
 */
static void u60_wdi3_scan_ep2_hw_table_locked(struct ipa *ipa, enum ipa_mem_id mem_id,
					      bool is_ipv6, u32 ptr_slot)
{
	static const u8 eq_extra_b[16] = {
		1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 0, 1
	};
	static const u8 eq_rest_b[16] = {
		0, 0, 0, 32, 32, 8, 8, 8, 8, 8, 4, 4, 4, 4, 4, 0
	};
	const struct ipa_mem *tbl_mem;
	u32 base_off, ep2_slot, ptr_off, lo, hi, pos = 0, max_words = 0;
	u64 flt_bmap, hwaddr, sysaddr;
	const u8 *smem_base = NULL;
	size_t smem_sz = 0;
	bool from_sram = false;
	u32 sram_off = 0;

	if (!ipa || !g_wdi3.pm_held || g_wdi3.suspended)
		return;

	tbl_mem = ipa_mem_find(ipa, mem_id);
	if (!tbl_mem || tbl_mem->size < 32)
		return;

	base_off = ipa->mem_offset + tbl_mem->offset;
	if (base_off + 16U > ipa->mem_size)
		return;

	flt_bmap = (u64)ioread32(ipa->mem_virt + base_off) |
		   ((u64)ioread32(ipa->mem_virt + base_off + 4U) << 32);
	if (!(flt_bmap & BIT_ULL(U60_WDI3_EP_MODEM_UL)))
		return;

	ep2_slot = hweight64(flt_bmap & (BIT_ULL(U60_WDI3_EP_MODEM_UL) - 1));
	ptr_off = base_off + (1U + ep2_slot) * 8U;
	if (ptr_off + 8U > ipa->mem_size)
		return;

	lo = ioread32(ipa->mem_virt + ptr_off);
	hi = ioread32(ipa->mem_virt + ptr_off + 4U);
	hwaddr = (u64)lo | ((u64)hi << 32);
	if (ptr_slot < ARRAY_SIZE(g_wdi3.ep2_hw_ptrs))
		g_wdi3.ep2_hw_ptrs[ptr_slot] = hwaddr;

	sysaddr = hwaddr & ~1ULL;
	if (!hwaddr || (sysaddr & 0x7fULL))
		return;

	if (hwaddr & 1ULL) {
		/* Per ipahal_fltrt.c:84-86: local SRAM offset = (hwaddr / 128) * 8 = hwaddr >> 4 */
		sram_off = ((u32)(sysaddr >> 4)) & ~7U;
		if (sram_off < ipa->mem_offset || sram_off + 8U > ipa->mem_size)
			return;
		from_sram = true;
		max_words = min_t(u32, (ipa->mem_size - sram_off) / 8U, 256U);
	} else {
		void *sv = qcom_smem_get(U60_SMEM_HOST_MODEM,
					 U60_SMEM_IPA_FILTER_TABLE, &smem_sz);

		if (IS_ERR_OR_NULL(sv) || !smem_sz)
			return;
		if (ipa->smem_req_phys &&
		    sysaddr >= (u64)ipa->smem_req_phys &&
		    sysaddr + 8ULL <= (u64)ipa->smem_req_phys + smem_sz) {
			u64 rel = sysaddr - (u64)ipa->smem_req_phys;

			smem_base = (const u8 *)sv + rel;
			max_words = min_t(u32, (u32)((smem_sz - rel) / 8ULL), 512U);
		} else if (sysaddr + 8ULL <= smem_sz) {
			smem_base = (const u8 *)sv + sysaddr;
			max_words = min_t(u32, (u32)((smem_sz - sysaddr) / 8ULL), 512U);
		} else {
			return;
		}
	}

	while (pos < max_words) {
		u64 hdr, meta_w = 0;
		u16 en_rule, rule_id;
		u8 rt_idx, hw_act, qmi_act, eff_mux = 0;
		u32 extra_bytes = 0, rest_bytes = 0, meta_rest_off = 0;
		u32 hdr_plus_extra_b, total_b, rule_words, bit;
		u32 mmask = 0, mval = 0;
		bool ext_hdr, has_meta = false, is_pure_ack;

		if (from_sram) {
			u32 w0 = ioread32(ipa->mem_virt + sram_off + pos * 8U);
			u32 w1 = ioread32(ipa->mem_virt + sram_off + pos * 8U + 4U);

			hdr = (u64)w0 | ((u64)w1 << 32);
		} else {
			hdr = le64_to_cpu(*((const __le64 *)smem_base + pos));
		}

		if (!hdr)
			break;

		en_rule = (u16)(hdr & 0xffffULL);
		rt_idx = (u8)((hdr >> 16) & 0xffULL);
		ext_hdr = !!((hdr >> 40) & 1ULL);
		rule_id = (u16)((hdr >> 42) & 0x3ffULL);
		hw_act = (u8)((hdr >> 52) & 0x1fULL);
		if (hw_act > U60_FLT_ACT_PASS_TO_EXCEPTION ||
		    rt_idx >= 31U || rule_id < 2U || rule_id >= 0x3ffU)
			break;

		is_pure_ack = !!(en_rule & BIT(0));

		for (bit = 0; bit < 16; bit++) {
			if (!(en_rule & BIT(bit)))
				continue;
			if (bit == 9) {
				has_meta = true;
				meta_rest_off = rest_bytes;
			}
			extra_bytes += eq_extra_b[bit];
			rest_bytes += eq_rest_b[bit];
		}

		hdr_plus_extra_b = ALIGN(8U + (ext_hdr ? 2U : 0U) + extra_bytes, 8U);
		total_b = hdr_plus_extra_b + ALIGN(rest_bytes, 8U);
		rule_words = total_b / 8U;
		if (!rule_words || pos + rule_words > max_words)
			break;

		if (has_meta && (meta_rest_off & 7U) == 0) {
			u32 mw_idx = pos + (hdr_plus_extra_b + meta_rest_off) / 8U;

			if (from_sram) {
				u32 m0 = ioread32(ipa->mem_virt + sram_off + mw_idx * 8U);
				u32 m1 = ioread32(ipa->mem_virt + sram_off + mw_idx * 8U + 4U);

				meta_w = (u64)m0 | ((u64)m1 << 32);
			} else {
				meta_w = le64_to_cpu(*((const __le64 *)smem_base + mw_idx));
			}
			mmask = (u32)(meta_w & 0xffffffffULL);
			mval = (u32)(meta_w >> 32);

			if ((mmask & 0x00ff0000U) == 0x00ff0000U)
				eff_mux = (mval >> 16) & 0xffU;
			else if ((mmask & 0xff000000U) == 0xff000000U)
				eff_mux = (mval >> 24) & 0xffU;
			else if ((mmask & 0x000000ffU) == 0x000000ffU)
				eff_mux = mval & 0xffU;
		}

		/* Both IPAv6.0 HW and QMI ipa_filter_action_enum_v01 are 0-based:
		 *   0 = ROUTING, 1 = SRC_NAT, 2 = DST_NAT, 3 = EXCEPTION
		 */
		qmi_act = hw_act;

		if (g_wdi3.ep2_hw_spec_cnt < U60_WDI3_MAX_QMI_SPECS) {
			struct u60_qmi_ul_spec_record *r =
				&g_wdi3.ep2_hw_specs[g_wdi3.ep2_hw_spec_cnt++];

			r->mux_id = eff_mux;
			r->is_ipv6 = is_ipv6;
			r->is_pure_ack = is_pure_ack;
			r->has_meta = has_meta;
			r->qmi_action = qmi_act;
			r->rt_tbl_idx = rt_idx;
			r->rule_id = rule_id;
			r->meta_mask = mmask;
			r->meta_val = mval;
			r->valid = true;
		}

		pos += rule_words;
	}
}

static int u60_score_modem_ul_candidate(const struct u60_qmi_ul_spec_record *r,
					bool from_ep2_hw, u8 wan_mux_id)
{
	if (!r || !r->valid)
		return 0;
	/* Only ROUTING (0) or SRC_NAT (1); never DST_NAT (2) or EXCEPTION (3) */
	if (r->qmi_action != 0U && r->qmi_action != 1U)
		return 0;
	if (r->rt_tbl_idx == 0 || r->rt_tbl_idx >= 16U)
		return 0;
	if (r->rule_id < 0x300U || r->rule_id >= 0x3ffU)
		return 0;
	/* Skip Q6 XLAT placeholder rules (0x89abcdef) */
	if (r->meta_val == 0x89abcdefU)
		return 0;
	/* Strictly reject rules pinned to a different PDN mux_id (e.g. IMS VoNR)! */
	if (r->mux_id != 0 && r->mux_id != wan_mux_id)
		return 0;

	if (from_ep2_hw) {
		if (r->has_meta && r->mux_id == wan_mux_id)
			return r->is_pure_ack ? 50 : 55;
		return r->is_pure_ack ? 20 : 25;
	}

	if (r->mux_id == wan_mux_id)
		return r->is_pure_ack ? 40 : 45;
	return r->is_pure_ack ? 30 : 35;
}

static void u60_wdi3_select_modem_ul_routes_locked(void)
{
	int best4_score = 0, best6_score = 0;
	u8 best4_rt = 0, best6_rt = 0;
	u16 best4_rid = 0, best6_rid = 0;
	u32 i;

	for (i = 0; i < g_wdi3.qmi_0x23_spec_cnt; i++) {
		const struct u60_qmi_ul_spec_record *r = &g_wdi3.qmi_0x23_specs[i];
		int sc = u60_score_modem_ul_candidate(r, false, g_wdi3.wan_mux_id);

		if (sc <= 0)
			continue;
		if (!r->is_ipv6 && sc > best4_score) {
			best4_score = sc;
			best4_rt = r->rt_tbl_idx;
			best4_rid = (u16)r->rule_id;
		} else if (r->is_ipv6 && sc > best6_score) {
			best6_score = sc;
			best6_rt = r->rt_tbl_idx;
			best6_rid = (u16)r->rule_id;
		}
	}

	for (i = 0; i < g_wdi3.ep2_hw_spec_cnt; i++) {
		const struct u60_qmi_ul_spec_record *r = &g_wdi3.ep2_hw_specs[i];
		int sc = u60_score_modem_ul_candidate(r, true, g_wdi3.wan_mux_id);

		if (sc <= 0)
			continue;
		/* For EP2 mux==0 catch-all rules (score <= 25), prefer last rule in table */
		if (!r->is_ipv6 && (sc > best4_score || (sc <= 25 && sc == best4_score))) {
			best4_score = sc;
			best4_rt = r->rt_tbl_idx;
			best4_rid = (u16)r->rule_id;
		} else if (r->is_ipv6 && (sc > best6_score || (sc <= 25 && sc == best6_score))) {
			best6_score = sc;
			best6_rt = r->rt_tbl_idx;
			best6_rid = (u16)r->rule_id;
		}
	}

	if (best4_score > 0) {
		g_wdi3.modem_v4_ul_valid = true;
		g_wdi3.modem_v4_ul_rt_idx = best4_rt;
		g_wdi3.modem_v4_ul_rule_id = best4_rid;
	} else {
		g_wdi3.modem_v4_ul_valid = false;
		g_wdi3.modem_v4_ul_rt_idx = 0;
		g_wdi3.modem_v4_ul_rule_id = 0;
	}

	if (best6_score > 0) {
		g_wdi3.modem_v6_ul_valid = true;
		g_wdi3.modem_v6_ul_rt_idx = best6_rt;
		g_wdi3.modem_v6_ul_rule_id = best6_rid;
	} else {
		g_wdi3.modem_v6_ul_valid = false;
		g_wdi3.modem_v6_ul_rt_idx = 0;
		g_wdi3.modem_v6_ul_rule_id = 0;
	}
}

static void u60_wdi3_refresh_modem_ul_routes_locked(void)
{
	struct ipa *ipa = g_wdi3.ipa;
	u8 prev_v4 = g_wdi3.modem_v4_ul_rt_idx;
	u8 prev_v6 = g_wdi3.modem_v6_ul_rt_idx;
	u16 prev_v4_rid = g_wdi3.modem_v4_ul_rule_id;
	u16 prev_v6_rid = g_wdi3.modem_v6_ul_rule_id;
	bool prev_v4_ok = g_wdi3.modem_v4_ul_valid;
	bool prev_v6_ok = g_wdi3.modem_v6_ul_valid;

	if (ipa && g_wdi3.pm_held && !g_wdi3.suspended) {
		g_wdi3.ep2_hw_spec_cnt = 0;
		memset(g_wdi3.ep2_hw_ptrs, 0, sizeof(g_wdi3.ep2_hw_ptrs));
		u60_wdi3_scan_ep2_hw_table_locked(ipa, IPA_MEM_V4_FILTER_HASHED, false, 0);
		u60_wdi3_scan_ep2_hw_table_locked(ipa, IPA_MEM_V4_FILTER, false, 1);
		u60_wdi3_scan_ep2_hw_table_locked(ipa, IPA_MEM_V6_FILTER_HASHED, true, 2);
		u60_wdi3_scan_ep2_hw_table_locked(ipa, IPA_MEM_V6_FILTER, true, 3);
	}

	u60_wdi3_select_modem_ul_routes_locked();

	if ((g_wdi3.modem_v4_ul_valid != prev_v4_ok ||
	     g_wdi3.modem_v4_ul_rt_idx != prev_v4 ||
	     g_wdi3.modem_v4_ul_rule_id != prev_v4_rid ||
	     g_wdi3.modem_v6_ul_valid != prev_v6_ok ||
	     g_wdi3.modem_v6_ul_rt_idx != prev_v6 ||
	     g_wdi3.modem_v6_ul_rule_id != prev_v6_rid) &&
	    ipa && g_wdi3.pipes_active &&
	    (g_wdi3.active_ul_v4_cnt || g_wdi3.active_ul_v6_cnt ||
	     g_wdi3.active_bi_v4_cnt || g_wdi3.active_bi_v6_cnt)) {
		(void)u60_wdi3_commit_ep1_filters_locked(ipa);
	}
}

static void u60_push_unique_q6_rule_id(u32 *arr, u32 *cnt, u32 max_cnt, u32 rid)
{
	u32 i;

	if (rid < 0x300U || rid >= 0x3ffU || *cnt >= max_cnt)
		return;
	for (i = 0; i < *cnt; i++) {
		if (arr[i] == rid)
			return;
	}
	arr[(*cnt)++] = rid;
}

/*
 * Ensure AP has notified Q6 MPSS via QMI_IPA_FILTER_INSTALLED_NOTIF_REQ_V01 (0x24)
 * that source_pipe_index = 1 (WLAN2_PROD) is tethered to embedded_pipe_index = 2
 * (AP_MODEM_TX) on embedded_call_mux_id = wan_mux_id with the active Q6 UL rule_ids.
 * Must be called in process/workqueue context WITHOUT g_wdi3.lock held.
 */
static int u60_wdi3_sync_wan_ul_qmi_notif(void)
{
	u32 rule_ids[64];
	u32 i, n = 0;
	u64 sig = 1469598103934665603ULL;
	struct ipa *ipa;
	u8 mux_id;
	u16 v4_rid, v6_rid;
	int rc;

	mutex_lock(&g_wdi3.lock);
	ipa = g_wdi3.ipa;
	if (!ipa || !g_wdi3.pipes_active || g_wdi3.pm_suspending) {
		mutex_unlock(&g_wdi3.lock);
		return -ENODEV;
	}

	u60_wdi3_refresh_modem_ul_routes_locked();
	mux_id = g_wdi3.wan_mux_id;
	v4_rid = g_wdi3.modem_v4_ul_rule_id;
	v6_rid = g_wdi3.modem_v6_ul_rule_id;

	u60_push_unique_q6_rule_id(rule_ids, &n, ARRAY_SIZE(rule_ids), v4_rid);
	u60_push_unique_q6_rule_id(rule_ids, &n, ARRAY_SIZE(rule_ids), v6_rid);

	for (i = 0; i < g_wdi3.qmi_0x23_spec_cnt; i++) {
		const struct u60_qmi_ul_spec_record *r = &g_wdi3.qmi_0x23_specs[i];

		if (r->valid && r->meta_val != 0x89abcdefU &&
		    (r->mux_id == mux_id || r->mux_id == 0))
			u60_push_unique_q6_rule_id(rule_ids, &n,
						   ARRAY_SIZE(rule_ids),
						   r->rule_id);
	}
	for (i = 0; i < g_wdi3.ep2_hw_spec_cnt; i++) {
		const struct u60_qmi_ul_spec_record *r = &g_wdi3.ep2_hw_specs[i];

		if (r->valid && r->has_meta && r->mux_id == mux_id)
			u60_push_unique_q6_rule_id(rule_ids, &n,
						   ARRAY_SIZE(rule_ids),
						   r->rule_id);
	}

	if (!n) {
		mutex_unlock(&g_wdi3.lock);
		return -EAGAIN;
	}

	sig = (sig ^ mux_id) * 1099511628211ULL;
	sig = (sig ^ n) * 1099511628211ULL;
	for (i = 0; i < n; i++)
		sig = (sig ^ rule_ids[i]) * 1099511628211ULL;

	if (g_wdi3.qmi_ul_0x24_notified && g_wdi3.qmi_ul_0x24_sig == sig) {
		mutex_unlock(&g_wdi3.lock);
		return 0;
	}
	mutex_unlock(&g_wdi3.lock);

	rc = ipa_u60_qmi_notify_wan_ul_fltr_installed(ipa, U60_WDI3_EP_RX,
						      U60_WDI3_EP_MODEM_UL,
						      mux_id, rule_ids, n);

	mutex_lock(&g_wdi3.lock);
	g_wdi3.qmi_ul_0x24_last_cnt = n;
	g_wdi3.qmi_ul_0x24_last_rc = rc;
	g_wdi3.qmi_ul_0x24_syncs++;
	if (!rc) {
		g_wdi3.qmi_ul_0x24_notified = true;
		g_wdi3.qmi_ul_0x24_sig = sig;
		if (g_wdi3.ipa)
			dev_info(g_wdi3.ipa->dev,
				 "u60_wdi3: registered WAN UL pipe=%u->emb=%u mux=%u q6_rules=%u (v4_id=%u v6_id=%u) via QMI 0x24\n",
				 U60_WDI3_EP_RX, U60_WDI3_EP_MODEM_UL, mux_id,
				 n, v4_rid, v6_rid);
	}
	mutex_unlock(&g_wdi3.lock);

	return rc;
}

void ipa_u60_wdi3_reset_modem_ul_routes(void)
{
	mutex_lock(&g_wdi3.lock);
	g_wdi3.qmi_0x23_spec_cnt = 0;
	memset(g_wdi3.qmi_0x23_specs, 0, sizeof(g_wdi3.qmi_0x23_specs));
	g_wdi3.qmi_ul_0x24_notified = false;
	g_wdi3.qmi_ul_0x24_sig = 0;
	u60_wdi3_select_modem_ul_routes_locked();
	mutex_unlock(&g_wdi3.lock);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_reset_modem_ul_routes);

void ipa_u60_wdi3_record_modem_ul_route(u8 mux_id, bool is_ipv6, u8 qmi_action,
					u8 rt_tbl_idx, u32 rule_id,
					u32 meta_mask, u32 meta_val,
					bool is_pure_ack)
{
	u8 eff_mux = mux_id;

	/* Extract mux_id from QMAP metadata equation if mux_id field wasn't set */
	if (!eff_mux && meta_mask) {
		if ((meta_mask & 0x00ff0000U) == 0x00ff0000U)
			eff_mux = (meta_val >> 16) & 0xffU;
		else if ((meta_mask & 0x000000ffU) == 0x000000ffU)
			eff_mux = meta_val & 0xffU;
		else if ((meta_mask & 0xff000000U) == 0xff000000U)
			eff_mux = (meta_val >> 24) & 0xffU;
	}

	mutex_lock(&g_wdi3.lock);
	if (g_wdi3.qmi_0x23_spec_cnt < U60_WDI3_MAX_QMI_SPECS) {
		struct u60_qmi_ul_spec_record *r =
			&g_wdi3.qmi_0x23_specs[g_wdi3.qmi_0x23_spec_cnt++];

		r->mux_id = eff_mux;
		r->is_ipv6 = is_ipv6;
		r->is_pure_ack = is_pure_ack;
		r->has_meta = (meta_mask != 0);
		r->qmi_action = qmi_action;
		r->rt_tbl_idx = rt_tbl_idx;
		r->rule_id = rule_id;
		r->meta_mask = meta_mask;
		r->meta_val = meta_val;
		r->valid = true;
	}
	u60_wdi3_select_modem_ul_routes_locked();
	mutex_unlock(&g_wdi3.lock);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_record_modem_ul_route);

void ipa_u60_wdi3_commit_modem_ul_routes(void)
{
	mutex_lock(&g_wdi3.lock);
	u60_wdi3_update_rx_qmap_id_locked();
	u60_wdi3_refresh_modem_ul_routes_locked();
	if (g_wdi3.ipa && g_wdi3.pipes_allocated && g_wdi3.pm_held &&
	    !g_wdi3.suspended && !g_wdi3.pm_suspending)
		(void)u60_wdi3_commit_ep1_filters_locked(g_wdi3.ipa);
	if (g_wdi3.ipa && g_wdi3.pipes_active)
		schedule_work(&g_wdi3.qmi_dl_work);
	if (g_wdi3.ipa)
		dev_info(g_wdi3.ipa->dev,
			 "u60_wdi3: QMI UL routes synced (mux=%u v4=%d/rt%u/id%u v6=%d/rt%u/id%u 0x23_specs=%u ep2_specs=%u scratch2=0x%08x)\n",
			 g_wdi3.wan_mux_id,
			 g_wdi3.modem_v4_ul_valid, g_wdi3.modem_v4_ul_rt_idx,
			 g_wdi3.modem_v4_ul_rule_id,
			 g_wdi3.modem_v6_ul_valid, g_wdi3.modem_v6_ul_rt_idx,
			 g_wdi3.modem_v6_ul_rule_id,
			 g_wdi3.qmi_0x23_spec_cnt, g_wdi3.ep2_hw_spec_cnt,
			 g_wdi3.rx_scratch2_cur);
	mutex_unlock(&g_wdi3.lock);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_commit_modem_ul_routes);

static u8 u60_alloc_flow_cnt_id_locked(bool is_ipv6)
{
	u32 id;

	for (id = U60_CNT_FLOW_BASE; id <= U60_CNT_FLOW_LAST; id++) {
		if (!test_and_set_bit(id, g_wdi3.flow_cnt_used))
			return (u8)id;
	}
	return is_ipv6 ? U60_CNT_UL_V6_OFFLOAD_OVR : U60_CNT_UL_V4_OFFLOAD_OVR;
}

static void u60_free_flow_cnt_id_locked(u8 cnt_id)
{
	if (cnt_id >= U60_CNT_FLOW_BASE && cnt_id <= U60_CNT_FLOW_LAST)
		clear_bit(cnt_id, g_wdi3.flow_cnt_used);
}

static void u60_accum_and_free_flow_cnt_locked(struct ipa *ipa, u8 cnt_id,
					       bool is_ipv6)
{
	u64 p = 0, b = 0;

	if (cnt_id >= U60_CNT_FLOW_BASE && cnt_id <= U60_CNT_FLOW_LAST &&
	    u60_wdi3_read_fnr_counter(ipa, cnt_id, &p, &b)) {
		if (is_ipv6) {
			g_wdi3.cum_ul_v6_pkts += p;
			g_wdi3.cum_ul_v6_bytes += b;
		} else {
			g_wdi3.cum_ul_v4_pkts += p;
			g_wdi3.cum_ul_v4_bytes += b;
		}
	}
	u60_free_flow_cnt_id_locked(cnt_id);
}

static void u60_reset_fnr_single_counter_locked(struct ipa *ipa, u8 cnt_id)
{
	const struct ipa_mem *fnr_mem;
	struct gsi_trans *trans;

	if (!ipa || !g_wdi3.fnr_stats_ready || !g_wdi3.pm_held ||
	    g_wdi3.suspended || g_wdi3.pm_suspending ||
	    cnt_id < U60_CNT_FLOW_BASE || cnt_id > U60_CNT_FLOW_LAST)
		return;

	fnr_mem = ipa_mem_find(ipa, IPA_MEM_STATS_FILTER_ROUTE);
	if (!fnr_mem)
		return;

	trans = ipa_cmd_trans_alloc(ipa, 1);
	if (!trans)
		return;

	ipa_cmd_dma_shared_mem_add(trans,
				   fnr_mem->offset + ((u32)(cnt_id - 1U) * 16U),
				   16U,
				   g_wdi3.rule_dma + U60_WDI3_ZERO_OFF,
				   true);
	gsi_trans_commit_wait(trans);
}

int ipa_u60_wdi3_ul_flow_replace(const struct ipa_u60_ul_flow_spec *spec,
				 bool require_sta_peer)
{
	struct u60_ul_flow_entry *tbl, *slot = NULL;
	u32 max_entries, i;
	u16 base_rule_id;
	int free_idx = -1, ret;

	if (!spec || (spec->ip_proto != IPPROTO_TCP && spec->ip_proto != IPPROTO_UDP))
		return -EOPNOTSUPP;

	if (require_sta_peer && !u60_wdi3_has_authorized_peer_mac(spec->sta_mac))
		return -ENOENT;

	(void)u60_wdi3_sync_wan_ul_qmi_notif();

	mutex_lock(&g_wdi3.lock);
	if (!g_wdi3.ipa || !g_wdi3.pipes_active) {
		mutex_unlock(&g_wdi3.lock);
		return -ENODEV;
	}
	u60_wdi3_refresh_modem_ul_routes_locked();
	if (!g_wdi3.qmi_ul_0x24_notified) {
		mutex_unlock(&g_wdi3.lock);
		return -EAGAIN;
	}
	if (!spec->is_ipv6 && !g_wdi3.modem_v4_ul_valid) {
		mutex_unlock(&g_wdi3.lock);
		return -EAGAIN;
	}
	if (spec->is_ipv6 && !g_wdi3.modem_v6_ul_valid) {
		mutex_unlock(&g_wdi3.lock);
		return -EAGAIN;
	}

	tbl = spec->is_ipv6 ? g_wdi3.ul_v6_flows : g_wdi3.ul_v4_flows;
	max_entries = spec->is_ipv6 ? U60_WDI3_MAX_UL_V6_FLOWS : U60_WDI3_MAX_UL_V4_FLOWS;
	base_rule_id = spec->is_ipv6 ? U60_RULE_ID_UL_V6_BASE : U60_RULE_ID_UL_V4_BASE;

	for (i = 0; i < max_entries; i++) {
		if (tbl[i].active && tbl[i].spec.cookie == spec->cookie) {
			slot = &tbl[i];
			break;
		}
		if (!tbl[i].active && free_idx < 0)
			free_idx = (int)i;
	}

	if (!slot) {
		if (free_idx < 0) {
			mutex_unlock(&g_wdi3.lock);
			return -ENOSPC;
		}
		slot = &tbl[free_idx];
		memset(slot, 0, sizeof(*slot));
		slot->rule_id = base_rule_id + (u16)free_idx;
		slot->cnt_id = u60_alloc_flow_cnt_id_locked(spec->is_ipv6);
		u60_reset_fnr_single_counter_locked(g_wdi3.ipa, slot->cnt_id);
		slot->active = true;
		if (spec->is_ipv6)
			g_wdi3.active_ul_v6_cnt++;
		else
			g_wdi3.active_ul_v4_cnt++;
	}

	slot->spec = *spec;
	slot->last_used_jiffies = get_jiffies_64();
	(void)u60_wdi3_read_fnr_counter(g_wdi3.ipa, slot->cnt_id,
					&slot->last_hw_pkts, &slot->last_hw_bytes);

	ret = u60_wdi3_commit_ep1_filters_locked(g_wdi3.ipa);
	if (ret) {
		u60_free_flow_cnt_id_locked(slot->cnt_id);
		slot->active = false;
		if (spec->is_ipv6)
			g_wdi3.active_ul_v6_cnt--;
		else
			g_wdi3.active_ul_v4_cnt--;
	}
	mutex_unlock(&g_wdi3.lock);
	return ret;
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_ul_flow_replace);

int ipa_u60_wdi3_ul_flow_destroy(unsigned long cookie)
{
	u32 i;
	bool changed = false;
	int ret = 0;

	mutex_lock(&g_wdi3.lock);
	for (i = 0; i < U60_WDI3_MAX_UL_V4_FLOWS; i++) {
		if (g_wdi3.ul_v4_flows[i].active &&
		    g_wdi3.ul_v4_flows[i].spec.cookie == cookie) {
			u60_accum_and_free_flow_cnt_locked(g_wdi3.ipa,
							   g_wdi3.ul_v4_flows[i].cnt_id,
							   false);
			g_wdi3.ul_v4_flows[i].active = false;
			if (g_wdi3.active_ul_v4_cnt)
				g_wdi3.active_ul_v4_cnt--;
			changed = true;
		}
	}
	for (i = 0; i < U60_WDI3_MAX_UL_V6_FLOWS; i++) {
		if (g_wdi3.ul_v6_flows[i].active &&
		    g_wdi3.ul_v6_flows[i].spec.cookie == cookie) {
			u60_accum_and_free_flow_cnt_locked(g_wdi3.ipa,
							   g_wdi3.ul_v6_flows[i].cnt_id,
							   true);
			g_wdi3.ul_v6_flows[i].active = false;
			if (g_wdi3.active_ul_v6_cnt)
				g_wdi3.active_ul_v6_cnt--;
			changed = true;
		}
	}
	if (changed && g_wdi3.ipa && g_wdi3.pipes_active)
		ret = u60_wdi3_commit_ep1_filters_locked(g_wdi3.ipa);
	mutex_unlock(&g_wdi3.lock);

	return changed ? ret : -ENOENT;
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_ul_flow_destroy);

int ipa_u60_wdi3_ul_flow_stats(unsigned long cookie, u64 *delta_pkts,
			       u64 *delta_bytes, u64 *last_used_jiffies)
{
	struct u60_ul_flow_entry *f = NULL;
	u64 cur_pkts = 0, cur_bytes = 0, dp = 0, db = 0;
	u32 i;

	mutex_lock(&g_wdi3.lock);
	for (i = 0; i < U60_WDI3_MAX_UL_V4_FLOWS; i++) {
		if (g_wdi3.ul_v4_flows[i].active &&
		    g_wdi3.ul_v4_flows[i].spec.cookie == cookie) {
			f = &g_wdi3.ul_v4_flows[i];
			break;
		}
	}
	if (!f) {
		for (i = 0; i < U60_WDI3_MAX_UL_V6_FLOWS; i++) {
			if (g_wdi3.ul_v6_flows[i].active &&
			    g_wdi3.ul_v6_flows[i].spec.cookie == cookie) {
				f = &g_wdi3.ul_v6_flows[i];
				break;
			}
		}
	}
	if (!f) {
		mutex_unlock(&g_wdi3.lock);
		return -ENOENT;
	}

	if (f->cnt_id >= U60_CNT_FLOW_BASE &&
	    u60_wdi3_read_fnr_counter(g_wdi3.ipa, f->cnt_id, &cur_pkts, &cur_bytes)) {
		if (cur_pkts >= f->last_hw_pkts)
			dp = cur_pkts - f->last_hw_pkts;
		if (cur_bytes >= f->last_hw_bytes)
			db = cur_bytes - f->last_hw_bytes;
		if (dp > 0) {
			f->last_hw_pkts = cur_pkts;
			f->last_hw_bytes = cur_bytes;
			f->last_used_jiffies = get_jiffies_64();
		}
	}

	if (delta_pkts)
		*delta_pkts = dp;
	if (delta_bytes)
		*delta_bytes = db;
	if (last_used_jiffies)
		*last_used_jiffies = f->last_used_jiffies;
	mutex_unlock(&g_wdi3.lock);
	return 0;
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_ul_flow_stats);

/* ---------- Stage 3: IPAv6.0 DDR IPv4 NAT, AP 802.3 DL Routes, QMI 0x37 & TC_SETUP_FT ---------- */
static u16 u60_nat_calc_ip_cksum(u32 pub_ip_h, u32 priv_ip_h)
{
	u32 cksum = 0;
	u32 inv_priv = ~priv_ip_h;

	cksum += (pub_ip_h & 0xffffU);
	cksum += (pub_ip_h >> 16);
	if (cksum >> 16)
		cksum = (cksum & 0xffffU) + 1U;

	cksum += (inv_priv & 0xffffU);
	if (cksum >> 16)
		cksum = (cksum & 0xffffU) + 1U;

	cksum += (inv_priv >> 16);
	if (cksum >> 16)
		cksum = (cksum & 0xffffU) + 1U;

	return (u16)cksum;
}

static u16 u60_nat_calc_l4_cksum(u32 pub_ip_h, u16 pub_port_h,
				 u32 priv_ip_h, u16 priv_port_h)
{
	u32 cksum = 0;
	u32 inv_priv = ~priv_ip_h;
	u16 inv_pport = (u16)(~priv_port_h);

	cksum += (pub_ip_h & 0xffffU);
	cksum += (pub_ip_h >> 16);
	if (cksum >> 16)
		cksum = (cksum & 0xffffU) + 1U;

	cksum += pub_port_h;
	if (cksum >> 16)
		cksum = (cksum & 0xffffU) + 1U;

	cksum += (inv_priv & 0xffffU);
	if (cksum >> 16)
		cksum = (cksum & 0xffffU) + 1U;

	cksum += (inv_priv >> 16);
	if (cksum >> 16)
		cksum = (cksum & 0xffffU) + 1U;

	cksum += inv_pport;
	if (cksum >> 16)
		cksum = (cksum & 0xffffU) + 1U;

	return (u16)cksum;
}

static u16 u60_nat_dst_hash(u32 pub_ip_h, u32 trgt_ip_h, u16 trgt_port_h,
			    u16 pub_port_h, u8 proto)
{
	u16 sz_mask = (u16)(U60_NAT_BASE_ENTRIES - 1U);
	u16 h = ((u16)trgt_ip_h) ^
		((u16)(trgt_ip_h >> 16)) ^
		trgt_port_h ^
		pub_port_h ^
		(u16)proto ^
		((u16)pub_ip_h) ^
		((u16)(pub_ip_h >> 16));

	h &= sz_mask;
	return h ? h : sz_mask;
}

static u16 u60_nat_src_hash(u32 priv_ip_h, u16 priv_port_h, u32 trgt_ip_h,
			    u16 trgt_port_h, u8 proto)
{
	u16 sz_mask = (u16)(U60_NAT_BASE_ENTRIES - 1U);
	u16 h = ((u16)priv_ip_h) ^
		((u16)(priv_ip_h >> 16)) ^
		priv_port_h ^
		((u16)trgt_ip_h) ^
		((u16)(trgt_ip_h >> 16)) ^
		trgt_port_h ^
		(u16)proto;

	h &= sz_mask;
	return h ? h : sz_mask;
}

static struct u60_ipa_nat_v4_entry *u60_nat_entry_ptr(u16 abs_idx)
{
	if (!g_wdi3.nat_virt || abs_idx == 0 || abs_idx >= U60_NAT_TOTAL_ENTRIES)
		return NULL;
	if (abs_idx < U60_NAT_BASE_ENTRIES)
		return (struct u60_ipa_nat_v4_entry *)(g_wdi3.nat_virt + U60_NAT_BASE_OFF) +
		       abs_idx;
	return (struct u60_ipa_nat_v4_entry *)(g_wdi3.nat_virt + U60_NAT_EXPN_OFF) +
	       (abs_idx - U60_NAT_BASE_ENTRIES);
}

static struct u60_ipa_nat_indx_entry *u60_nat_indx_ptr(u16 abs_idx)
{
	if (!g_wdi3.nat_virt || abs_idx == 0 || abs_idx >= U60_NAT_TOTAL_ENTRIES)
		return NULL;
	if (abs_idx < U60_NAT_BASE_ENTRIES)
		return (struct u60_ipa_nat_indx_entry *)(g_wdi3.nat_virt + U60_NAT_INDX_BASE_OFF) +
		       abs_idx;
	return (struct u60_ipa_nat_indx_entry *)(g_wdi3.nat_virt + U60_NAT_INDX_EXPN_OFF) +
	       (abs_idx - U60_NAT_BASE_ENTRIES);
}

static int u60_nat_table_dma_one_locked(struct ipa *ipa, u8 tbl_type,
					u32 offset, u16 data)
{
	struct gsi_trans *trans;

	if (!g_wdi3.pipes_active || !g_wdi3.pm_held ||
	    g_wdi3.suspended || g_wdi3.pm_suspending) {
		u32 base_off = U60_NAT_BASE_OFF;

		if (!g_wdi3.nat_virt)
			return 0;
		switch (tbl_type) {
		case U60_NAT_TBL_BASE:
			base_off = U60_NAT_BASE_OFF;
			break;
		case U60_NAT_TBL_EXPN:
			base_off = U60_NAT_EXPN_OFF;
			break;
		case U60_NAT_TBL_INDX:
			base_off = U60_NAT_INDX_BASE_OFF;
			break;
		case U60_NAT_TBL_INDX_EXPN:
			base_off = U60_NAT_INDX_EXPN_OFF;
			break;
		default:
			return -EINVAL;
		}
		if (base_off + offset + sizeof(__le16) <= U60_NAT_DMA_BYTES) {
			*(__le16 *)((u8 *)g_wdi3.nat_virt + base_off + offset) =
				cpu_to_le16(data);
			dma_wmb();
		}
		return 0;
	}

	/* Prepend IPAHAL_HPS_CLEAR NO-OP so IPA drains in-flight packets
	 * before mutating DDR NAT / on-chip NAT SRAM cache (ipa_nat.c:2238).
	 */
	trans = ipa_cmd_trans_alloc(ipa, 2);
	if (!trans)
		return -EBUSY;
	ipa_cmd_register_write_add(trans, 0, 0, 0, false);
	ipa_u60_cmd_table_dma_add(trans, tbl_type, offset, data);
	gsi_trans_commit_wait(trans);
	return 0;
}

static void u60_wdi3_teardown_bi_conn_hw_locked(struct u60_bi_conn_entry *c,
						bool *out_need_commit);

static int u60_wdi3_ensure_nat_init_locked(struct ipa *ipa, u32 pub_ip_h)
{
	const struct ipa_mem *pdn_mem;
	struct u60_ipa_pdn_entry *pdn;
	struct gsi_trans *trans;

	BUILD_BUG_ON(sizeof(struct u60_ipa_nat_v4_entry) != 32);
	BUILD_BUG_ON(offsetof(struct u60_ipa_nat_v4_entry, next_index) != U60_NAT_FIELD_NEXT_OFF);
	BUILD_BUG_ON(offsetof(struct u60_ipa_nat_v4_entry, flags) != U60_NAT_FIELD_FLAGS_OFF);
	BUILD_BUG_ON(offsetof(struct u60_ipa_nat_v4_entry, protocol) != U60_NAT_FIELD_PROTO_OFF + 1);
	BUILD_BUG_ON(sizeof(struct u60_ipa_nat_indx_entry) != 4);
	BUILD_BUG_ON(sizeof(struct u60_ipa_pdn_entry) != 16);

	if (!ipa || !pub_ip_h)
		return -EINVAL;

	pdn_mem = ipa_mem_find(ipa, IPA_MEM_PDN_CONFIG);
	if (!pdn_mem || pdn_mem->size < sizeof(struct u60_ipa_pdn_entry))
		return -ENODEV;

	if (!g_wdi3.nat_virt) {
		g_wdi3.nat_virt = dma_alloc_coherent(ipa->dev, U60_NAT_DMA_BYTES,
						     &g_wdi3.nat_dma, GFP_KERNEL);
		if (!g_wdi3.nat_virt)
			return -ENOMEM;
		if (WARN_ON(g_wdi3.nat_dma & 0x7f)) {
			dma_free_coherent(ipa->dev, U60_NAT_DMA_BYTES,
					  g_wdi3.nat_virt, g_wdi3.nat_dma);
			g_wdi3.nat_virt = NULL;
			g_wdi3.nat_dma = 0;
			return -EINVAL;
		}
	}

	if (g_wdi3.nat_hw_ready && g_wdi3.nat_pub_ip_h == pub_ip_h)
		return 0;

	if (g_wdi3.nat_hw_ready && g_wdi3.nat_pub_ip_h != pub_ip_h) {
		u32 k;

		for (k = 0; k < U60_WDI3_MAX_BI_CONNS; k++) {
			if (g_wdi3.bi_conns[k].slot_used &&
			    !g_wdi3.bi_conns[k].is_ipv6) {
				if (g_wdi3.bi_conns[k].hw_installed) {
					g_wdi3.bi_conns[k].nat_abs_idx = 0;
					g_wdi3.bi_conns[k].indx_abs_idx = 0;
					u60_wdi3_teardown_bi_conn_hw_locked(
						&g_wdi3.bi_conns[k], NULL);
				}
				memset(&g_wdi3.bi_conns[k], 0,
				       sizeof(g_wdi3.bi_conns[k]));
			}
		}
	}

	/* Initialize or re-initialize (on WAN IP change) DDR NAT & PDN[0] */
	memset(g_wdi3.nat_virt, 0, U60_NAT_DMA_BYTES);
	pdn = (struct u60_ipa_pdn_entry *)(g_wdi3.nat_virt + U60_NAT_PDN_OFF);
	pdn->public_ip = cpu_to_le32(pub_ip_h);
	pdn->src_metadata = cpu_to_le32(((u32)g_wdi3.wan_mux_id & 0xffU) << 16);
	pdn->dst_metadata = 0;
	pdn->reserved = 0;
	dma_wmb();

	trans = ipa_cmd_trans_alloc(ipa, 3);
	if (!trans)
		return -EBUSY;

	/* HPS clear NO-OP + IP_V4_NAT_INIT (opcode 5) + PDN_CONFIG[0] SRAM DMA */
	ipa_cmd_register_write_add(trans, 0, 0, 0, false);
	ipa_u60_cmd_nat_v4_init_add(trans,
				    g_wdi3.nat_dma + U60_NAT_BASE_OFF,
				    g_wdi3.nat_dma + U60_NAT_EXPN_OFF,
				    g_wdi3.nat_dma + U60_NAT_INDX_BASE_OFF,
				    g_wdi3.nat_dma + U60_NAT_INDX_EXPN_OFF,
				    U60_NAT_BASE_ENTRIES - 1U,
				    U60_NAT_EXPN_ENTRIES,
				    pdn_mem->offset);
	ipa_cmd_dma_shared_mem_add(trans, pdn_mem->offset,
				   sizeof(struct u60_ipa_pdn_entry),
				   g_wdi3.nat_dma + U60_NAT_PDN_OFF, true);
	gsi_trans_commit_wait(trans);

	g_wdi3.nat_hw_ready = true;
	g_wdi3.nat_pub_ip_h = pub_ip_h;
	g_wdi3.nat_active_entries = 0;
	g_wdi3.ul_v4_nat_en = true;
	g_wdi3.ul_v4_pdn_idx = 0;

	dev_info(ipa->dev,
		 "u60_wdi3: initialized IPAv6.0 DDR IPv4 NAT (base=%u expn=%u pdn_ofst=0x%x pub_ip=%pI4h)\n",
		 U60_NAT_BASE_ENTRIES, U60_NAT_EXPN_ENTRIES,
		 pdn_mem->offset, &g_wdi3.nat_pub_ip_h);
	return 0;
}

static void u60_wdi3_nat_delete_locked(struct ipa *ipa, u16 nat_abs_idx,
				       u16 indx_abs_idx, u32 priv_ip_h,
				       u16 priv_port_h, u32 trgt_ip_h,
				       u16 trgt_port_h, u8 proto)
{
	struct u60_ipa_nat_v4_entry *ne;
	struct u60_ipa_nat_indx_entry *ie;

	if (!ipa || !g_wdi3.nat_hw_ready || !g_wdi3.nat_virt)
		return;

	/* 1. Unlink from Source NAT Index Table */
	ie = u60_nat_indx_ptr(indx_abs_idx);
	if (ie) {
		u16 inext = le16_to_cpu(ie->next_index);

		if (indx_abs_idx < U60_NAT_BASE_ENTRIES) {
			if (inext == 0) {
				(void)u60_nat_table_dma_one_locked(
					ipa, U60_NAT_TBL_INDX,
					(u32)indx_abs_idx * 4U + U60_NAT_INDX_ENTRY_OFF, 0);
				memset(ie, 0, sizeof(*ie));
			} else {
				struct u60_ipa_nat_indx_entry *n_ie = u60_nat_indx_ptr(inext);
				u16 n_tbl = n_ie ? le16_to_cpu(n_ie->tbl_entry) : 0;
				u16 n_nxt = n_ie ? le16_to_cpu(n_ie->next_index) : 0;
				struct u60_ipa_nat_v4_entry *prom_ne = u60_nat_entry_ptr(n_tbl);
				u32 k;

				(void)u60_nat_table_dma_one_locked(
					ipa, U60_NAT_TBL_INDX,
					(u32)indx_abs_idx * 4U + U60_NAT_INDX_ENTRY_OFF, n_tbl);
				(void)u60_nat_table_dma_one_locked(
					ipa, U60_NAT_TBL_INDX,
					(u32)indx_abs_idx * 4U + U60_NAT_INDX_NEXT_OFF, n_nxt);
				if (prom_ne)
					prom_ne->indx_tbl_entry = cpu_to_le16(indx_abs_idx);
				for (k = 0; k < U60_WDI3_MAX_BI_CONNS; k++) {
					if (g_wdi3.bi_conns[k].slot_used &&
					    g_wdi3.bi_conns[k].hw_installed &&
					    g_wdi3.bi_conns[k].indx_abs_idx == inext)
						g_wdi3.bi_conns[k].indx_abs_idx = indx_abs_idx;
				}
				if (inext >= U60_NAT_BASE_ENTRIES) {
					u32 islot = (u32)(inext - U60_NAT_BASE_ENTRIES);

					(void)u60_nat_table_dma_one_locked(
						ipa, U60_NAT_TBL_INDX_EXPN,
						islot * 4U + U60_NAT_INDX_ENTRY_OFF, 0);
					(void)u60_nat_table_dma_one_locked(
						ipa, U60_NAT_TBL_INDX_EXPN,
						islot * 4U + U60_NAT_INDX_NEXT_OFF, 0);
				}
				if (n_ie)
					memset(n_ie, 0, sizeof(*n_ie));
			}
		} else {
			u16 sh = u60_nat_src_hash(priv_ip_h, priv_port_h,
						  trgt_ip_h, trgt_port_h, proto);
			u16 cur = sh, guard = 0;
			u32 eslot = (u32)(indx_abs_idx - U60_NAT_BASE_ENTRIES);

			while (cur && guard++ < U60_NAT_EXPN_ENTRIES + 2U) {
				struct u60_ipa_nat_indx_entry *ce = u60_nat_indx_ptr(cur);
				u16 cnxt;

				if (!ce)
					break;
				cnxt = le16_to_cpu(ce->next_index);
				if (cnxt == indx_abs_idx) {
					u8 tbl = (cur < U60_NAT_BASE_ENTRIES) ?
						 U60_NAT_TBL_INDX : U60_NAT_TBL_INDX_EXPN;
					u32 slot = (cur < U60_NAT_BASE_ENTRIES) ?
						   cur : (cur - U60_NAT_BASE_ENTRIES);

					(void)u60_nat_table_dma_one_locked(
						ipa, tbl,
						slot * 4U + U60_NAT_INDX_NEXT_OFF, inext);
					break;
				}
				cur = cnxt;
			}
			(void)u60_nat_table_dma_one_locked(
				ipa, U60_NAT_TBL_INDX_EXPN,
				eslot * 4U + U60_NAT_INDX_ENTRY_OFF, 0);
			(void)u60_nat_table_dma_one_locked(
				ipa, U60_NAT_TBL_INDX_EXPN,
				eslot * 4U + U60_NAT_INDX_NEXT_OFF, 0);
			memset(ie, 0, sizeof(*ie));
		}
	}

	/* 2. Unlink from Destination NAT Rule Table */
	ne = u60_nat_entry_ptr(nat_abs_idx);
	if (ne) {
		u16 nnext = le16_to_cpu(ne->next_index);
		u16 nprev = le16_to_cpu(ne->prev_index);

		if (nat_abs_idx < U60_NAT_BASE_ENTRIES) {
			if (nnext == 0) {
				(void)u60_nat_table_dma_one_locked(
					ipa, U60_NAT_TBL_BASE,
					(u32)nat_abs_idx * 32U + U60_NAT_FIELD_FLAGS_OFF, 0);
				memset(ne, 0, sizeof(*ne));
			} else {
				/* Keep chain head enabled with invalid 0xFF protocol tombstone */
				(void)u60_nat_table_dma_one_locked(
					ipa, U60_NAT_TBL_BASE,
					(u32)nat_abs_idx * 32U + U60_NAT_FIELD_PROTO_OFF,
					U60_NAT_PROTO_TOMBSTONE_DMA);
			}
		} else {
			u32 eslot = (u32)(nat_abs_idx - U60_NAT_BASE_ENTRIES);

			if (nprev) {
				u8 ptbl = (nprev < U60_NAT_BASE_ENTRIES) ?
					  U60_NAT_TBL_BASE : U60_NAT_TBL_EXPN;
				u32 pslot = (nprev < U60_NAT_BASE_ENTRIES) ?
					    nprev : (nprev - U60_NAT_BASE_ENTRIES);

				(void)u60_nat_table_dma_one_locked(
					ipa, ptbl,
					pslot * 32U + U60_NAT_FIELD_NEXT_OFF, nnext);
			}
			if (nnext >= U60_NAT_BASE_ENTRIES) {
				struct u60_ipa_nat_v4_entry *nne = u60_nat_entry_ptr(nnext);

				if (nne)
					nne->prev_index = cpu_to_le16(nprev);
			} else if (nnext == 0 && nprev > 0 && nprev < U60_NAT_BASE_ENTRIES) {
				struct u60_ipa_nat_v4_entry *pne = u60_nat_entry_ptr(nprev);

				if (pne && pne->protocol == U60_NAT_PROTO_INVALID) {
					(void)u60_nat_table_dma_one_locked(
						ipa, U60_NAT_TBL_BASE,
						(u32)nprev * 32U + U60_NAT_FIELD_FLAGS_OFF, 0);
					memset(pne, 0, sizeof(*pne));
				}
			}
			(void)u60_nat_table_dma_one_locked(
				ipa, U60_NAT_TBL_EXPN,
				eslot * 32U + U60_NAT_FIELD_FLAGS_OFF, 0);
			(void)u60_nat_table_dma_one_locked(
				ipa, U60_NAT_TBL_EXPN,
				eslot * 32U + U60_NAT_FIELD_NEXT_OFF, 0);
			memset(ne, 0, sizeof(*ne));
		}
		if (g_wdi3.nat_active_entries)
			g_wdi3.nat_active_entries--;
		g_wdi3.nat_deletes++;
	}
}

static int u60_wdi3_nat_insert_locked(struct ipa *ipa,
				      u32 priv_ip_h, u16 priv_port_h,
				      u32 pub_ip_h, u16 pub_port_h,
				      u32 trgt_ip_h, u16 trgt_port_h,
				      u8 proto, u16 *out_nat_idx,
				      u16 *out_indx_idx)
{
	struct u60_ipa_nat_v4_entry *head, *slot_e;
	struct u60_ipa_nat_indx_entry *ihead, *islot_e;
	u16 dh, sh, ip_ck, l4_ck, nat_idx = 0, indx_idx = 0;
	int ret;

	ret = u60_wdi3_ensure_nat_init_locked(ipa, pub_ip_h);
	if (ret)
		return ret;

	ip_ck = u60_nat_calc_ip_cksum(pub_ip_h, priv_ip_h);
	l4_ck = u60_nat_calc_l4_cksum(pub_ip_h, pub_port_h, priv_ip_h, priv_port_h);
	dh = u60_nat_dst_hash(pub_ip_h, trgt_ip_h, trgt_port_h, pub_port_h, proto);
	sh = u60_nat_src_hash(priv_ip_h, priv_port_h, trgt_ip_h, trgt_port_h, proto);

	head = u60_nat_entry_ptr(dh);
	if (!head)
		return -EINVAL;

	if (!(le16_to_cpu(head->flags) & U60_NAT_FLAG_ENABLE)) {
		memset(head, 0, sizeof(*head));
		head->private_ip = cpu_to_le32(priv_ip_h);
		head->target_ip = cpu_to_le32(trgt_ip_h);
		head->public_port = cpu_to_le16(pub_port_h);
		head->private_port = cpu_to_le16(priv_port_h);
		head->target_port = cpu_to_le16(trgt_port_h);
		head->ip_chksum = cpu_to_le16(ip_ck);
		head->protocol = proto;
		head->pdn_info = 0;
		head->tcp_udp_chksum = cpu_to_le16(l4_ck);
		dma_wmb();

		ret = u60_nat_table_dma_one_locked(
			ipa, U60_NAT_TBL_BASE,
			(u32)dh * 32U + U60_NAT_FIELD_FLAGS_OFF,
			U60_NAT_FLAG_ENABLE);
		if (ret)
			return ret;
		nat_idx = dh;
		slot_e = head;
	} else {
		/*
		 * Match Qualcomm ipa_table.c:242 & ipa_nat_drvi.c:126: never
		 * overwrite an ENABLE=1 tombstone head in-place via CPU writes
		 * (which leaves stale cached tuple fields in IPA's on-chip NAT
		 * SRAM cache). Always chain into U60_NAT_TBL_EXPN and enable
		 * the expansion slot via TABLE_DMA before linking prev->next.
		 */
		u16 tail = dh, e_idx = 0, guard = 0;
		u32 e, eslot;

		while (guard++ < U60_NAT_EXPN_ENTRIES + 2U) {
			struct u60_ipa_nat_v4_entry *te = u60_nat_entry_ptr(tail);
			u16 nxt = te ? le16_to_cpu(te->next_index) : 0;

			if (!nxt)
				break;
			tail = nxt;
		}
		for (e = 0; e < U60_NAT_EXPN_ENTRIES; e++) {
			struct u60_ipa_nat_v4_entry *ce =
				u60_nat_entry_ptr((u16)(U60_NAT_BASE_ENTRIES + e));

			if (ce && !(le16_to_cpu(ce->flags) & U60_NAT_FLAG_ENABLE)) {
				e_idx = (u16)(U60_NAT_BASE_ENTRIES + e);
				break;
			}
		}
		if (!e_idx)
			return -ENOSPC;

		eslot = (u32)(e_idx - U60_NAT_BASE_ENTRIES);
		slot_e = u60_nat_entry_ptr(e_idx);
		memset(slot_e, 0, sizeof(*slot_e));
		slot_e->private_ip = cpu_to_le32(priv_ip_h);
		slot_e->target_ip = cpu_to_le32(trgt_ip_h);
		slot_e->public_port = cpu_to_le16(pub_port_h);
		slot_e->private_port = cpu_to_le16(priv_port_h);
		slot_e->target_port = cpu_to_le16(trgt_port_h);
		slot_e->ip_chksum = cpu_to_le16(ip_ck);
		slot_e->protocol = proto;
		slot_e->prev_index = cpu_to_le16(tail);
		slot_e->pdn_info = 0;
		slot_e->tcp_udp_chksum = cpu_to_le16(l4_ck);
		dma_wmb();

		ret = u60_nat_table_dma_one_locked(
			ipa, U60_NAT_TBL_EXPN,
			eslot * 32U + U60_NAT_FIELD_FLAGS_OFF,
			U60_NAT_FLAG_ENABLE);
		if (ret) {
			memset(slot_e, 0, sizeof(*slot_e));
			return ret;
		}

		ret = u60_nat_table_dma_one_locked(
			ipa,
			(tail < U60_NAT_BASE_ENTRIES) ? U60_NAT_TBL_BASE : U60_NAT_TBL_EXPN,
			((tail < U60_NAT_BASE_ENTRIES) ? tail : (tail - U60_NAT_BASE_ENTRIES)) *
				32U + U60_NAT_FIELD_NEXT_OFF,
			e_idx);
		if (ret) {
			(void)u60_nat_table_dma_one_locked(
				ipa, U60_NAT_TBL_EXPN,
				eslot * 32U + U60_NAT_FIELD_FLAGS_OFF, 0);
			memset(slot_e, 0, sizeof(*slot_e));
			return ret;
		}
		nat_idx = e_idx;
	}

	/* Source NAT Index Table insert */
	ihead = u60_nat_indx_ptr(sh);
	if (!ihead) {
		u60_wdi3_nat_delete_locked(ipa, nat_idx, 0, priv_ip_h, priv_port_h,
					   trgt_ip_h, trgt_port_h, proto);
		return -EINVAL;
	}

	if (le16_to_cpu(ihead->tbl_entry) == 0) {
		ihead->next_index = 0;
		dma_wmb();
		ret = u60_nat_table_dma_one_locked(
			ipa, U60_NAT_TBL_INDX,
			(u32)sh * 4U + U60_NAT_INDX_ENTRY_OFF, nat_idx);
		if (ret) {
			u60_wdi3_nat_delete_locked(ipa, nat_idx, 0, priv_ip_h, priv_port_h,
						   trgt_ip_h, trgt_port_h, proto);
			return ret;
		}
		indx_idx = sh;
	} else {
		u16 itail = sh, ie_idx = 0, guard = 0;
		u32 e, islot;

		while (guard++ < U60_NAT_EXPN_ENTRIES + 2U) {
			struct u60_ipa_nat_indx_entry *te = u60_nat_indx_ptr(itail);
			u16 nxt = te ? le16_to_cpu(te->next_index) : 0;

			if (!nxt)
				break;
			itail = nxt;
		}
		for (e = 0; e < U60_NAT_EXPN_ENTRIES; e++) {
			struct u60_ipa_nat_indx_entry *ce =
				u60_nat_indx_ptr((u16)(U60_NAT_BASE_ENTRIES + e));

			if (ce && le16_to_cpu(ce->tbl_entry) == 0) {
				ie_idx = (u16)(U60_NAT_BASE_ENTRIES + e);
				break;
			}
		}
		if (!ie_idx) {
			u60_wdi3_nat_delete_locked(ipa, nat_idx, 0, priv_ip_h, priv_port_h,
						   trgt_ip_h, trgt_port_h, proto);
			return -ENOSPC;
		}
		islot = (u32)(ie_idx - U60_NAT_BASE_ENTRIES);
		islot_e = u60_nat_indx_ptr(ie_idx);
		memset(islot_e, 0, sizeof(*islot_e));
		dma_wmb();

		ret = u60_nat_table_dma_one_locked(
			ipa, U60_NAT_TBL_INDX_EXPN,
			islot * 4U + U60_NAT_INDX_ENTRY_OFF, nat_idx);
		if (ret) {
			u60_wdi3_nat_delete_locked(ipa, nat_idx, 0, priv_ip_h, priv_port_h,
						   trgt_ip_h, trgt_port_h, proto);
			return ret;
		}
		(void)u60_nat_table_dma_one_locked(
			ipa, U60_NAT_TBL_INDX_EXPN,
			islot * 4U + U60_NAT_INDX_NEXT_OFF, 0);

		ret = u60_nat_table_dma_one_locked(
			ipa,
			(itail < U60_NAT_BASE_ENTRIES) ? U60_NAT_TBL_INDX : U60_NAT_TBL_INDX_EXPN,
			((itail < U60_NAT_BASE_ENTRIES) ? itail : (itail - U60_NAT_BASE_ENTRIES)) *
				4U + U60_NAT_INDX_NEXT_OFF,
			ie_idx);
		if (ret) {
			(void)u60_nat_table_dma_one_locked(
				ipa, U60_NAT_TBL_INDX_EXPN,
				islot * 4U + U60_NAT_INDX_ENTRY_OFF, 0);
			memset(islot_e, 0, sizeof(*islot_e));
			u60_wdi3_nat_delete_locked(ipa, nat_idx, 0, priv_ip_h, priv_port_h,
						   trgt_ip_h, trgt_port_h, proto);
			return ret;
		}
		indx_idx = ie_idx;
	}

	slot_e->indx_tbl_entry = cpu_to_le16(indx_idx);
	g_wdi3.nat_active_entries++;
	g_wdi3.nat_inserts++;
	if (out_nat_idx)
		*out_nat_idx = nat_idx;
	if (out_indx_idx)
		*out_indx_idx = indx_idx;
	return 0;
}

static u64 u60_ipa55_rt_hdr_pack(u16 en_rule, u8 pipe_dest_idx,
				 u8 stats_cnt_idx, u8 priority,
				 u16 rule_id, u16 hdr_offset_words,
				 bool proc_ctx, bool retain_hdr, bool system)
{
	u64 w = 0;

	w |= ((u64)en_rule & 0xffffULL);
	w |= ((u64)pipe_dest_idx & 0xffULL) << 16;
	w |= ((u64)stats_cnt_idx & 0xffULL) << 24;
	w |= ((u64)priority & 0xffULL) << 32;
	w |= ((u64)rule_id & 0x3ffULL) << 42;
	w |= ((u64)hdr_offset_words & 0x1ffULL) << 52;
	if (proc_ctx)
		w |= BIT_ULL(61);
	if (retain_hdr)
		w |= BIT_ULL(62);
	if (system)
		w |= BIT_ULL(63);
	return w;
}

/*
 * Ensure a per-STA 14-byte 802.3 Ethernet II header pair (IPv4 0x0800 & IPv6 0x86dd)
 * is installed in IPA_MEM_AP_HEADER and mapped to an AP routing table slot (17..30)
 * directing DL traffic straight to EP 34 (WLAN2_CONS -> GSI ch 3 -> WCN7850 TCL5).
 */
static int u60_wdi3_ensure_peer_dl_route_locked(struct ipa *ipa,
						const u8 sta_mac[ETH_ALEN],
						const u8 ap_mac[ETH_ALEN],
						u8 *out_rt_idx)
{
	const struct ipa_mem *mdm_hdr = ipa_mem_find(ipa, IPA_MEM_MODEM_HEADER);
	const struct ipa_mem *ap_hdr = ipa_mem_find(ipa, IPA_MEM_AP_HEADER);
	const struct ipa_mem *v4_rt = ipa_mem_find(ipa, IPA_MEM_V4_ROUTE);
	const struct ipa_mem *v6_rt = ipa_mem_find(ipa, IPA_MEM_V6_ROUTE);
	struct gsi_trans *trans;
	int slot = -1, free_slot = -1, i, ret;
	u8 eff_ap_mac[ETH_ALEN];
	u32 hdr_ap_off, v4_hdr_words, v6_hdr_words, rt_idx;
	u8 *hdr_stage;
	dma_addr_t hdr_stage_dma, v4_rule_dma, v6_rule_dma, ptr_dma;
	__le64 *v4_rule, *v6_rule, *ptrs;

	if (!ipa || !mdm_hdr || !ap_hdr || !v4_rt || !v6_rt ||
	    !is_valid_ether_addr(sta_mac))
		return -EINVAL;

	if (ap_mac && is_valid_ether_addr(ap_mac)) {
		ether_addr_copy(eff_ap_mac, ap_mac);
	} else {
		memset(eff_ap_mac, 0, ETH_ALEN);
		rcu_read_lock();
		for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
			if (READ_ONCE(g_wdi3.peers[i].valid) &&
			    ether_addr_equal(g_wdi3.peers[i].mac, sta_mac)) {
				u8 vid = g_wdi3.peers[i].vdev_id;
				int j;

				for (j = 0; j < U60_WDI3_MAX_VDEVS; j++) {
					if (READ_ONCE(g_wdi3.vdevs[j].valid) &&
					    g_wdi3.vdevs[j].vdev_id == vid) {
						ether_addr_copy(eff_ap_mac,
								g_wdi3.vdevs[j].mac);
						break;
					}
				}
				break;
			}
		}
		if (!is_valid_ether_addr(eff_ap_mac)) {
			for (i = 0; i < U60_WDI3_MAX_VDEVS; i++) {
				if (READ_ONCE(g_wdi3.vdevs[i].valid) &&
				    is_valid_ether_addr(g_wdi3.vdevs[i].mac)) {
					ether_addr_copy(eff_ap_mac, g_wdi3.vdevs[i].mac);
					break;
				}
			}
		}
		rcu_read_unlock();
	}
	if (!is_valid_ether_addr(eff_ap_mac))
		return -ENOENT;

	for (i = 0; i < (int)U60_AP_DL_RT_MAX_SLOTS; i++) {
		if (g_wdi3.dl_rt_slots[i].valid &&
		    ether_addr_equal(g_wdi3.dl_rt_slots[i].sta_mac, sta_mac)) {
			if (ether_addr_equal(g_wdi3.dl_rt_slots[i].ap_mac, eff_ap_mac)) {
				if (out_rt_idx)
					*out_rt_idx = g_wdi3.dl_rt_slots[i].rt_tbl_idx;
				return 0;
			}
			slot = i;
			break;
		}
		if (!g_wdi3.dl_rt_slots[i].valid && free_slot < 0)
			free_slot = i;
	}

	if (slot < 0)
		slot = free_slot;
	if (slot < 0)
		return -ENOSPC;

	rt_idx = U60_AP_DL_RT_BASE + (u32)slot;
	if (rt_idx >= ipa->route_count)
		return -ENOSPC;

	ret = u60_wdi3_ensure_rule_workspace_locked(ipa);
	if (ret)
		return ret;
	(void)u60_wdi3_ensure_fnr_base_regs_locked(ipa);

	hdr_ap_off = (u32)slot * 32U;
	if (hdr_ap_off + 32U > ap_hdr->size)
		return -ENOSPC;

	hdr_stage = g_wdi3.rule_virt + U60_WDI3_DL_HDR_OFF + hdr_ap_off;
	hdr_stage_dma = g_wdi3.rule_dma + U60_WDI3_DL_HDR_OFF + hdr_ap_off;
	memset(hdr_stage, 0, 32);

	/* 14-byte IPv4 Ethernet II header @ +0 */
	ether_addr_copy(hdr_stage + 0, sta_mac);
	ether_addr_copy(hdr_stage + 6, eff_ap_mac);
	hdr_stage[12] = 0x08;
	hdr_stage[13] = 0x00;

	/* 14-byte IPv6 Ethernet II header @ +16 */
	ether_addr_copy(hdr_stage + 16, sta_mac);
	ether_addr_copy(hdr_stage + 22, eff_ap_mac);
	hdr_stage[28] = 0x86;
	hdr_stage[29] = 0xdd;

	v4_hdr_words = (mdm_hdr->size + hdr_ap_off) >> 2;
	v6_hdr_words = (mdm_hdr->size + hdr_ap_off + 16U) >> 2;

	v4_rule = g_wdi3.rule_virt + U60_WDI3_DL_RT_RULES_OFF + ((u32)slot * 256U);
	v4_rule_dma = g_wdi3.rule_dma + U60_WDI3_DL_RT_RULES_OFF + ((u32)slot * 256U);
	v6_rule = g_wdi3.rule_virt + U60_WDI3_DL_RT_RULES_OFF + ((u32)slot * 256U) + 128U;
	v6_rule_dma = g_wdi3.rule_dma + U60_WDI3_DL_RT_RULES_OFF + ((u32)slot * 256U) + 128U;

	memset(v4_rule, 0, 64);
	memset(v6_rule, 0, 64);

	v4_rule[0] = cpu_to_le64(u60_ipa55_rt_hdr_pack(
		U60_FLT_EQ_OFFSET_MEQ32_0, U60_WDI3_EP_TX,
		g_wdi3.fnr_stats_ready ? U60_CNT_DL_V4_OFFLOAD : 0,
		10, U60_RULE_ID_DL_RT_BASE + (u16)(slot * 2),
		(u16)v4_hdr_words, false, false, false));
	v4_rule[1] = 0;
	v4_rule[2] = 0;
	v4_rule[3] = 0; /* terminator */

	v6_rule[0] = cpu_to_le64(u60_ipa55_rt_hdr_pack(
		U60_FLT_EQ_OFFSET_MEQ32_0, U60_WDI3_EP_TX,
		g_wdi3.fnr_stats_ready ? U60_CNT_DL_V6_OFFLOAD : 0,
		10, U60_RULE_ID_DL_RT_BASE + (u16)(slot * 2 + 1),
		(u16)v6_hdr_words, false, false, false));
	v6_rule[1] = 0;
	v6_rule[2] = 0;
	v6_rule[3] = 0; /* terminator */

	ptrs = g_wdi3.rule_virt + U60_WDI3_DL_RT_PTRS_OFF + ((u32)slot * 16U);
	ptr_dma = g_wdi3.rule_dma + U60_WDI3_DL_RT_PTRS_OFF + ((u32)slot * 16U);
	ptrs[0] = cpu_to_le64(v4_rule_dma);
	ptrs[1] = cpu_to_le64(v6_rule_dma);
	dma_wmb();

	trans = ipa_cmd_trans_alloc(ipa, 3);
	if (!trans)
		return -EBUSY;

	ipa_cmd_dma_shared_mem_add(trans, ap_hdr->offset + hdr_ap_off,
				   32U, hdr_stage_dma, true);
	ipa_cmd_dma_shared_mem_add(trans, v4_rt->offset + rt_idx * sizeof(__le64),
				   sizeof(__le64), ptr_dma, true);
	ipa_cmd_dma_shared_mem_add(trans, v6_rt->offset + rt_idx * sizeof(__le64),
				   sizeof(__le64), ptr_dma + sizeof(__le64), true);
	gsi_trans_commit_wait(trans);

	ret = ipa_table_hash_flush(ipa);
	if (ret)
		return ret;

	ether_addr_copy(g_wdi3.dl_rt_slots[slot].sta_mac, sta_mac);
	ether_addr_copy(g_wdi3.dl_rt_slots[slot].ap_mac, eff_ap_mac);
	g_wdi3.dl_rt_slots[slot].rt_tbl_idx = (u8)rt_idx;
	g_wdi3.dl_rt_slots[slot].valid = true;

	dev_info(ipa->dev,
		 "u60_wdi3: programmed AP DL 802.3 route rt_idx=%u sta=%pM bssid=%pM -> ep%u\n",
		 rt_idx, sta_mac, eff_ap_mac, U60_WDI3_EP_TX);
	if (out_rt_idx)
		*out_rt_idx = (u8)rt_idx;
	return 0;
}

static u32 u60_wdi3_get_wan_ipv4_host(void)
{
	struct net_device *ndev;
	struct in_device *in_dev;
	const struct in_ifaddr *ifa;
	u32 ip_h = 0;

	rcu_read_lock();
	for_each_netdev_rcu(&init_net, ndev) {
		if (strcmp(ndev->name, "rmnet_data0") != 0 ||
		    !(ndev->flags & IFF_UP))
			continue;
		in_dev = __in_dev_get_rcu(ndev);
		if (!in_dev)
			break;
		in_dev_for_each_ifa_rcu(ifa, in_dev) {
			if (ifa->ifa_local) {
				ip_h = ntohl(ifa->ifa_local);
				break;
			}
		}
		break;
	}
	rcu_read_unlock();
	return ip_h;
}

static void u60_wdi3_qmi_ul_retry_work_fn(struct work_struct *work)
{
	int rc = u60_wdi3_sync_wan_ul_qmi_notif();

	if (rc == 0)
		return;

	mutex_lock(&g_wdi3.lock);
	if (g_wdi3.ipa && g_wdi3.pipes_active && !g_wdi3.pm_suspending &&
	    !g_wdi3.qmi_ul_0x24_notified && g_wdi3.qmi_ul_retry_left > 0) {
		g_wdi3.qmi_ul_retry_left--;
		schedule_delayed_work(&g_wdi3.qmi_ul_retry_work, 2 * HZ);
	}
	mutex_unlock(&g_wdi3.lock);
}

static void u60_wdi3_qmi_dl_work_fn(struct work_struct *work)
{
	struct ipa_u60_dl_qmi_rule *rules;
	struct ipa *ipa;
	u32 i, n = 0;
	int rc, ul_rc;

	ul_rc = u60_wdi3_sync_wan_ul_qmi_notif();
	if (ul_rc != 0) {
		mutex_lock(&g_wdi3.lock);
		if (g_wdi3.ipa && g_wdi3.pipes_active && !g_wdi3.pm_suspending &&
		    !g_wdi3.qmi_ul_0x24_notified && g_wdi3.qmi_ul_retry_left > 0) {
			g_wdi3.qmi_ul_retry_left--;
			schedule_delayed_work(&g_wdi3.qmi_ul_retry_work, 2 * HZ);
		}
		mutex_unlock(&g_wdi3.lock);
	}

	rules = kcalloc(U60_WDI3_MAX_BI_CONNS, sizeof(*rules), GFP_KERNEL);
	if (!rules)
		return;

	mutex_lock(&g_wdi3.lock);
	ipa = g_wdi3.ipa;
	if (!ipa || !g_wdi3.pipes_active) {
		mutex_unlock(&g_wdi3.lock);
		kfree(rules);
		return;
	}

	for (i = 0; i < U60_WDI3_MAX_BI_CONNS && n < U60_WDI3_MAX_HW_BI_CONNS; i++) {
		const struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[i];
		struct ipa_u60_dl_qmi_rule *r;

		if (!c->slot_used || !c->hw_installed)
			continue;
		r = &rules[n++];
		r->is_ipv6 = c->is_ipv6;
		r->ip_proto = c->ip_proto;
		r->mux_id = g_wdi3.wan_mux_id;
		r->rt_tbl_idx = c->ap_rt_idx;
		r->dst_nat = !c->is_ipv6;
		r->rule_id = c->dl_rule_id;
		r->sport = c->target_port;
		r->dport = c->is_ipv6 ? c->priv_port : c->pub_port;
		if (!c->is_ipv6) {
			r->v4.saddr = c->v4.target_ip;
			r->v4.daddr = c->v4.pub_ip;
		} else {
			r->v6.saddr = c->v6.target_ip;
			r->v6.daddr = c->v6.sta_ip;
		}
	}
	mutex_unlock(&g_wdi3.lock);

	rc = ipa_u60_qmi_install_wan_dl_rules(ipa, rules, n);

	mutex_lock(&g_wdi3.lock);
	g_wdi3.qmi_dl_last_cnt = n;
	g_wdi3.qmi_dl_last_rc = rc;
	g_wdi3.qmi_dl_syncs++;
	mutex_unlock(&g_wdi3.lock);

	kfree(rules);
}

static void u60_wdi3_teardown_bi_conn_hw_locked(struct u60_bi_conn_entry *c,
						bool *out_need_commit)
{
	if (!c || !c->hw_installed)
		return;

	if (!c->is_ipv6 && c->nat_abs_idx && g_wdi3.ipa) {
		u60_wdi3_nat_delete_locked(g_wdi3.ipa, c->nat_abs_idx,
					   c->indx_abs_idx,
					   ntohl(c->v4.priv_ip),
					   ntohs(c->priv_port),
					   ntohl(c->v4.target_ip),
					   ntohs(c->target_port),
					   c->ip_proto);
	}
	c->nat_abs_idx = 0;
	c->indx_abs_idx = 0;
	u60_accum_and_free_flow_cnt_locked(g_wdi3.ipa, c->ul_cnt_id, c->is_ipv6);
	c->ul_cnt_id = 0;
	c->hw_installed = false;

	if (c->is_ipv6) {
		if (g_wdi3.active_bi_v6_cnt)
			g_wdi3.active_bi_v6_cnt--;
	} else {
		if (g_wdi3.active_bi_v4_cnt)
			g_wdi3.active_bi_v4_cnt--;
	}
	if (out_need_commit)
		*out_need_commit = true;
}

static int u60_wdi3_find_evictable_hw_bi_victim_locked(int skip_idx, u8 new_proto)
{
	struct ipa *ipa = g_wdi3.ipa;
	u64 now = get_jiffies_64();
	int victim = -1;
	u64 victim_age = 0;
	u32 k;

	for (k = 0; k < U60_WDI3_MAX_BI_CONNS; k++) {
		struct u60_bi_conn_entry *cand = &g_wdi3.bi_conns[k];
		u64 cur_p = 0, cur_b = 0, age;
		bool evictable = false;

		if ((int)k == skip_idx || !cand->slot_used || !cand->hw_installed)
			continue;

		if (ipa && cand->ul_cnt_id >= U60_CNT_FLOW_BASE &&
		    u60_wdi3_read_fnr_counter(ipa, cand->ul_cnt_id, &cur_p, &cur_b) &&
		    cur_p > cand->last_ul_pkts) {
			cand->last_ul_pkts = cur_p;
			cand->last_ul_bytes = cur_b;
			cand->last_used_jiffies = now;
			continue;
		}

		age = (now > cand->last_used_jiffies) ?
		      (now - cand->last_used_jiffies) : 0;
		if (cand->ip_proto == IPPROTO_UDP) {
			if (age >= 3 * HZ ||
			    (new_proto == IPPROTO_TCP && cand->last_ul_pkts == 0 && cur_p == 0))
				evictable = true;
		} else if (age >= 5 * HZ) {
			evictable = true;
		}

		if (evictable && (victim < 0 || age >= victim_age)) {
			victim = (int)k;
			victim_age = age;
		}
	}

	return victim;
}

static bool u60_wdi3_can_accommodate_hw_bi_locked(int skip_idx, u8 new_proto)
{
	if ((g_wdi3.active_bi_v4_cnt + g_wdi3.active_bi_v6_cnt) <
	    U60_WDI3_MAX_HW_BI_CONNS)
		return true;
	return u60_wdi3_find_evictable_hw_bi_victim_locked(skip_idx, new_proto) >= 0;
}

static bool u60_wdi3_ensure_hw_bi_capacity_locked(int skip_idx, u8 new_proto,
						  bool *out_evicted)
{
	int victim;

	if ((g_wdi3.active_bi_v4_cnt + g_wdi3.active_bi_v6_cnt) <
	    U60_WDI3_MAX_HW_BI_CONNS)
		return true;

	victim = u60_wdi3_find_evictable_hw_bi_victim_locked(skip_idx, new_proto);
	if (victim < 0)
		return false;

	u60_wdi3_teardown_bi_conn_hw_locked(&g_wdi3.bi_conns[victim], out_evicted);
	memset(&g_wdi3.bi_conns[victim], 0, sizeof(g_wdi3.bi_conns[victim]));
	return (g_wdi3.active_bi_v4_cnt + g_wdi3.active_bi_v6_cnt) <
	       U60_WDI3_MAX_HW_BI_CONNS;
}

static int u60_wdi3_install_bi_conn_hw_locked(struct u60_bi_conn_entry *c,
					      u32 slot_idx)
{
	struct ipa *ipa = g_wdi3.ipa;
	bool evicted = false;
	u8 rt_idx = 0;
	u16 nat_idx = 0, indx_idx = 0;
	u64 dl_rt_p = 0, dl_rt_b = 0;
	int ret;

	if (!ipa || !g_wdi3.pipes_active)
		return -ENODEV;

	u60_wdi3_refresh_modem_ul_routes_locked();
	if (!g_wdi3.qmi_ul_0x24_notified)
		return -EAGAIN;
	if (!c->is_ipv6 && !g_wdi3.modem_v4_ul_valid)
		return -EAGAIN;
	if (c->is_ipv6 && !g_wdi3.modem_v6_ul_valid)
		return -EAGAIN;

	if (!u60_wdi3_ensure_hw_bi_capacity_locked((int)slot_idx, c->ip_proto,
						   &evicted))
		return -ENOSPC;

	ret = u60_wdi3_ensure_peer_dl_route_locked(ipa, c->sta_mac, c->ap_mac,
						   &rt_idx);
	if (ret)
		goto err_sync_evicted;

	if (!c->is_ipv6) {
		/* If WAN IP changed across redial, flush stale IPv4 bi_conns first */
		if (g_wdi3.nat_hw_ready &&
		    g_wdi3.nat_pub_ip_h != ntohl(c->v4.pub_ip)) {
			u32 k;

			for (k = 0; k < U60_WDI3_MAX_BI_CONNS; k++) {
				if (k != slot_idx &&
				    g_wdi3.bi_conns[k].slot_used &&
				    !g_wdi3.bi_conns[k].is_ipv6) {
					if (g_wdi3.bi_conns[k].hw_installed) {
						g_wdi3.bi_conns[k].nat_abs_idx = 0;
						g_wdi3.bi_conns[k].indx_abs_idx = 0;
						u60_wdi3_teardown_bi_conn_hw_locked(
							&g_wdi3.bi_conns[k], &evicted);
					}
					memset(&g_wdi3.bi_conns[k], 0,
					       sizeof(g_wdi3.bi_conns[k]));
				}
			}
		}

		ret = u60_wdi3_nat_insert_locked(ipa,
						 ntohl(c->v4.priv_ip),
						 ntohs(c->priv_port),
						 ntohl(c->v4.pub_ip),
						 ntohs(c->pub_port),
						 ntohl(c->v4.target_ip),
						 ntohs(c->target_port),
						 c->ip_proto,
						 &nat_idx, &indx_idx);
		if (ret)
			goto err_sync_evicted;
	}

	c->ap_rt_idx = rt_idx;
	c->nat_abs_idx = nat_idx;
	c->indx_abs_idx = indx_idx;
	c->ul_rule_id = U60_RULE_ID_BI_UL_BASE + (u16)slot_idx;
	c->dl_rule_id = U60_RULE_ID_BI_DL_BASE + (u16)slot_idx;
	c->ul_cnt_id = u60_alloc_flow_cnt_id_locked(c->is_ipv6);
	u60_reset_fnr_single_counter_locked(ipa, c->ul_cnt_id);
	c->last_ul_pkts = 0;
	c->last_ul_bytes = 0;
	(void)u60_wdi3_read_fnr_counter(
		ipa, c->is_ipv6 ? U60_CNT_DL_V6_OFFLOAD : U60_CNT_DL_V4_OFFLOAD,
		&dl_rt_p, &dl_rt_b);
	c->last_dl_rt_pkts = dl_rt_p;
	c->last_used_jiffies = get_jiffies_64();
	c->hw_installed = true;

	if (c->is_ipv6)
		g_wdi3.active_bi_v6_cnt++;
	else
		g_wdi3.active_bi_v4_cnt++;

	ret = u60_wdi3_commit_ep1_filters_locked(ipa);
	if (ret) {
		u60_wdi3_teardown_bi_conn_hw_locked(c, NULL);
		if (evicted)
			schedule_work(&g_wdi3.qmi_dl_work);
		return ret;
	}

	schedule_work(&g_wdi3.qmi_dl_work);
	return 0;

err_sync_evicted:
	if (evicted) {
		(void)u60_wdi3_commit_ep1_filters_locked(ipa);
		schedule_work(&g_wdi3.qmi_dl_work);
	}
	return ret;
}

static bool u60_wdi3_is_wlan_ap_ndev(const struct net_device *ndev,
				     u8 out_bssid[ETH_ALEN])
{
	int i;

	if (!ndev)
		return false;

	rcu_read_lock();
	for (i = 0; i < U60_WDI3_MAX_VDEVS; i++) {
		if (!READ_ONCE(g_wdi3.vdevs[i].valid) ||
		    g_wdi3.vdevs[i].is_sta)
			continue;
		if (READ_ONCE(g_wdi3.vdevs[i].ndev) == ndev) {
			if (out_bssid)
				ether_addr_copy(out_bssid, g_wdi3.vdevs[i].mac);
			rcu_read_unlock();
			return true;
		}
	}
	rcu_read_unlock();
	return false;
}

static bool u60_wdi3_is_wan_ndev(const struct net_device *ndev)
{
	if (!ndev)
		return false;
	return strcmp(ndev->name, "rmnet_data0") == 0;
}

static void u60_apply_mangle32(u8 *buf, size_t buf_len, u32 offset,
			       u32 val, u32 mask)
{
	u32 cur;

	if (offset + 4U > buf_len)
		return;
	memcpy(&cur, buf + offset, 4);
	cur = (cur & mask) | (val & ~mask);
	memcpy(buf + offset, &cur, 4);
}

static bool u60_wdi3_is_valid_lan_ipv6(const struct in6_addr *sta_ip6)
{
	struct net_device *ndev;
	struct inet6_dev *idev;
	struct inet6_ifaddr *ifp;
	int atype;
	bool ok = false;

	if (!sta_ip6)
		return false;

	atype = ipv6_addr_type(sta_ip6);
	if (!(atype & IPV6_ADDR_UNICAST) || (atype & IPV6_ADDR_LINKLOCAL) ||
	    (sta_ip6->s6_addr[0] & 0xfe) == 0xfc)
		return false;

	rcu_read_lock();
	for_each_netdev_rcu(&init_net, ndev) {
		if (strcmp(ndev->name, "br-lan") != 0 ||
		    !(ndev->flags & IFF_UP))
			continue;
		idev = __in6_dev_get(ndev);
		if (!idev)
			break;
		list_for_each_entry_rcu(ifp, &idev->addr_list, if_list) {
			int ptype = ipv6_addr_type(&ifp->addr);

			if (!(ptype & IPV6_ADDR_UNICAST) ||
			    (ptype & IPV6_ADDR_LINKLOCAL) ||
			    (ifp->addr.s6_addr[0] & 0xfe) == 0xfc)
				continue;
			if (ifp->flags & (IFA_F_DEPRECATED | IFA_F_TENTATIVE))
				continue;
			if (ifp->prefix_len > 0 && ifp->prefix_len <= 64 &&
			    ipv6_prefix_equal(&ifp->addr, sta_ip6,
					      ifp->prefix_len)) {
				ok = true;
				break;
			}
		}
		break;
	}
	rcu_read_unlock();
	return ok;
}

static int u60_wdi3_tc_ft_replace(struct net_device *dev,
				  struct flow_cls_offload *cls)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	struct flow_match_meta meta;
	struct flow_match_basic basic;
	struct flow_match_ports ports;
	struct flow_match_ipv4_addrs v4_m;
	struct flow_match_ipv6_addrs v6_m;
	const struct flow_action_entry *act;
	struct net_device *out_dev = NULL;
	u8 eth_buf[12] = {};
	u8 wlan_bssid[ETH_ALEN] = {};
	bool has_eth_mangle = false;
	bool is_ipv6 = false, is_ul = false;
	struct iphdr ip4_post = {};
	__be16 ports_post[2] = {};
	__be32 priv_ip = 0, target_ip = 0, pub_ip = 0;
	struct in6_addr sta_ip6 = {}, target_ip6 = {};
	__be16 priv_port = 0, target_port = 0, pub_port = 0;
	struct u60_bi_conn_entry *slot = NULL;
	int i, slot_idx = -1, free_idx = -1, ret = 0;

	if (!rule || !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
		return -EOPNOTSUPP;

	flow_rule_match_meta(rule, &meta);
	if (meta.key->ingress_ifindex != dev->ifindex)
		return -EOPNOTSUPP;

	flow_rule_match_basic(rule, &basic);
	if (basic.key->ip_proto != IPPROTO_TCP &&
	    basic.key->ip_proto != IPPROTO_UDP)
		return -EOPNOTSUPP;

	if (basic.key->n_proto == htons(ETH_P_IP)) {
		if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS))
			return -EOPNOTSUPP;
		flow_rule_match_ipv4_addrs(rule, &v4_m);
		ip4_post.saddr = v4_m.key->src;
		ip4_post.daddr = v4_m.key->dst;
		is_ipv6 = false;
	} else if (basic.key->n_proto == htons(ETH_P_IPV6)) {
		if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV6_ADDRS))
			return -EOPNOTSUPP;
		flow_rule_match_ipv6_addrs(rule, &v6_m);
		is_ipv6 = true;
	} else {
		return -EOPNOTSUPP;
	}

	flow_rule_match_ports(rule, &ports);
	if (!ports.key->src || !ports.key->dst ||
	    ports.key->src == htons(53) || ports.key->dst == htons(53))
		return -EOPNOTSUPP;

	ports_post[0] = ports.key->src;
	ports_post[1] = ports.key->dst;

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_MANGLE:
			switch (act->mangle.htype) {
			case FLOW_ACT_MANGLE_HDR_TYPE_ETH:
				u60_apply_mangle32(eth_buf, sizeof(eth_buf),
						   act->mangle.offset,
						   act->mangle.val,
						   act->mangle.mask);
				has_eth_mangle = true;
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
				if (is_ipv6)
					return -EOPNOTSUPP;
				u60_apply_mangle32((u8 *)&ip4_post,
						   sizeof(ip4_post),
						   act->mangle.offset,
						   act->mangle.val,
						   act->mangle.mask);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
			case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
				if (is_ipv6)
					return -EOPNOTSUPP;
				u60_apply_mangle32((u8 *)ports_post,
						   sizeof(ports_post),
						   act->mangle.offset,
						   act->mangle.val,
						   act->mangle.mask);
				break;
			default:
				return -EOPNOTSUPP;
			}
			break;
		case FLOW_ACTION_CSUM:
			break;
		case FLOW_ACTION_REDIRECT:
			out_dev = act->dev;
			break;
		default:
			return -EOPNOTSUPP;
		}
	}

	if (!out_dev)
		return -EOPNOTSUPP;

	if (u60_wdi3_is_wlan_ap_ndev(dev, wlan_bssid) &&
	    u60_wdi3_is_wan_ndev(out_dev)) {
		is_ul = true;
		if (!is_ipv6) {
			priv_ip = v4_m.key->src;
			target_ip = v4_m.key->dst;
			priv_port = ports.key->src;
			target_port = ports.key->dst;
			pub_ip = ip4_post.saddr;
			pub_port = ports_post[0];
			if (!pub_ip || !pub_port ||
			    (pub_ip == priv_ip && pub_port == priv_port))
				return -EOPNOTSUPP;
		} else {
			sta_ip6 = v6_m.key->src;
			target_ip6 = v6_m.key->dst;
			priv_port = ports.key->src;
			target_port = ports.key->dst;
			if (!u60_wdi3_is_valid_lan_ipv6(&sta_ip6))
				return -EOPNOTSUPP;
		}
	} else if (u60_wdi3_is_wan_ndev(dev) &&
		   u60_wdi3_is_wlan_ap_ndev(out_dev, wlan_bssid)) {
		is_ul = false;
		if (!has_eth_mangle || !is_valid_ether_addr(eth_buf) ||
		    !u60_wdi3_has_authorized_peer_mac(eth_buf))
			return -EOPNOTSUPP;
		if (!is_ipv6) {
			target_ip = v4_m.key->src;
			pub_ip = v4_m.key->dst;
			target_port = ports.key->src;
			pub_port = ports.key->dst;
			priv_ip = ip4_post.daddr;
			priv_port = ports_post[1];
			if (!pub_ip || !pub_port || !priv_ip || !priv_port ||
			    (pub_ip == priv_ip && pub_port == priv_port))
				return -EOPNOTSUPP;
		} else {
			target_ip6 = v6_m.key->src;
			sta_ip6 = v6_m.key->dst;
			target_port = ports.key->src;
			priv_port = ports.key->dst;
			if (!u60_wdi3_is_valid_lan_ipv6(&sta_ip6))
				return -EOPNOTSUPP;
		}
	} else {
		return -EOPNOTSUPP;
	}

	(void)u60_wdi3_sync_wan_ul_qmi_notif();

	mutex_lock(&g_wdi3.lock);
	g_wdi3.tc_ft_replace_calls++;
	if (!g_wdi3.ipa || !g_wdi3.pipes_active) {
		mutex_unlock(&g_wdi3.lock);
		return -ENODEV;
	}

	for (i = 0; i < (int)U60_WDI3_MAX_BI_CONNS; i++) {
		struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[i];

		if (c->slot_used && !c->hw_installed) {
			u64 now_j = get_jiffies_64();

			if (now_j > c->last_used_jiffies &&
			    (now_j - c->last_used_jiffies) >= 5 * HZ)
				memset(c, 0, sizeof(*c));
		}
		if (!c->slot_used) {
			if (free_idx < 0)
				free_idx = i;
			continue;
		}
		if ((c->ul_seen && c->ul_cookie == cls->cookie) ||
		    (c->dl_seen && c->dl_cookie == cls->cookie)) {
			slot = c;
			slot_idx = i;
			break;
		}
		if (c->is_ipv6 != is_ipv6 || c->ip_proto != basic.key->ip_proto ||
		    c->priv_port != priv_port || c->target_port != target_port)
			continue;
		if (!is_ipv6) {
			if (c->v4.priv_ip == priv_ip &&
			    c->v4.target_ip == target_ip) {
				slot = c;
				slot_idx = i;
				break;
			}
		} else {
			if (ipv6_addr_equal(&c->v6.sta_ip, &sta_ip6) &&
			    ipv6_addr_equal(&c->v6.target_ip, &target_ip6)) {
				slot = c;
				slot_idx = i;
				break;
			}
		}
	}

	if (!slot) {
		if (free_idx < 0 ||
		    !u60_wdi3_can_accommodate_hw_bi_locked(-1, basic.key->ip_proto)) {
			mutex_unlock(&g_wdi3.lock);
			return -ENOSPC;
		}
		slot = &g_wdi3.bi_conns[free_idx];
		slot_idx = free_idx;
		memset(slot, 0, sizeof(*slot));
		slot->slot_used = true;
		slot->is_ipv6 = is_ipv6;
		slot->ip_proto = basic.key->ip_proto;
		slot->priv_port = priv_port;
		slot->target_port = target_port;
		if (!is_ipv6) {
			slot->v4.priv_ip = priv_ip;
			slot->v4.target_ip = target_ip;
		} else {
			slot->v6.sta_ip = sta_ip6;
			slot->v6.target_ip = target_ip6;
		}
	}

	if (is_ul) {
		slot->ul_cookie = cls->cookie;
		slot->ul_ifindex = dev->ifindex;
		slot->ul_seen = true;
		if (!is_ipv6) {
			slot->v4.pub_ip = pub_ip;
			slot->pub_port = pub_port;
		}
		if (!is_valid_ether_addr(slot->ap_mac) &&
		    is_valid_ether_addr(wlan_bssid))
			ether_addr_copy(slot->ap_mac, wlan_bssid);
	} else {
		slot->dl_cookie = cls->cookie;
		slot->dl_ifindex = dev->ifindex;
		slot->dl_seen = true;
		ether_addr_copy(slot->sta_mac, eth_buf);
		if (is_valid_ether_addr(wlan_bssid))
			ether_addr_copy(slot->ap_mac, wlan_bssid);
		else if (is_valid_ether_addr(eth_buf + 6))
			ether_addr_copy(slot->ap_mac, eth_buf + 6);
		if (!is_ipv6) {
			slot->v4.pub_ip = pub_ip;
			slot->pub_port = pub_port;
		}
	}

	slot->last_used_jiffies = get_jiffies_64();

	if (slot->ul_seen && slot->dl_seen && !slot->hw_installed) {
		ret = u60_wdi3_install_bi_conn_hw_locked(slot, (u32)slot_idx);
		if (ret)
			memset(slot, 0, sizeof(*slot));
	}

	mutex_unlock(&g_wdi3.lock);
	return ret;
}

static int u60_wdi3_tc_ft_destroy(struct net_device *dev,
				  struct flow_cls_offload *cls)
{
	bool need_commit = false;
	u32 i;

	mutex_lock(&g_wdi3.lock);
	for (i = 0; i < U60_WDI3_MAX_BI_CONNS; i++) {
		struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[i];
		bool matched = false;

		if (!c->slot_used)
			continue;
		if (c->ul_seen && c->ul_cookie == cls->cookie &&
		    c->ul_ifindex == dev->ifindex) {
			c->ul_seen = false;
			matched = true;
		} else if (c->dl_seen && c->dl_cookie == cls->cookie &&
			   c->dl_ifindex == dev->ifindex) {
			c->dl_seen = false;
			matched = true;
		}
		if (!matched)
			continue;

		g_wdi3.tc_ft_destroy_calls++;
		if (c->hw_installed)
			u60_wdi3_teardown_bi_conn_hw_locked(c, &need_commit);
		if (!c->ul_seen && !c->dl_seen)
			c->slot_used = false;
		break;
	}

	if (need_commit && g_wdi3.ipa && g_wdi3.pipes_active) {
		(void)u60_wdi3_commit_ep1_filters_locked(g_wdi3.ipa);
		schedule_work(&g_wdi3.qmi_dl_work);
	}
	mutex_unlock(&g_wdi3.lock);
	return 0;
}

static int u60_wdi3_tc_ft_stats(struct net_device *dev,
				struct flow_cls_offload *cls)
{
	u64 dp = 0, db = 0, last_used = 0;
	bool found = false;
	u32 i;

	mutex_lock(&g_wdi3.lock);
	for (i = 0; i < U60_WDI3_MAX_BI_CONNS; i++) {
		struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[i];
		bool is_ul_side = false;

		if (!c->slot_used || !c->hw_installed)
			continue;
		if (c->ul_seen && c->ul_cookie == cls->cookie &&
		    c->ul_ifindex == dev->ifindex) {
			is_ul_side = true;
		} else if (c->dl_seen && c->dl_cookie == cls->cookie &&
			   c->dl_ifindex == dev->ifindex) {
			is_ul_side = false;
		} else {
			continue;
		}

		found = true;
		g_wdi3.tc_ft_stats_calls++;
		if (is_ul_side) {
			u64 cur_p = 0, cur_b = 0;

			if (c->ul_cnt_id >= U60_CNT_FLOW_BASE &&
			    u60_wdi3_read_fnr_counter(g_wdi3.ipa, c->ul_cnt_id,
						      &cur_p, &cur_b)) {
				if (cur_p > c->last_ul_pkts) {
					dp = cur_p - c->last_ul_pkts;
					db = (cur_b >= c->last_ul_bytes) ?
					     (cur_b - c->last_ul_bytes) : 0;
					c->last_ul_pkts = cur_p;
					c->last_ul_bytes = cur_b;
					c->last_used_jiffies = get_jiffies_64();
					u60_wdi3_touch_peer_activity(c->sta_mac);
				}
			}
		} else {
			u64 cur_dl_p = 0, cur_dl_b = 0;
			u8 dl_cid = c->is_ipv6 ? U60_CNT_DL_V6_OFFLOAD :
						 U60_CNT_DL_V4_OFFLOAD;

			if (u60_wdi3_read_fnr_counter(g_wdi3.ipa, dl_cid,
						      &cur_dl_p, &cur_dl_b) &&
			    cur_dl_p > c->last_dl_rt_pkts) {
				c->last_dl_rt_pkts = cur_dl_p;
				if (c->ip_proto == IPPROTO_UDP ||
				    (g_wdi3.active_bi_v4_cnt + g_wdi3.active_bi_v6_cnt) <= 1U) {
					c->last_used_jiffies = get_jiffies_64();
					u60_wdi3_touch_peer_activity(c->sta_mac);
				}
			}
		}
		last_used = c->last_used_jiffies;
		break;
	}
	mutex_unlock(&g_wdi3.lock);

	if (!found)
		return -ENOENT;

	flow_stats_update(&cls->stats, db, dp, 0, (unsigned long)last_used,
			  FLOW_ACTION_HW_STATS_IMMEDIATE);
	return 0;
}

static int u60_wdi3_tc_cls_cb(enum tc_setup_type type, void *type_data,
			      void *cb_priv)
{
	struct net_device *dev = cb_priv;
	struct flow_cls_offload *cls = type_data;

	if (type != TC_SETUP_CLSFLOWER || !dev || !cls)
		return -EOPNOTSUPP;

	switch (cls->command) {
	case FLOW_CLS_REPLACE:
		return u60_wdi3_tc_ft_replace(dev, cls);
	case FLOW_CLS_DESTROY:
		return u60_wdi3_tc_ft_destroy(dev, cls);
	case FLOW_CLS_STATS:
		return u60_wdi3_tc_ft_stats(dev, cls);
	default:
		return -EOPNOTSUPP;
	}
}

static int u60_wdi3_flow_indr_cb(struct net_device *dev, struct Qdisc *sch,
				 void *cb_priv, enum tc_setup_type type,
				 void *type_data, void *data,
				 void (*cleanup)(struct flow_block_cb *block_cb))
{
	struct flow_block_offload *bo = type_data;
	struct flow_block_cb *block_cb;

	if (type != TC_SETUP_FT || !dev || !bo || (dev->flags & IFF_LOOPBACK))
		return -EOPNOTSUPP;

	switch (bo->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_indr_block_cb_alloc(u60_wdi3_tc_cls_cb,
						    dev, dev, NULL, bo,
						    dev, sch, data, cb_priv,
						    cleanup);
		if (IS_ERR(block_cb))
			return PTR_ERR(block_cb);
		flow_block_cb_add(block_cb, bo);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(bo->block, u60_wdi3_tc_cls_cb, dev);
		if (!block_cb)
			return -ENOENT;
		flow_indr_block_cb_remove(block_cb, bo);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static LIST_HEAD(u60_ft_direct_cb_list);

int ipa_u60_wdi3_net_setup_tc(struct net_device *dev, enum tc_setup_type type,
			      void *type_data)
{
	struct flow_block_offload *bo = type_data;
	struct flow_block_cb *block_cb;

	if (type != TC_SETUP_FT || !dev || !bo)
		return -EOPNOTSUPP;
	if (bo->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	bo->driver_block_list = &u60_ft_direct_cb_list;
	bo->unlocked_driver_cb = true;

	switch (bo->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(bo->block, u60_wdi3_tc_cls_cb, dev);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			return 0;
		}
		block_cb = flow_block_cb_alloc(u60_wdi3_tc_cls_cb, dev, dev, NULL);
		if (IS_ERR(block_cb))
			return PTR_ERR(block_cb);
		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, bo);
		list_add_tail(&block_cb->driver_list, &u60_ft_direct_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(bo->block, u60_wdi3_tc_cls_cb, dev);
		if (!block_cb)
			return -ENOENT;
		if (!flow_block_cb_decref(block_cb)) {
			flow_block_cb_remove(block_cb, bo);
			list_del(&block_cb->driver_list);
		}
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_net_setup_tc);

static void u60_wdi3_peer_purge_work_fn(struct work_struct *work)
{
	bool purge_all = false, changed = false, bi_changed = false;
	unsigned long flags;
	u32 i;

	spin_lock_irqsave(&g_wdi3.mac_lock, flags);
	if (!g_wdi3.purge_pending) {
		spin_unlock_irqrestore(&g_wdi3.mac_lock, flags);
		return;
	}
	purge_all = g_wdi3.purge_all_peers;
	g_wdi3.purge_all_peers = false;
	g_wdi3.purge_pending = false;
	spin_unlock_irqrestore(&g_wdi3.mac_lock, flags);

	mutex_lock(&g_wdi3.lock);
	for (i = 0; i < U60_WDI3_MAX_UL_V4_FLOWS; i++) {
		if (!g_wdi3.ul_v4_flows[i].active)
			continue;
		if (purge_all ||
		    (!is_zero_ether_addr(g_wdi3.ul_v4_flows[i].spec.sta_mac) &&
		     !u60_wdi3_has_authorized_peer_mac(g_wdi3.ul_v4_flows[i].spec.sta_mac))) {
			u60_accum_and_free_flow_cnt_locked(g_wdi3.ipa,
							   g_wdi3.ul_v4_flows[i].cnt_id,
							   false);
			g_wdi3.ul_v4_flows[i].active = false;
			if (g_wdi3.active_ul_v4_cnt)
				g_wdi3.active_ul_v4_cnt--;
			changed = true;
		}
	}
	for (i = 0; i < U60_WDI3_MAX_UL_V6_FLOWS; i++) {
		if (!g_wdi3.ul_v6_flows[i].active)
			continue;
		if (purge_all ||
		    (!is_zero_ether_addr(g_wdi3.ul_v6_flows[i].spec.sta_mac) &&
		     !u60_wdi3_has_authorized_peer_mac(g_wdi3.ul_v6_flows[i].spec.sta_mac))) {
			u60_accum_and_free_flow_cnt_locked(g_wdi3.ipa,
							   g_wdi3.ul_v6_flows[i].cnt_id,
							   true);
			g_wdi3.ul_v6_flows[i].active = false;
			if (g_wdi3.active_ul_v6_cnt)
				g_wdi3.active_ul_v6_cnt--;
			changed = true;
		}
	}
	for (i = 0; i < U60_WDI3_MAX_BI_CONNS; i++) {
		struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[i];

		if (!c->slot_used)
			continue;
		if (purge_all ||
		    (c->dl_seen && !u60_wdi3_has_authorized_peer_mac(c->sta_mac))) {
			if (c->hw_installed) {
				u60_wdi3_teardown_bi_conn_hw_locked(c, &bi_changed);
				changed = true;
			}
			memset(c, 0, sizeof(*c));
		}
	}
	if (changed && g_wdi3.ipa && g_wdi3.pipes_active && !g_wdi3.pm_suspending)
		(void)u60_wdi3_commit_ep1_filters_locked(g_wdi3.ipa);
	if (bi_changed && g_wdi3.pipes_active && !g_wdi3.pm_suspending)
		schedule_work(&g_wdi3.qmi_dl_work);
	mutex_unlock(&g_wdi3.lock);
}

/*
 * Map a WCN7850 coherent ring or DDR doorbell (allocated in PCIe SID 0x801)
 * contiguously into IPA_SMMU_CB_AP (ipa->dev, SID 0x420) for GSIv5.0 access,
 * matching Stock 5.15 ipa_create_gsi_smmu_mapping() in ipa_uc_wdi.c.
 */
static int u60_wdi3_map_to_ipa_ap(struct device *ipa_dev,
				  struct device *wlan_dev,
				  dma_addr_t wlan_iova, size_t size,
				  struct u60_ap_iova_map *out)
{
	struct iommu_domain *pci_dom;
	unsigned long start, end, addr;
	struct scatterlist *sg;
	unsigned int n_pages, i;
	int ret;

	memset(out, 0, sizeof(*out));
	if (!ipa_dev || !wlan_dev || !size)
		return -EINVAL;

	pci_dom = iommu_get_domain_for_dev(wlan_dev);
	if (!pci_dom)
		return -ENODEV;

	start = ALIGN_DOWN((unsigned long)wlan_iova, PAGE_SIZE);
	end = ALIGN((unsigned long)wlan_iova + size, PAGE_SIZE);
	n_pages = (end - start) >> PAGE_SHIFT;
	if (!n_pages)
		return -EINVAL;

	dma_set_max_seg_size(ipa_dev, UINT_MAX);

	ret = sg_alloc_table(&out->sgt, n_pages, GFP_KERNEL);
	if (ret)
		return ret;

	for_each_sgtable_sg(&out->sgt, sg, i) {
		phys_addr_t phys;

		addr = start + ((unsigned long)i << PAGE_SHIFT);
		phys = iommu_iova_to_phys(pci_dom, addr);
		if (!phys) {
			sg_free_table(&out->sgt);
			return -EFAULT;
		}
		sg_set_page(sg, pfn_to_page(__phys_to_pfn(phys)), PAGE_SIZE, 0);
	}

	ret = dma_map_sgtable(ipa_dev, &out->sgt, DMA_BIDIRECTIONAL,
			      DMA_ATTR_SKIP_CPU_SYNC);
	if (ret) {
		sg_free_table(&out->sgt);
		return ret;
	}

	if (out->sgt.nents != 1 || sg_dma_len(out->sgt.sgl) < (end - start)) {
		dev_err(ipa_dev,
			"u60_wdi3: non-contiguous 0x420 ring map nents=%u len=%u expected=%lu\n",
			out->sgt.nents, sg_dma_len(out->sgt.sgl), end - start);
		dma_unmap_sgtable(ipa_dev, &out->sgt, DMA_BIDIRECTIONAL,
				  DMA_ATTR_SKIP_CPU_SYNC);
		sg_free_table(&out->sgt);
		return -EIO;
	}

	out->gsi_iova = sg_dma_address(out->sgt.sgl) + (wlan_iova & ~PAGE_MASK);
	out->mapped_len = end - start;
	out->mapped = true;
	return 0;
}

static void u60_wdi3_unmap_from_ipa_ap(struct device *ipa_dev,
				       struct u60_ap_iova_map *map)
{
	if (!map || !map->mapped)
		return;
	if (ipa_dev)
		dma_unmap_sgtable(ipa_dev, &map->sgt, DMA_BIDIRECTIONAL,
				  DMA_ATTR_SKIP_CPU_SYNC);
	sg_free_table(&map->sgt);
	memset(map, 0, sizeof(*map));
}

static void u60_wdi3_unmap_all_ap_rings(struct device *ipa_dev)
{
	u60_wdi3_unmap_from_ipa_ap(ipa_dev, &g_wdi3.rx_evt_db_ap_map);
	u60_wdi3_unmap_from_ipa_ap(ipa_dev, &g_wdi3.rx_evt_ap_map);
	u60_wdi3_unmap_from_ipa_ap(ipa_dev, &g_wdi3.rx_xfer_ap_map);
	u60_wdi3_unmap_from_ipa_ap(ipa_dev, &g_wdi3.tx_evt_ap_map);
	u60_wdi3_unmap_from_ipa_ap(ipa_dev, &g_wdi3.tx_xfer_ap_map);
}

/*
 * Program IPAv6.0 ep 1 (WLAN2_PROD) & ep 34 (WLAN2_CONS) registers using
 * strictly valid IPA_HW_v6_0 registers (matching Stock dp_ipa.c:3060-3103).
 */
static void u60_wdi3_program_ipa_endpoints(struct ipa *ipa)
{
	void __iomem *base = ipa->reg_virt;
	const struct reg *reg;

	/* --- ep 1: WLAN2_PROD (WCN7850 -> IPA, TX/Producer, GSI ch 0) --- */
	reg = ipa_reg(ipa, ENDP_INIT_CFG);
	iowrite32(0x00000200, base + reg_n_offset(reg, U60_WDI3_EP_RX)); /* PIPE_REPLICATE_EN */

	reg = ipa_reg(ipa, ENDP_INIT_NAT);
	iowrite32(0x00000000, base + reg_n_offset(reg, U60_WDI3_EP_RX)); /* Per-rule NAT action */

	reg = ipa_reg(ipa, ENDP_INIT_HDR);
	/* HDR_LEN=14 (0x0e) | HDR_OFST_PKT_SIZE_VALID=1 (0x80000), metadata from 0x111c */
	iowrite32(0x0008000e, base + reg_n_offset(reg, U60_WDI3_EP_RX));

	reg = ipa_reg(ipa, ENDP_INIT_HDR_EXT);
	iowrite32(0x00000000, base + reg_n_offset(reg, U60_WDI3_EP_RX)); /* HDR_LITTLE_ENDIAN (0) */

	/* ENDP_INIT_HDR_METADATA_n (0x101c + 0x100 * n, updated per-pkt by GSI WDI3_V2) */
	iowrite32(((u32)g_wdi3.wan_mux_id & 0xffU) << 16,
		  base + 0x101c + 0x100 * U60_WDI3_EP_RX);

	reg = ipa_reg(ipa, ENDP_INIT_MODE);
	iowrite32((U60_WDI3_EP_EXC << 4),
		  base + reg_n_offset(reg, U60_WDI3_EP_RX)); /* BASIC, DEST=46 */

	reg = ipa_reg(ipa, ENDP_INIT_AGGR);
	iowrite32(0x00000000, base + reg_n_offset(reg, U60_WDI3_EP_RX)); /* IPA_BYPASS_AGGR */

	reg = ipa_reg(ipa, ENDP_INIT_DEAGGR);
	iowrite32(0x00000000, base + reg_n_offset(reg, U60_WDI3_EP_RX));

	reg = ipa_reg(ipa, ENDP_INIT_RSRC_GRP);
	iowrite32(0x00000000, base + reg_n_offset(reg, U60_WDI3_EP_RX)); /* IPA_v6_0_GROUP_UL (0) */

	reg = ipa_reg(ipa, ENDP_INIT_SEQ);
	iowrite32(0x00000004, base + reg_n_offset(reg, U60_WDI3_EP_RX)); /* Live 5.15 silicon EP 1 SEQ=0x4 */

	reg = ipa_reg(ipa, ENDP_INIT_DRBIP_CFG);
	iowrite32(0x00000003, base + reg_n_offset(reg, U60_WDI3_EP_RX)); /* Live 5.15 silicon EP 1 DRBIP_CFG=0x3 */

	reg = ipa_reg(ipa, ENDP_STATUS);
	iowrite32(0x00000000, base + reg_n_offset(reg, U60_WDI3_EP_RX));

	/* Explicitly zero ENDP_FILTER_CACHE_CFG_1 (0x115c), skipped by ipa_filter_config() */
	iowrite32(0x00000000, base + 0x105c + 0x100 * U60_WDI3_EP_RX);

	/* --- ep 34: WLAN2_CONS (IPA -> WCN7850, RX/Consumer, GSI ch 3) --- */
	reg = ipa_reg(ipa, ENDP_INIT_CFG);
	iowrite32(0x00000200, base + reg_n_offset(reg, U60_WDI3_EP_TX));

	reg = ipa_reg(ipa, ENDP_INIT_HDR);
	iowrite32(0x0000000e, base + reg_n_offset(reg, U60_WDI3_EP_TX)); /* HDR_LEN = 14 */

	reg = ipa_reg(ipa, ENDP_INIT_HDR_EXT);
	iowrite32(0x00000000, base + reg_n_offset(reg, U60_WDI3_EP_TX)); /* HDR_LITTLE_ENDIAN (0) */

	reg = ipa_reg(ipa, ENDP_INIT_HDR_METADATA_MASK);
	iowrite32(0x00000000, base + reg_n_offset(reg, U60_WDI3_EP_TX));

	reg = ipa_reg(ipa, ENDP_INIT_AGGR);
	iowrite32(0x04020051, base + reg_n_offset(reg, U60_WDI3_EP_TX)); /* Stock golden GENERIC aggr */

	/* Live 5.15.194 silicon EP 34 IPA_ENDP_INIT_HOL_TIMER_34 = 0x11f (avoid 0-tick HOLB drops!) */
	reg = ipa_reg(ipa, ENDP_INIT_HOL_BLOCK_TIMER);
	iowrite32(0x0000011f, base + reg_n_offset(reg, U60_WDI3_EP_TX));

	reg = ipa_reg(ipa, ENDP_INIT_HOL_BLOCK_EN);
	iowrite32(0x00000001, base + reg_n_offset(reg, U60_WDI3_EP_TX)); /* HOLB drop enabled */

	reg = ipa_reg(ipa, ENDP_INIT_RSRC_GRP);
	iowrite32(0x00000001, base + reg_n_offset(reg, U60_WDI3_EP_TX)); /* IPA_v6_0_GROUP_DL (1) */

	reg = ipa_reg(ipa, ENDP_STATUS);
	iowrite32(0x00000000, base + reg_n_offset(reg, U60_WDI3_EP_TX));

	/* Explicitly zero ENDP_ROUTER_CACHE_CFG_34 (0x3260) */
	iowrite32(0x00000000, base + 0x1060 + 0x100 * U60_WDI3_EP_TX);
}

static int u60_wdi3_try_activate_locked(void);

/*
 * Pause GSI WDI3 channels across s2idle WITHOUT resetting or deallocating
 * GSI ch 0 / ch 3 or touching WBM2SW6 HP! Because WCN7850 keeps its SRNG
 * hardware HP/TP pointers intact in AP mode across s2idle, GSI RP/WP must
 * also remain preserved 1:1.
 */
static bool u60_wdi3_has_active_vdev(void);

static void u60_wdi3_pause_locked(void)
{
	struct ipa *ipa = g_wdi3.ipa;

	if (!g_wdi3.pipes_allocated || g_wdi3.pipes_paused)
		return;

	WRITE_ONCE(g_wdi3.pipes_active, false);
	g_wdi3.pipes_paused = true;

	if (g_wdi3.wlan_registered && g_wdi3.wlan.on_pipes_paused)
		g_wdi3.wlan.on_pipes_paused(g_wdi3.wlan.priv);

	if (ipa) {
		bool temp_pm = false;

		if (!g_wdi3.pm_held &&
		    (g_wdi3.rx_evt_ring_id != U32_MAX ||
		     g_wdi3.tx_evt_ring_id != U32_MAX)) {
			if (pm_runtime_get_sync(ipa->dev) >= 0)
				temp_pm = true;
			else
				pm_runtime_put_noidle(ipa->dev);
		}
		if (g_wdi3.pm_held || temp_pm) {
			if (g_wdi3.rx_evt_ring_id != U32_MAX)
				(void)gsi_u60_wdi3_channel_stop(&ipa->gsi, U60_WDI3_CH_RX);
			if (g_wdi3.tx_evt_ring_id != U32_MAX)
				(void)gsi_u60_wdi3_channel_stop(&ipa->gsi, U60_WDI3_CH_TX);
		}
		if (temp_pm)
			pm_runtime_put_autosuspend(ipa->dev);
		if (g_wdi3.pm_held) {
			pm_runtime_put_autosuspend(ipa->dev);
			g_wdi3.pm_held = false;
		}
	}
}

static void u60_wdi3_restore_hw_tables_on_resume_locked(struct ipa *ipa)
{
	const struct ipa_mem *pdn_mem, *ap_hdr, *v4_rt, *v6_rt;
	struct gsi_trans *trans;
	bool restored_rt = false;
	u32 slot;

	if (!ipa)
		return;

	(void)u60_wdi3_commit_ep1_filters_locked(ipa);

	if (g_wdi3.nat_hw_ready && g_wdi3.nat_virt && g_wdi3.nat_pub_ip_h) {
		pdn_mem = ipa_mem_find(ipa, IPA_MEM_PDN_CONFIG);
		if (pdn_mem && pdn_mem->size >= sizeof(struct u60_ipa_pdn_entry)) {
			trans = ipa_cmd_trans_alloc(ipa, 3);
			if (trans) {
				ipa_cmd_register_write_add(trans, 0, 0, 0, false);
				ipa_u60_cmd_nat_v4_init_add(
					trans,
					g_wdi3.nat_dma + U60_NAT_BASE_OFF,
					g_wdi3.nat_dma + U60_NAT_EXPN_OFF,
					g_wdi3.nat_dma + U60_NAT_INDX_BASE_OFF,
					g_wdi3.nat_dma + U60_NAT_INDX_EXPN_OFF,
					U60_NAT_BASE_ENTRIES - 1U,
					U60_NAT_EXPN_ENTRIES,
					pdn_mem->offset);
				ipa_cmd_dma_shared_mem_add(
					trans, pdn_mem->offset,
					sizeof(struct u60_ipa_pdn_entry),
					g_wdi3.nat_dma + U60_NAT_PDN_OFF, true);
				gsi_trans_commit_wait(trans);
			}
		}
	}

	ap_hdr = ipa_mem_find(ipa, IPA_MEM_AP_HEADER);
	v4_rt = ipa_mem_find(ipa, IPA_MEM_V4_ROUTE);
	v6_rt = ipa_mem_find(ipa, IPA_MEM_V6_ROUTE);
	if (g_wdi3.rule_virt && ap_hdr && v4_rt && v6_rt) {
		for (slot = 0; slot < U60_AP_DL_RT_MAX_SLOTS; slot++) {
			u32 rt_idx, hdr_ap_off;
			dma_addr_t hdr_stage_dma, ptr_dma;

			if (!g_wdi3.dl_rt_slots[slot].valid)
				continue;
			rt_idx = g_wdi3.dl_rt_slots[slot].rt_tbl_idx;
			hdr_ap_off = slot * 32U;
			if (rt_idx >= ipa->route_count || hdr_ap_off + 32U > ap_hdr->size)
				continue;
			hdr_stage_dma = g_wdi3.rule_dma + U60_WDI3_DL_HDR_OFF + hdr_ap_off;
			ptr_dma = g_wdi3.rule_dma + U60_WDI3_DL_RT_PTRS_OFF + (slot * 16U);
			trans = ipa_cmd_trans_alloc(ipa, 3);
			if (!trans)
				break;
			ipa_cmd_dma_shared_mem_add(trans, ap_hdr->offset + hdr_ap_off,
						   32U, hdr_stage_dma, true);
			ipa_cmd_dma_shared_mem_add(trans, v4_rt->offset + rt_idx * sizeof(__le64),
						   sizeof(__le64), ptr_dma, true);
			ipa_cmd_dma_shared_mem_add(trans, v6_rt->offset + rt_idx * sizeof(__le64),
						   sizeof(__le64), ptr_dma + sizeof(__le64), true);
			gsi_trans_commit_wait(trans);
			restored_rt = true;
		}
		if (restored_rt)
			(void)ipa_table_hash_flush(ipa);
	}
}

static int u60_wdi3_resume_locked(void)
{
	struct ipa *ipa = g_wdi3.ipa;
	int ret;

	if (g_wdi3.pm_suspending || !g_wdi3.ipa_ready ||
	    !g_wdi3.wlan_registered || !u60_wdi3_has_active_vdev() || !ipa)
		return 0;

	if (!g_wdi3.pipes_allocated)
		return u60_wdi3_try_activate_locked();

	if (!g_wdi3.pipes_paused)
		return 0;

	if (!g_wdi3.pm_held) {
		ret = pm_runtime_get_sync(ipa->dev);
		if (ret < 0) {
			pm_runtime_put_noidle(ipa->dev);
			return ret;
		}
		g_wdi3.pm_held = true;
	}

	u60_wdi3_program_ipa_endpoints(ipa);
	(void)u60_wdi3_ensure_fnr_base_regs_locked(ipa);
	u60_wdi3_restore_hw_tables_on_resume_locked(ipa);

	if (g_wdi3.tx_evt_ring_id != U32_MAX) {
		ret = gsi_u60_wdi3_channel_start(&ipa->gsi, U60_WDI3_CH_TX);
		if (ret) {
			dev_err(ipa->dev, "u60_wdi3: resume TX ch 3 start failed: %d\n",
				ret);
			return ret;
		}
	}
	if (g_wdi3.rx_evt_ring_id != U32_MAX) {
		ret = gsi_u60_wdi3_channel_start(&ipa->gsi, U60_WDI3_CH_RX);
		if (ret) {
			dev_err(ipa->dev, "u60_wdi3: resume RX ch 0 start failed: %d\n",
				ret);
			return ret;
		}
	}

	g_wdi3.pipes_paused = false;
	WRITE_ONCE(g_wdi3.pipes_active, true);
	u60_wdi3_update_rx_qmap_id_locked();

	if (g_wdi3.wlan.on_pipes_resumed)
		g_wdi3.wlan.on_pipes_resumed(g_wdi3.wlan.priv);

	if (!g_wdi3.qmi_ul_0x24_notified)
		g_wdi3.qmi_ul_retry_left = 20;
	schedule_work(&g_wdi3.qmi_dl_work);
	return 0;
}

static void u60_wdi3_deactivate_locked(void)
{
	struct ipa *ipa = g_wdi3.ipa;

	if (!g_wdi3.pipes_allocated && !g_wdi3.pipes_active)
		return;

	WRITE_ONCE(g_wdi3.pipes_active, false);
	WRITE_ONCE(g_wdi3.pipes_allocated, false);
	g_wdi3.pipes_paused = false;

	if (g_wdi3.wlan_registered && g_wdi3.wlan.on_pipes_deactivated)
		g_wdi3.wlan.on_pipes_deactivated(g_wdi3.wlan.priv);

	if (ipa) {
		bool temp_pm = false;

		if (!g_wdi3.pm_held &&
		    (g_wdi3.rx_evt_ring_id != U32_MAX ||
		     g_wdi3.tx_evt_ring_id != U32_MAX)) {
			if (pm_runtime_get_sync(ipa->dev) >= 0)
				temp_pm = true;
			else
				pm_runtime_put_noidle(ipa->dev);
		}

		if (g_wdi3.pm_held || temp_pm) {
			if (g_wdi3.rx_evt_ring_id != U32_MAX) {
				(void)gsi_u60_wdi3_channel_stop(&ipa->gsi, U60_WDI3_CH_RX);
				gsi_u60_wdi3_channel_teardown(&ipa->gsi, U60_WDI3_CH_RX,
							      g_wdi3.rx_evt_ring_id);
				g_wdi3.rx_evt_ring_id = U32_MAX;
			}
			if (g_wdi3.tx_evt_ring_id != U32_MAX) {
				(void)gsi_u60_wdi3_channel_stop(&ipa->gsi, U60_WDI3_CH_TX);
				gsi_u60_wdi3_channel_teardown(&ipa->gsi, U60_WDI3_CH_TX,
							      g_wdi3.tx_evt_ring_id);
				g_wdi3.tx_evt_ring_id = U32_MAX;
			}
		}

		u60_wdi3_unmap_all_ap_rings(ipa->dev);
		if (temp_pm)
			pm_runtime_put_autosuspend(ipa->dev);
		if (g_wdi3.pm_held) {
			pm_runtime_put_autosuspend(ipa->dev);
			g_wdi3.pm_held = false;
		}
	}
}

static bool u60_wdi3_has_active_vdev(void)
{
	int i;

	for (i = 0; i < U60_WDI3_MAX_VDEVS; i++) {
		if (READ_ONCE(g_wdi3.vdevs[i].valid) &&
		    !g_wdi3.vdevs[i].is_sta)
			return true;
	}
	return false;
}

static int u60_wdi3_try_activate_locked(void)
{
	struct ipa *ipa = g_wdi3.ipa;
	const struct ipa_u60_wdi3_wlan_params *w = &g_wdi3.wlan;
	struct platform_device *ipa_pdev;
	struct resource *gsi_res;
	const struct reg *db_reg;
	phys_addr_t rx_gsi_db_pa, tx_gsi_db_pa;
	void __iomem *tx_gsi_db_iomem;
	u32 rx_scratch2, rx_scratch3, tx_scratch2, tx_scratch3;
	int ret;

	if (g_wdi3.pipes_allocated) {
		if (g_wdi3.pipes_paused && !g_wdi3.pm_suspending)
			return u60_wdi3_resume_locked();
		return 0;
	}

	if (g_wdi3.pipes_active || g_wdi3.pm_suspending ||
	    !g_wdi3.ipa_ready || !g_wdi3.wlan_registered ||
	    !u60_wdi3_has_active_vdev() || !ipa)
		return 0;

	ipa_pdev = to_platform_device(ipa->dev);
	gsi_res = platform_get_resource_byname(ipa_pdev, IORESOURCE_MEM, "gsi-reg");
	if (!gsi_res)
		gsi_res = platform_get_resource_byname(ipa_pdev, IORESOURCE_MEM, "gsi");
	if (!gsi_res)
		gsi_res = platform_get_resource(ipa_pdev, IORESOURCE_MEM, 1);
	if (!gsi_res) {
		dev_err(ipa->dev, "u60_wdi3: failed to query GSI MMIO resource\n");
		return -ENODEV;
	}

	ret = pm_runtime_get_sync(ipa->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(ipa->dev);
		return ret;
	}
	g_wdi3.pm_held = true;

	u60_wdi3_program_ipa_endpoints(ipa);

	ret = u60_wdi3_commit_ep1_filters_locked(ipa);
	if (ret) {
		dev_err(ipa->dev, "u60_wdi3: initial ep1 filter commit failed: %d\n", ret);
		goto err_pm;
	}

	/*
	 * 0. Map all 4 WCN7850 SRNG rings + DDR wrp doorbell into IPA_SMMU_CB_AP
	 *    (ipa->dev, SID 0x420), ordered so both 32KB event rings (tx_evt & rx_evt)
	 *    land on 64KB (2 * R_LENGTH) boundaries for exact EV_CH_E_DOORBELL_0 wp!
	 */
	ret = u60_wdi3_map_to_ipa_ap(ipa->dev, w->wlan_dev,
				     w->rx_xfer_ring_iova, w->rx_xfer_ring_size,
				     &g_wdi3.rx_xfer_ap_map);
	if (ret) {
		dev_err(ipa->dev, "u60_wdi3: 0x420 map rx_xfer_ring failed: %d\n", ret);
		goto err_unmap_ap;
	}

	ret = u60_wdi3_map_to_ipa_ap(ipa->dev, w->wlan_dev,
				     w->tx_xfer_ring_iova, w->tx_xfer_ring_size,
				     &g_wdi3.tx_xfer_ap_map);
	if (ret) {
		dev_err(ipa->dev, "u60_wdi3: 0x420 map tx_xfer_ring failed: %d\n", ret);
		goto err_unmap_ap;
	}

	ret = u60_wdi3_map_to_ipa_ap(ipa->dev, w->wlan_dev,
				     w->tx_evt_ring_iova, w->tx_evt_ring_size,
				     &g_wdi3.tx_evt_ap_map);
	if (ret) {
		dev_err(ipa->dev, "u60_wdi3: 0x420 map tx_evt_ring failed: %d\n", ret);
		goto err_unmap_ap;
	}

	ret = u60_wdi3_map_to_ipa_ap(ipa->dev, w->wlan_dev,
				     w->rx_evt_db_iova, sizeof(u32),
				     &g_wdi3.rx_evt_db_ap_map);
	if (ret) {
		dev_err(ipa->dev, "u60_wdi3: 0x420 map rx_evt_db failed: %d\n", ret);
		goto err_unmap_ap;
	}

	ret = u60_wdi3_map_to_ipa_ap(ipa->dev, w->wlan_dev,
				     w->rx_evt_ring_iova, w->rx_evt_ring_size,
				     &g_wdi3.rx_evt_ap_map);
	if (ret) {
		dev_err(ipa->dev, "u60_wdi3: 0x420 map rx_evt_ring failed: %d\n", ret);
		goto err_unmap_ap;
	}

	/*
	 * 1. Setup GSI TX channel (ch 3 -> ep 34, FROM_GSI):
	 *    Transfer Ring = WBM2SW6 (32B), Event Ring = TCL5 (32B, PCIe BAR0 HP doorbell)
	 */
	tx_scratch2 = 8U; /* update_rp_moderation_threshold = 8 */
	tx_scratch3 = ((u32)w->tx_bank_id & 0x3fU) << 22;

	ret = gsi_u60_wdi3_channel_setup(&ipa->gsi, U60_WDI3_CH_TX, false,
					 g_wdi3.tx_xfer_ap_map.gsi_iova,
					 w->tx_xfer_ring_size, 32,
					 w->tx_xfer_db_pa,
					 g_wdi3.tx_evt_ap_map.gsi_iova,
					 w->tx_evt_ring_size, 32,
					 (u64)w->tx_evt_db_pa, true,
					 tx_scratch2, tx_scratch3,
					 &g_wdi3.tx_evt_ring_id);
	if (ret) {
		dev_err(ipa->dev, "u60_wdi3: GSI TX ch 3 setup failed: %d\n", ret);
		goto err_unmap_ap;
	}

	/*
	 * 2. Setup GSI RX channel (ch 0 -> ep 1, TO_GSI):
	 *    Transfer Ring = REO2SW4 (32B), Event Ring = SW2RXDMA_BUF2 (8B, DDR wrp doorbell)
	 *    CH_0_SCRATCH_2 bits [12:5] = qmap_id (wan_mux_id = 1 for rmnet_data0)
	 */
	rx_scratch2 = u60_wdi3_build_rx_scratch2(w, g_wdi3.wan_mux_id);
	rx_scratch3 = (u32)w->rx_pkt_offset & 0xffffU;

	ret = gsi_u60_wdi3_channel_setup(&ipa->gsi, U60_WDI3_CH_RX, true,
					 g_wdi3.rx_xfer_ap_map.gsi_iova,
					 w->rx_xfer_ring_size, 32,
					 w->rx_xfer_db_pa,
					 g_wdi3.rx_evt_ap_map.gsi_iova,
					 w->rx_evt_ring_size, 8,
					 (u64)g_wdi3.rx_evt_db_ap_map.gsi_iova, false,
					 rx_scratch2, rx_scratch3,
					 &g_wdi3.rx_evt_ring_id);
	if (ret) {
		dev_err(ipa->dev, "u60_wdi3: GSI RX ch 0 setup failed: %d\n", ret);
		goto err_teardown_tx;
	}
	g_wdi3.rx_scratch2_cur = rx_scratch2;

	/* 3. Start TX ch 3 first, then RX ch 0 */
	ret = gsi_u60_wdi3_channel_start(&ipa->gsi, U60_WDI3_CH_TX);
	if (ret)
		goto err_teardown_rx;

	ret = gsi_u60_wdi3_channel_start(&ipa->gsi, U60_WDI3_CH_RX);
	if (ret)
		goto err_stop_tx;

	db_reg = gsi_reg(&ipa->gsi, CH_C_DOORBELL_0);
	rx_gsi_db_pa = gsi_res->start + reg_n_offset(db_reg, U60_WDI3_CH_RX);
	tx_gsi_db_pa = gsi_res->start + reg_n_offset(db_reg, U60_WDI3_CH_TX);
	tx_gsi_db_iomem = ipa->gsi.virt + reg_n_offset(db_reg, U60_WDI3_CH_TX);

	if (w->on_pipes_activated) {
		ret = w->on_pipes_activated(w->priv, rx_gsi_db_pa, tx_gsi_db_pa,
					    tx_gsi_db_iomem);
		if (ret) {
			dev_err(ipa->dev, "u60_wdi3: ath12k on_pipes_activated failed: %d\n",
				ret);
			goto err_stop_rx;
		}
	}

	WRITE_ONCE(g_wdi3.pipes_allocated, true);
	g_wdi3.pipes_paused = false;
	WRITE_ONCE(g_wdi3.pipes_active, true);
	g_wdi3.qmi_ul_retry_left = 20;
	schedule_work(&g_wdi3.qmi_dl_work);
	dev_info(ipa->dev,
		 "u60_wdi3: WDI3_V2 ACTIVE (RX ch0/ep1 ev=%u db=%pa scratch2=0x%08x, TX ch3/ep34 ev=%u db=%pa bank=%u pkt_ofst=%u)\n",
		 g_wdi3.rx_evt_ring_id, &rx_gsi_db_pa, g_wdi3.rx_scratch2_cur,
		 g_wdi3.tx_evt_ring_id, &tx_gsi_db_pa,
		 w->tx_bank_id, w->rx_pkt_offset);
	return 0;

err_stop_rx:
	(void)gsi_u60_wdi3_channel_stop(&ipa->gsi, U60_WDI3_CH_RX);
err_stop_tx:
	(void)gsi_u60_wdi3_channel_stop(&ipa->gsi, U60_WDI3_CH_TX);
err_teardown_rx:
	gsi_u60_wdi3_channel_teardown(&ipa->gsi, U60_WDI3_CH_RX, g_wdi3.rx_evt_ring_id);
	g_wdi3.rx_evt_ring_id = U32_MAX;
err_teardown_tx:
	gsi_u60_wdi3_channel_teardown(&ipa->gsi, U60_WDI3_CH_TX, g_wdi3.tx_evt_ring_id);
	g_wdi3.tx_evt_ring_id = U32_MAX;
err_unmap_ap:
	u60_wdi3_unmap_all_ap_rings(ipa->dev);
err_pm:
	if (g_wdi3.pm_held) {
		pm_runtime_put_autosuspend(ipa->dev);
		g_wdi3.pm_held = false;
	}
	return ret;
}

int ipa_u60_wdi3_register_wlan(const struct ipa_u60_wdi3_wlan_params *params)
{
	int ret;

	if (!params || !params->wlan_dev)
		return -EINVAL;

	mutex_lock(&g_wdi3.lock);
	if (g_wdi3.wlan_registered)
		u60_wdi3_deactivate_locked();

	g_wdi3.wlan = *params;
	g_wdi3.wlan_registered = true;
	ret = u60_wdi3_try_activate_locked();
	mutex_unlock(&g_wdi3.lock);

	return ret;
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_register_wlan);

void ipa_u60_wdi3_unregister_wlan(void *priv)
{
	unsigned long flags;
	int i;

	mutex_lock(&g_wdi3.lock);
	if (g_wdi3.wlan_registered && (!priv || g_wdi3.wlan.priv == priv)) {
		u60_wdi3_deactivate_locked();
		memset(&g_wdi3.wlan, 0, sizeof(g_wdi3.wlan));
		g_wdi3.wlan_registered = false;
	}
	mutex_unlock(&g_wdi3.lock);

	spin_lock_irqsave(&g_wdi3.mac_lock, flags);
	for (i = 0; i < U60_WDI3_MAX_VDEVS; i++)
		g_wdi3.vdevs[i].valid = false;
	for (i = 0; i < U60_WDI3_MAX_PEERS; i++)
		g_wdi3.peers[i].valid = false;
	g_wdi3.purge_all_peers = true;
	g_wdi3.purge_pending = true;
	spin_unlock_irqrestore(&g_wdi3.mac_lock, flags);
	schedule_work(&g_wdi3.peer_purge_work);
	flush_work(&g_wdi3.peer_purge_work);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_unregister_wlan);

static void u60_wdi3_register_vdev_common(struct net_device *ndev, u8 vdev_id,
					  const u8 *mac, bool is_sta)
{
	unsigned long flags;
	int i, free_idx = -1;

	if (!ndev || !mac)
		return;

	spin_lock_irqsave(&g_wdi3.mac_lock, flags);
	for (i = 0; i < U60_WDI3_MAX_VDEVS; i++) {
		if (g_wdi3.vdevs[i].valid && g_wdi3.vdevs[i].vdev_id == vdev_id) {
			free_idx = i;
			break;
		}
		if (!g_wdi3.vdevs[i].valid && free_idx < 0)
			free_idx = i;
	}
	if (free_idx >= 0) {
		WRITE_ONCE(g_wdi3.vdevs[free_idx].ndev, ndev);
		ether_addr_copy(g_wdi3.vdevs[free_idx].mac, mac);
		g_wdi3.vdevs[free_idx].vdev_id = vdev_id;
		g_wdi3.vdevs[free_idx].is_sta = is_sta;
		smp_wmb();
		WRITE_ONCE(g_wdi3.vdevs[free_idx].valid, true);
	}
	spin_unlock_irqrestore(&g_wdi3.mac_lock, flags);

	if (!is_sta) {
		mutex_lock(&g_wdi3.lock);
		(void)u60_wdi3_try_activate_locked();
		mutex_unlock(&g_wdi3.lock);
	}
}

void ipa_u60_wdi3_register_vdev(struct net_device *ndev, u8 vdev_id, const u8 *mac)
{
	u60_wdi3_register_vdev_common(ndev, vdev_id, mac, false);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_register_vdev);

void ipa_u60_wdi3_register_sta_vdev(struct net_device *ndev, u8 vdev_id,
				    const u8 *mac)
{
	u60_wdi3_register_vdev_common(ndev, vdev_id, mac, true);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_register_sta_vdev);

void ipa_u60_wdi3_unregister_vdev(u8 vdev_id)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&g_wdi3.mac_lock, flags);
	for (i = 0; i < U60_WDI3_MAX_VDEVS; i++) {
		if (g_wdi3.vdevs[i].valid && g_wdi3.vdevs[i].vdev_id == vdev_id)
			WRITE_ONCE(g_wdi3.vdevs[i].valid, false);
	}
	for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
		if (g_wdi3.peers[i].valid && g_wdi3.peers[i].vdev_id == vdev_id)
			WRITE_ONCE(g_wdi3.peers[i].valid, false);
	}
	g_wdi3.purge_all_peers = true;
	g_wdi3.purge_pending = true;
	spin_unlock_irqrestore(&g_wdi3.mac_lock, flags);

	schedule_work(&g_wdi3.peer_purge_work);
	flush_work(&g_wdi3.peer_purge_work);
	synchronize_rcu();

	/* When the last AP vdev stops (e.g. u60-wifi-mgr idle-sleep), immediately
	 * pause GSI WDI3 channels and drop IPA runtime PM vote so neither GSI DMA
	 * nor PM_POST_SUSPEND touches WCN7850 BAR0 while Wi-Fi is idle/M3!
	 */
	mutex_lock(&g_wdi3.lock);
	if (!u60_wdi3_has_active_vdev())
		u60_wdi3_pause_locked();
	mutex_unlock(&g_wdi3.lock);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_unregister_vdev);

static void u60_wdi3_sync_peer_common(u8 vdev_id, u16 peer_id, u16 ast_hash,
				      const u8 *sta_mac, bool add, bool is_sta)
{
	unsigned long flags;
	int i, free_idx = -1;

	if (!sta_mac || !is_valid_ether_addr(sta_mac))
		return;

	spin_lock_irqsave(&g_wdi3.mac_lock, flags);
	if (!add) {
		bool removed_ap = false;

		for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
			if (g_wdi3.peers[i].valid &&
			    g_wdi3.peers[i].is_sta == is_sta &&
			    ether_addr_equal(g_wdi3.peers[i].mac, sta_mac)) {
				WRITE_ONCE(g_wdi3.peers[i].valid, false);
				if (!is_sta)
					removed_ap = true;
			}
		}
		if (removed_ap)
			g_wdi3.purge_pending = true;
		spin_unlock_irqrestore(&g_wdi3.mac_lock, flags);
		if (removed_ap)
			schedule_work(&g_wdi3.peer_purge_work);
		return;
	}
	for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
		if (g_wdi3.peers[i].valid &&
		    g_wdi3.peers[i].is_sta == is_sta &&
		    ether_addr_equal(g_wdi3.peers[i].mac, sta_mac)) {
			free_idx = i;
			break;
		}
		if (!g_wdi3.peers[i].valid && free_idx < 0)
			free_idx = i;
	}
	if (add && free_idx >= 0) {
		ether_addr_copy(g_wdi3.peers[free_idx].mac, sta_mac);
		g_wdi3.peers[free_idx].vdev_id = vdev_id;
		g_wdi3.peers[free_idx].peer_id = peer_id;
		g_wdi3.peers[free_idx].ast_hash = ast_hash;
		g_wdi3.peers[free_idx].last_active_jiffies = jiffies;
		g_wdi3.peers[free_idx].is_sta = is_sta;
		smp_wmb();
		WRITE_ONCE(g_wdi3.peers[free_idx].valid, true);
	}
	spin_unlock_irqrestore(&g_wdi3.mac_lock, flags);
}

void ipa_u60_wdi3_sync_peer(u8 vdev_id, u16 peer_id, u16 ast_hash,
			    const u8 *sta_mac, bool add)
{
	u60_wdi3_sync_peer_common(vdev_id, peer_id, ast_hash, sta_mac, add, false);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_sync_peer);

void ipa_u60_wdi3_sync_sta_peer(u8 vdev_id, u16 peer_id, u16 ast_hash,
				const u8 *bssid, bool add)
{
	u60_wdi3_sync_peer_common(vdev_id, peer_id, ast_hash, bssid, add, true);
}
EXPORT_SYMBOL_GPL(ipa_u60_wdi3_sync_sta_peer);

static struct net_device *u60_wdi3_resolve_netdev_rcu(const struct ethhdr *eth,
						      u16 proto,
						      u8 *out_vdev_id,
						      bool *out_src_peer_auth)
{
	struct net_device *ap_fallback = NULL;
	struct net_device *sta_assoc_ndev = NULL;
	u8 ap_fallback_vid = 0, sta_assoc_vid = 0;
	int i, j, pass;

	*out_vdev_id = 0;
	*out_src_peer_auth = false;

	/* 1. Exact peer source MAC -> vdev_id match (check local AP clients first,
	 *    then WISP STA upstream AP BSSID).
	 */
	for (pass = 0; pass < 2; pass++) {
		bool want_sta = (pass == 1);

		for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
			u8 vid;

			if (!READ_ONCE(g_wdi3.peers[i].valid) ||
			    g_wdi3.peers[i].is_sta != want_sta)
				continue;
			if (!ether_addr_equal(g_wdi3.peers[i].mac, eth->h_source))
				continue;
			vid = g_wdi3.peers[i].vdev_id;
			for (j = 0; j < U60_WDI3_MAX_VDEVS; j++) {
				struct net_device *ndev;

				if (!READ_ONCE(g_wdi3.vdevs[j].valid) ||
				    g_wdi3.vdevs[j].vdev_id != vid)
					continue;
				ndev = READ_ONCE(g_wdi3.vdevs[j].ndev);
				if (ndev && (ndev->flags & IFF_UP)) {
					WRITE_ONCE(g_wdi3.peers[i].last_active_jiffies,
						   jiffies);
					*out_vdev_id = vid;
					*out_src_peer_auth = !want_sta;
					return ndev;
				}
			}
		}
	}

	/* 2. Pre-authorized 802.1X EAPOL from a newly associating AP client
	 *    (WISP STA upstream BSSID is already registered at ASSOC in Step 1).
	 */
	if (unlikely(proto == ETH_P_PAE || proto == ETH_P_PREAUTH)) {
		for (j = 0; j < U60_WDI3_MAX_VDEVS; j++) {
			struct net_device *ndev;

			if (!READ_ONCE(g_wdi3.vdevs[j].valid) ||
			    g_wdi3.vdevs[j].is_sta)
				continue;
			ndev = READ_ONCE(g_wdi3.vdevs[j].ndev);
			if (!ndev || !(ndev->flags & IFF_UP))
				continue;
			if (ether_addr_equal(g_wdi3.vdevs[j].mac, eth->h_dest) ||
			    ether_addr_equal(ndev->dev_addr, eth->h_dest)) {
				*out_vdev_id = g_wdi3.vdevs[j].vdev_id;
				return ndev;
			}
			if (!ap_fallback) {
				ap_fallback = ndev;
				ap_fallback_vid = g_wdi3.vdevs[j].vdev_id;
			}
		}
		if (ap_fallback) {
			*out_vdev_id = ap_fallback_vid;
			return ap_fallback;
		}
	}

	/* 3. Unicast destination MAC match: check UP AP vdevs first, then UP STA
	 *    vdevs (delivers WISP DHCP Offer / gateway-routed frames whose L2 SA
	 *    differs from the upstream Wi-Fi BSSID directly to wlan0).
	 */
	for (pass = 0; pass < 2; pass++) {
		bool want_sta = (pass == 1);

		for (j = 0; j < U60_WDI3_MAX_VDEVS; j++) {
			struct net_device *ndev;

			if (!READ_ONCE(g_wdi3.vdevs[j].valid) ||
			    g_wdi3.vdevs[j].is_sta != want_sta)
				continue;
			ndev = READ_ONCE(g_wdi3.vdevs[j].ndev);
			if (!ndev || !(ndev->flags & IFF_UP))
				continue;
			if (!want_sta && !ap_fallback) {
				ap_fallback = ndev;
				ap_fallback_vid = g_wdi3.vdevs[j].vdev_id;
			}
			if (want_sta && !sta_assoc_ndev) {
				for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
					if (READ_ONCE(g_wdi3.peers[i].valid) &&
					    g_wdi3.peers[i].is_sta &&
					    g_wdi3.peers[i].vdev_id ==
						    g_wdi3.vdevs[j].vdev_id) {
						sta_assoc_ndev = ndev;
						sta_assoc_vid = g_wdi3.vdevs[j].vdev_id;
						break;
					}
				}
			}
			if (!is_multicast_ether_addr(eth->h_dest) &&
			    (ether_addr_equal(g_wdi3.vdevs[j].mac, eth->h_dest) ||
			     ether_addr_equal(ndev->dev_addr, eth->h_dest))) {
				*out_vdev_id = g_wdi3.vdevs[j].vdev_id;
				return ndev;
			}
		}
	}

	/* 4. Broadcast/multicast whose SA is NOT any associated local AP client:
	 *    when WISP STA (wlan0) is associated upstream, deliver upstream
	 *    broadcast DHCP Offer / ARP / IPv6 RA-ND to wlan0 without leaking
	 *    upstream LAN broadcasts onto local AP br-lan.
	 */
	if (is_multicast_ether_addr(eth->h_dest) && sta_assoc_ndev) {
		*out_vdev_id = sta_assoc_vid;
		return sta_assoc_ndev;
	}

	if (ap_fallback) {
		*out_vdev_id = ap_fallback_vid;
		return ap_fallback;
	}
	if (sta_assoc_ndev) {
		*out_vdev_id = sta_assoc_vid;
		return sta_assoc_ndev;
	}
	return NULL;
}

static bool u60_wdi3_has_authorized_peer_on_vdev(u8 vdev_id, const u8 *mac)
{
	int i;

	for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
		if (!READ_ONCE(g_wdi3.peers[i].valid) ||
		    g_wdi3.peers[i].is_sta)
			continue;
		if (g_wdi3.peers[i].vdev_id == vdev_id &&
		    ether_addr_equal(g_wdi3.peers[i].mac, mac))
			return true;
	}
	return false;
}

static bool u60_wdi3_is_known_ethertype(u16 proto)
{
	switch (proto) {
	case ETH_P_IP:
	case ETH_P_IPV6:
	case ETH_P_ARP:
	case ETH_P_PAE:
	case ETH_P_PREAUTH:
	case ETH_P_8021Q:
	case ETH_P_8021AD:
	case ETH_P_PPP_DISC:
	case ETH_P_PPP_SES:
		return true;
	default:
		return false;
	}
}

/*
 * Deliver an 802.3 Ethernet exception packet from WDI3 RX (src_ep == 1) on AP_LAN_RX (ep 46).
 */
bool ipa_u60_wdi3_rx_exception(struct ipa_endpoint *endpoint,
			       const void *data2, u32 length)
{
	const struct ethhdr *eth = data2;
	struct ethhdr synth_eth;
	bool l3_stripped = false;
	bool src_peer_auth = false;
	struct net_device *ndev;
	struct sk_buff *skb;
	u8 vdev_id = 0;
	u16 proto;

	if (unlikely(length < ETH_HLEN)) {
		atomic64_inc(&g_wdi3.exc_rx_drops);
		return true;
	}

	proto = ntohs(eth->h_proto);
	if (unlikely(!u60_wdi3_is_known_ethertype(proto) &&
		     length >= sizeof(struct iphdr))) {
		const struct iphdr *iph = data2;

		if (iph->version == 4 && iph->ihl >= 5 &&
		    ntohs(iph->tot_len) == length) {
			bool recovered = false;
			u32 k;

			for (k = 0; k < U60_WDI3_MAX_BI_CONNS; k++) {
				const struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[k];

				if (READ_ONCE(c->slot_used) && !c->is_ipv6 &&
				    c->v4.priv_ip == iph->saddr &&
				    is_valid_ether_addr(c->sta_mac) &&
				    is_valid_ether_addr(c->ap_mac)) {
					ether_addr_copy(synth_eth.h_dest, c->ap_mac);
					ether_addr_copy(synth_eth.h_source, c->sta_mac);
					synth_eth.h_proto = htons(ETH_P_IP);
					recovered = true;
					break;
				}
			}
			if (!recovered) {
				atomic64_inc(&g_wdi3.exc_rx_drops);
				return true;
			}
			eth = &synth_eth;
			proto = ETH_P_IP;
			l3_stripped = true;
		}
	}

	atomic_cmpxchg(&g_wdi3.first_ethertype, 0, (int)proto);
	atomic_set(&g_wdi3.last_ethertype, (int)proto);
	atomic_set(&g_wdi3.last_pkt_len, (int)(l3_stripped ? (length + ETH_HLEN) : length));

	rcu_read_lock();
	ndev = u60_wdi3_resolve_netdev_rcu(eth, proto, &vdev_id, &src_peer_auth);
	if (unlikely(!ndev)) {
		rcu_read_unlock();
		atomic64_inc(&g_wdi3.exc_rx_drops);
		return true;
	}

	skb = netdev_alloc_skb_ip_align(ndev, length + (l3_stripped ? ETH_HLEN : 0));
	if (unlikely(!skb)) {
		rcu_read_unlock();
		atomic64_inc(&g_wdi3.exc_rx_drops);
		return true;
	}

	if (unlikely(l3_stripped))
		skb_put_data(skb, &synth_eth, ETH_HLEN);
	skb_put_data(skb, data2, length);
	dev_sw_netstats_rx_add(ndev, skb->len);
	atomic64_inc(&g_wdi3.exc_rx_pkts);
	atomic64_add(skb->len, &g_wdi3.exc_rx_bytes);

	/*
	 * 802.1X EAPOL / Pre-Auth control-port delivery:
	 *  - Rewrite PAE group destination MAC to ndev->dev_addr so br-lan never floods PAE.
	 *  - Deliver directly via cfg80211_rx_control_port() when hostapd uses
	 *    NL80211_ATTR_CONTROL_PORT_OVER_NL80211, falling back to netif_receive_skb().
	 */
	if (unlikely(proto == ETH_P_PAE || proto == ETH_P_PREAUTH)) {
		skb->protocol = eth_type_trans(skb, ndev);
		skb->ip_summed = CHECKSUM_NONE;
		if (!ether_addr_equal(eth_hdr(skb)->h_dest, ndev->dev_addr))
			ether_addr_copy(eth_hdr(skb)->h_dest, ndev->dev_addr);
		if (ndev->ieee80211_ptr &&
		    READ_ONCE(ndev->ieee80211_ptr->conn_owner_nlportid) &&
		    cfg80211_rx_control_port(ndev, skb, !src_peer_auth, -1)) {
			dev_kfree_skb_any(skb);
			rcu_read_unlock();
			return true;
		}
		netif_receive_skb(skb);
		rcu_read_unlock();
		return true;
	}

	/*
	 * AP intra-BSS forwarding (matching mac80211 ieee80211_rx_8023 & QCA dp_ipa_rx_intrabss_fwd):
	 *  - Re-broadcast STA-originated multicast/broadcast back onto the BSS air.
	 *  - Hairpin STA-to-STA unicast within the same AP vdev directly to ndev TX.
	 */
	if (src_peer_auth && ndev->ieee80211_ptr &&
	    ndev->ieee80211_ptr->iftype == NL80211_IFTYPE_AP) {
		if (is_multicast_ether_addr(eth->h_dest)) {
			struct sk_buff *xmit_skb = skb_copy(skb, GFP_ATOMIC);

			if (xmit_skb) {
				xmit_skb->dev = ndev;
				xmit_skb->protocol = eth->h_proto;
				skb_reset_mac_header(xmit_skb);
				skb_set_network_header(xmit_skb, ETH_HLEN);
				dev_queue_xmit(xmit_skb);
			}
		} else if (!ether_addr_equal(eth->h_dest, eth->h_source) &&
			   !ether_addr_equal(eth->h_dest, ndev->dev_addr) &&
			   u60_wdi3_has_authorized_peer_on_vdev(vdev_id, eth->h_dest)) {
			skb->dev = ndev;
			skb->protocol = eth->h_proto;
			skb_reset_mac_header(skb);
			skb_set_network_header(skb, ETH_HLEN);
			dev_queue_xmit(skb);
			rcu_read_unlock();
			return true;
		}
	}

	skb->protocol = eth_type_trans(skb, ndev);
	skb->ip_summed = CHECKSUM_NONE;

	netif_receive_skb(skb);
	rcu_read_unlock();
	return true;
}

static int u60_wdi3_stats_show(struct seq_file *m, void *v)
{
	struct ipa *ipa;
	u64 hw_exc4_p = 0, hw_exc4_b = 0, hw_exc6_p = 0, hw_exc6_b = 0;
	u64 hw_ul4_p = 0, hw_ul4_b = 0, hw_ul6_p = 0, hw_ul6_b = 0;
	int i;

	mutex_lock(&g_wdi3.lock);
	u60_wdi3_refresh_modem_ul_routes_locked();
	ipa = g_wdi3.ipa;

	seq_printf(m, "smmu_0x421_ready: %d\n", ipa_u60_wdi3_smmu_ready());
	seq_printf(m, "smmu_mapped_pages: %lld\n",
		   (long long)atomic64_read(&g_wlan_smmu.mapped_pages));
	seq_printf(m, "smmu_map_calls: %lld\n",
		   (long long)atomic64_read(&g_wlan_smmu.map_calls));
	seq_printf(m, "smmu_unmap_calls: %lld\n",
		   (long long)atomic64_read(&g_wlan_smmu.unmap_calls));
	seq_printf(m, "smmu_map_errors: %lld\n",
		   (long long)atomic64_read(&g_wlan_smmu.map_errors));

	seq_printf(m, "ipa_ready: %d\n", g_wdi3.ipa_ready);
	seq_printf(m, "wlan_registered: %d\n", g_wdi3.wlan_registered);
	seq_printf(m, "pipes_allocated: %d\n", g_wdi3.pipes_allocated);
	seq_printf(m, "pipes_paused: %d\n", g_wdi3.pipes_paused);
	seq_printf(m, "pipes_active: %d\n", g_wdi3.pipes_active);
	seq_printf(m, "suspended: %d\n", g_wdi3.suspended);
	seq_printf(m, "fnr_stats_ready: %d\n", g_wdi3.fnr_stats_ready);
	seq_printf(m, "rx_evt_ring_id: %u\n", g_wdi3.rx_evt_ring_id);
	seq_printf(m, "tx_evt_ring_id: %u\n", g_wdi3.tx_evt_ring_id);
	seq_printf(m, "rx_scratch2: 0x%08x (qmap_id=%u)\n",
		   g_wdi3.rx_scratch2_cur, (g_wdi3.rx_scratch2_cur >> 5) & 0xffU);
	seq_printf(m, "wan_mux_id: %u\n", g_wdi3.wan_mux_id);
	seq_printf(m, "modem_v4_ul_rt_idx: %d (valid=%d rule_id=%u nat_en=%d)\n",
		   g_wdi3.modem_v4_ul_rt_idx, g_wdi3.modem_v4_ul_valid,
		   g_wdi3.modem_v4_ul_rule_id, g_wdi3.ul_v4_nat_en);
	seq_printf(m, "modem_v6_ul_rt_idx: %d (valid=%d rule_id=%u)\n",
		   g_wdi3.modem_v6_ul_rt_idx, g_wdi3.modem_v6_ul_valid,
		   g_wdi3.modem_v6_ul_rule_id);
	seq_printf(m, "ep2_hw_ptrs: v4_hash=0x%llx v4_nhash=0x%llx v6_hash=0x%llx v6_nhash=0x%llx\n",
		   (unsigned long long)g_wdi3.ep2_hw_ptrs[0],
		   (unsigned long long)g_wdi3.ep2_hw_ptrs[1],
		   (unsigned long long)g_wdi3.ep2_hw_ptrs[2],
		   (unsigned long long)g_wdi3.ep2_hw_ptrs[3]);
	seq_printf(m, "qmi_ul_0x24: notified=%d syncs=%llu last_cnt=%u last_rc=%d\n",
		   g_wdi3.qmi_ul_0x24_notified, g_wdi3.qmi_ul_0x24_syncs,
		   g_wdi3.qmi_ul_0x24_last_cnt, g_wdi3.qmi_ul_0x24_last_rc);
	seq_printf(m, "active_ul_v4_flows: %u\n", g_wdi3.active_ul_v4_cnt);
	seq_printf(m, "active_ul_v6_flows: %u\n", g_wdi3.active_ul_v6_cnt);
	seq_printf(m, "active_bi_v4_conns: %u\n", g_wdi3.active_bi_v4_cnt);
	seq_printf(m, "active_bi_v6_conns: %u\n", g_wdi3.active_bi_v6_cnt);
	seq_printf(m, "nat_hw_ready: %d (pub_ip=%pI4h active=%u ins=%llu del=%llu)\n",
		   g_wdi3.nat_hw_ready, &g_wdi3.nat_pub_ip_h,
		   g_wdi3.nat_active_entries, g_wdi3.nat_inserts, g_wdi3.nat_deletes);
	seq_printf(m, "qmi_dl_0x37: syncs=%llu last_cnt=%u last_rc=%d\n",
		   g_wdi3.qmi_dl_syncs, g_wdi3.qmi_dl_last_cnt, g_wdi3.qmi_dl_last_rc);
	seq_printf(m, "tc_setup_ft: indr=%d replace=%llu destroy=%llu stats=%llu\n",
		   g_wdi3.ft_indr_registered, g_wdi3.tc_ft_replace_calls,
		   g_wdi3.tc_ft_destroy_calls, g_wdi3.tc_ft_stats_calls);
	seq_printf(m, "flt_commits: %llu (bank=%u)\n",
		   g_wdi3.flt_commits, g_wdi3.active_bank);

	seq_printf(m, "ap_0x420_tx_xfer_iova: 0x%llx\n",
		   (unsigned long long)g_wdi3.tx_xfer_ap_map.gsi_iova);
	seq_printf(m, "ap_0x420_tx_evt_iova: 0x%llx\n",
		   (unsigned long long)g_wdi3.tx_evt_ap_map.gsi_iova);
	seq_printf(m, "ap_0x420_rx_xfer_iova: 0x%llx\n",
		   (unsigned long long)g_wdi3.rx_xfer_ap_map.gsi_iova);
	seq_printf(m, "ap_0x420_rx_evt_iova: 0x%llx\n",
		   (unsigned long long)g_wdi3.rx_evt_ap_map.gsi_iova);
	seq_printf(m, "ap_0x420_rx_evt_db_iova: 0x%llx\n",
		   (unsigned long long)g_wdi3.rx_evt_db_ap_map.gsi_iova);

	seq_printf(m, "exc_rx_pkts: %lld\n",
		   (long long)atomic64_read(&g_wdi3.exc_rx_pkts));
	seq_printf(m, "exc_rx_bytes: %lld\n",
		   (long long)atomic64_read(&g_wdi3.exc_rx_bytes));
	seq_printf(m, "exc_rx_drops: %lld\n",
		   (long long)atomic64_read(&g_wdi3.exc_rx_drops));
	seq_printf(m, "first_ethertype: 0x%04x\n",
		   (unsigned int)atomic_read(&g_wdi3.first_ethertype));
	seq_printf(m, "last_ethertype: 0x%04x\n",
		   (unsigned int)atomic_read(&g_wdi3.last_ethertype));
	seq_printf(m, "last_pkt_len: %d\n", atomic_read(&g_wdi3.last_pkt_len));

	if (g_wdi3.fnr_stats_ready && ipa && g_wdi3.pm_held && !g_wdi3.suspended) {
		u64 p, b;

		(void)u60_wdi3_read_fnr_counter(ipa, U60_CNT_UL_V4_EXC,
						&hw_exc4_p, &hw_exc4_b);
		(void)u60_wdi3_read_fnr_counter(ipa, U60_CNT_UL_V6_EXC,
						&hw_exc6_p, &hw_exc6_b);
		(void)u60_wdi3_read_fnr_counter(ipa, U60_CNT_UL_V4_OFFLOAD_OVR,
						&hw_ul4_p, &hw_ul4_b);
		(void)u60_wdi3_read_fnr_counter(ipa, U60_CNT_UL_V6_OFFLOAD_OVR,
						&hw_ul6_p, &hw_ul6_b);
		for (i = 0; i < U60_WDI3_MAX_UL_V4_FLOWS; i++) {
			if (!g_wdi3.ul_v4_flows[i].active ||
			    g_wdi3.ul_v4_flows[i].cnt_id < U60_CNT_FLOW_BASE)
				continue;
			if (u60_wdi3_read_fnr_counter(ipa, g_wdi3.ul_v4_flows[i].cnt_id,
						      &p, &b)) {
				hw_ul4_p += p;
				hw_ul4_b += b;
			}
		}
		for (i = 0; i < U60_WDI3_MAX_UL_V6_FLOWS; i++) {
			if (!g_wdi3.ul_v6_flows[i].active ||
			    g_wdi3.ul_v6_flows[i].cnt_id < U60_CNT_FLOW_BASE)
				continue;
			if (u60_wdi3_read_fnr_counter(ipa, g_wdi3.ul_v6_flows[i].cnt_id,
						      &p, &b)) {
				hw_ul6_p += p;
				hw_ul6_b += b;
			}
		}
		for (i = 0; i < (int)U60_WDI3_MAX_BI_CONNS; i++) {
			const struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[i];

			if (!c->slot_used || !c->hw_installed ||
			    c->ul_cnt_id < U60_CNT_FLOW_BASE)
				continue;
			if (u60_wdi3_read_fnr_counter(ipa, c->ul_cnt_id, &p, &b)) {
				if (c->is_ipv6) {
					hw_ul6_p += p;
					hw_ul6_b += b;
				} else {
					hw_ul4_p += p;
					hw_ul4_b += b;
				}
			}
		}
		seq_printf(m, "hw_fnr_ul_v4_offload: pkts=%llu bytes=%llu (total_pkts=%llu total_bytes=%llu)\n",
			   hw_ul4_p, hw_ul4_b,
			   hw_ul4_p + g_wdi3.cum_ul_v4_pkts,
			   hw_ul4_b + g_wdi3.cum_ul_v4_bytes);
		seq_printf(m, "hw_fnr_ul_v6_offload: pkts=%llu bytes=%llu (total_pkts=%llu total_bytes=%llu)\n",
			   hw_ul6_p, hw_ul6_b,
			   hw_ul6_p + g_wdi3.cum_ul_v6_pkts,
			   hw_ul6_b + g_wdi3.cum_ul_v6_bytes);
		p = 0;
		b = 0;
		(void)u60_wdi3_read_fnr_counter(ipa, U60_CNT_DL_V4_OFFLOAD, &p, &b);
		seq_printf(m, "hw_fnr_dl_v4_offload: pkts=%llu bytes=%llu\n", p, b);
		p = 0;
		b = 0;
		(void)u60_wdi3_read_fnr_counter(ipa, U60_CNT_DL_V6_OFFLOAD, &p, &b);
		seq_printf(m, "hw_fnr_dl_v6_offload: pkts=%llu bytes=%llu\n", p, b);
		seq_printf(m, "hw_fnr_ul_v4_exc: pkts=%llu bytes=%llu\n",
			   hw_exc4_p, hw_exc4_b);
		seq_printf(m, "hw_fnr_ul_v6_exc: pkts=%llu bytes=%llu\n",
			   hw_exc6_p, hw_exc6_b);
	}

	if (ipa && g_wdi3.pipes_active && !g_wdi3.suspended) {
		const struct reg *ch_reg = gsi_reg(&ipa->gsi, CH_C_CNTXT_0);
		const struct reg *qos_reg = gsi_reg(&ipa->gsi, CH_C_QOS);
		const struct reg *s2_reg = gsi_reg(&ipa->gsi, CH_C_SCRATCH_2);
		const struct reg *ev_reg = gsi_reg(&ipa->gsi, EV_CH_E_CNTXT_0);
		const struct reg *seq_reg = ipa_reg(ipa, ENDP_INIT_SEQ);
		const struct reg *drb_reg = ipa_reg(ipa, ENDP_INIT_DRBIP_CFG);
		const struct reg *hol_tmr_reg = ipa_reg(ipa, ENDP_INIT_HOL_BLOCK_TIMER);
		u32 ch0_off = reg_n_offset(ch_reg, U60_WDI3_CH_RX);
		u32 ch3_off = reg_n_offset(ch_reg, U60_WDI3_CH_TX);
		u32 ch0 = ioread32(ipa->gsi.virt + ch0_off);
		u32 q0 = ioread32(ipa->gsi.virt + reg_n_offset(qos_reg, U60_WDI3_CH_RX));
		u32 s20 = ioread32(ipa->gsi.virt + reg_n_offset(s2_reg, U60_WDI3_CH_RX));
		u32 ch0_rp = ioread32(ipa->gsi.virt + ch0_off + 0x10);
		u32 ch0_wp = ioread32(ipa->gsi.virt + ch0_off + 0x18);
		u32 ch3 = ioread32(ipa->gsi.virt + ch3_off);
		u32 q3 = ioread32(ipa->gsi.virt + reg_n_offset(qos_reg, U60_WDI3_CH_TX));
		u32 ch3_rp = ioread32(ipa->gsi.virt + ch3_off + 0x10);
		u32 ch3_wp = ioread32(ipa->gsi.virt + ch3_off + 0x18);
		u32 ep1_seq = ioread32(ipa->reg_virt + reg_n_offset(seq_reg, U60_WDI3_EP_RX));
		u32 ep1_drb = ioread32(ipa->reg_virt + reg_n_offset(drb_reg, U60_WDI3_EP_RX));
		u32 ep1_meta = ioread32(ipa->reg_virt + 0x101c + 0x100 * U60_WDI3_EP_RX);
		u32 ep34_hol = ioread32(ipa->reg_virt + reg_n_offset(hol_tmr_reg, U60_WDI3_EP_TX));
		u32 st_f4 = ioread32(ipa->reg_virt + U60_IPA60_STAT_FLT_V4_BASE_REG);
		u32 st_f6 = ioread32(ipa->reg_virt + U60_IPA60_STAT_FLT_V6_BASE_REG);
		u32 st_r4 = ioread32(ipa->reg_virt + U60_IPA60_STAT_RT_V4_BASE_REG);
		u32 st_r6 = ioread32(ipa->reg_virt + U60_IPA60_STAT_RT_V6_BASE_REG);

		seq_printf(m, "stat_base_regs: flt4=0x%x flt6=0x%x rt4=0x%x rt6=0x%x\n",
			   st_f4, st_f6, st_r4, st_r6);
		seq_printf(m, "gsi_ch0_cntxt0: 0x%08x (state=%u qos=0x%08x scratch2_hw=0x%08x rp=0x%08x wp=0x%08x)\n",
			   ch0, reg_decode(ch_reg, CHSTATE, ch0), q0, s20, ch0_rp, ch0_wp);
		seq_printf(m, "gsi_ch3_cntxt0: 0x%08x (state=%u qos=0x%08x rp=0x%08x wp=0x%08x)\n",
			   ch3, reg_decode(ch_reg, CHSTATE, ch3), q3, ch3_rp, ch3_wp);
		seq_printf(m, "ep1_hw_cfg: seq=0x%x drbip_cfg=0x%x meta_0x111c=0x%08x ep34_hol_tmr=0x%x\n",
			   ep1_seq, ep1_drb, ep1_meta, ep34_hol);
		if (g_wdi3.rx_evt_ring_id < ipa->gsi.evt_ring_count) {
			u32 ev_off = reg_n_offset(ev_reg, g_wdi3.rx_evt_ring_id);
			u32 ev0 = ioread32(ipa->gsi.virt + ev_off);
			u32 ev0_rp = ioread32(ipa->gsi.virt + ev_off + 0x10);
			u32 ev0_wp = ioread32(ipa->gsi.virt + ev_off + 0x18);

			seq_printf(m, "gsi_rx_ev_cntxt0: 0x%08x (state=%u intype=%u rp=0x%08x wp=0x%08x)\n",
				   ev0, reg_decode(ev_reg, EV_CHSTATE, ev0),
				   !!(ev0 & reg_bit(ev_reg, EV_INTYPE)), ev0_rp, ev0_wp);
		}
		if (g_wdi3.tx_evt_ring_id < ipa->gsi.evt_ring_count) {
			const struct reg *s0_reg = gsi_reg(&ipa->gsi, CH_C_SCRATCH_0);
			u32 s_off = reg_n_offset(s0_reg, U60_WDI3_CH_TX);
			u32 ev_off = reg_n_offset(ev_reg, g_wdi3.tx_evt_ring_id);
			u32 ev3 = ioread32(ipa->gsi.virt + ev_off);
			u32 ev3_rp = ioread32(ipa->gsi.virt + ev_off + 0x10);
			u32 ev3_wp = ioread32(ipa->gsi.virt + ev_off + 0x18);
			u32 ev3_c10 = ioread32(ipa->gsi.virt + ev_off + 0x28);
			u32 ev3_c11 = ioread32(ipa->gsi.virt + ev_off + 0x2c);

			seq_printf(m, "gsi_tx_ev_cntxt0: 0x%08x (state=%u intype=%u rp=0x%08x wp=0x%08x db_c10_11=0x%08x_%08x)\n",
				   ev3, reg_decode(ev_reg, EV_CHSTATE, ev3),
				   !!(ev3 & reg_bit(ev_reg, EV_INTYPE)), ev3_rp, ev3_wp,
				   ev3_c11, ev3_c10);
			seq_printf(m, "gsi_irq_regs: type_msk=0x%08x ieob_stts=0x%08x ieob_msk=0x%08x err_log=0x%08x ev4_c8=0x%08x ev4_scr0=0x%08x\n",
				   ioread32(ipa->gsi.virt + reg_offset(gsi_reg(&ipa->gsi, CNTXT_TYPE_IRQ_MSK))),
				   ioread32(ipa->gsi.virt + reg_offset(gsi_reg(&ipa->gsi, CNTXT_SRC_IEOB_IRQ))),
				   ioread32(ipa->gsi.virt + reg_offset(gsi_reg(&ipa->gsi, CNTXT_SRC_IEOB_IRQ_MSK))),
				   ioread32(ipa->gsi.virt + reg_offset(gsi_reg(&ipa->gsi, ERROR_LOG))),
				   ioread32(ipa->gsi.virt + ev_off + 0x20),
				   ioread32(ipa->gsi.virt + ev_off + 0x48));
			seq_printf(m, "gsi_ch3_scratch: s0=0x%08x s1=0x%08x s2=0x%08x s3=0x%08x\n",
				   ioread32(ipa->gsi.virt + s_off + 0x00),
				   ioread32(ipa->gsi.virt + s_off + 0x04),
				   ioread32(ipa->gsi.virt + s_off + 0x08),
				   ioread32(ipa->gsi.virt + s_off + 0x0c));
		}
		if (g_wdi3.wlan_registered && g_wdi3.wlan.dump_wlan_rings)
			g_wdi3.wlan.dump_wlan_rings(g_wdi3.wlan.priv, m);
	}

	for (i = 0; i < (int)g_wdi3.qmi_0x23_spec_cnt; i++) {
		const struct u60_qmi_ul_spec_record *r = &g_wdi3.qmi_0x23_specs[i];

		if (!r->valid)
			continue;
		seq_printf(m,
			   "qmi_0x23[%d]: ip=%s qmi_act=%u rt_idx=%u mux=%u rule_id=%u ack=%d meta=0x%08x/0x%08x\n",
			   i, r->is_ipv6 ? "v6" : "v4", r->qmi_action,
			   r->rt_tbl_idx, r->mux_id, r->rule_id, r->is_pure_ack,
			   r->meta_val, r->meta_mask);
	}
	for (i = 0; i < (int)g_wdi3.ep2_hw_spec_cnt; i++) {
		const struct u60_qmi_ul_spec_record *r = &g_wdi3.ep2_hw_specs[i];

		if (!r->valid)
			continue;
		seq_printf(m,
			   "ep2_hw[%d]: ip=%s qmi_act=%u rt_idx=%u mux=%u rule_id=%u ack=%d has_meta=%d meta=0x%08x/0x%08x\n",
			   i, r->is_ipv6 ? "v6" : "v4", r->qmi_action,
			   r->rt_tbl_idx, r->mux_id, r->rule_id, r->is_pure_ack,
			   r->has_meta, r->meta_val, r->meta_mask);
	}

	for (i = 0; i < U60_WDI3_MAX_UL_V4_FLOWS; i++) {
		const struct u60_ul_flow_entry *f = &g_wdi3.ul_v4_flows[i];
		u64 p = 0, b = 0;

		if (!f->active)
			continue;
		(void)u60_wdi3_read_fnr_counter(ipa, f->cnt_id, &p, &b);
		seq_printf(m,
			   "ul_v4[%d]: cookie=0x%lx proto=%u %pI4:%u -> %pI4:%u rule_id=%u cnt_id=%u pkts=%llu bytes=%llu\n",
			   i, f->spec.cookie, f->spec.ip_proto,
			   &f->spec.v4.saddr, ntohs(f->spec.sport),
			   &f->spec.v4.daddr, ntohs(f->spec.dport),
			   f->rule_id, f->cnt_id, p, b);
	}

	for (i = 0; i < U60_WDI3_MAX_UL_V6_FLOWS; i++) {
		const struct u60_ul_flow_entry *f = &g_wdi3.ul_v6_flows[i];
		u64 p = 0, b = 0;

		if (!f->active)
			continue;
		(void)u60_wdi3_read_fnr_counter(ipa, f->cnt_id, &p, &b);
		seq_printf(m,
			   "ul_v6[%d]: cookie=0x%lx proto=%u %pI6c:%u -> %pI6c:%u rule_id=%u cnt_id=%u pkts=%llu bytes=%llu\n",
			   i, f->spec.cookie, f->spec.ip_proto,
			   &f->spec.v6.saddr, ntohs(f->spec.sport),
			   &f->spec.v6.daddr, ntohs(f->spec.dport),
			   f->rule_id, f->cnt_id, p, b);
	}

	for (i = 0; i < (int)U60_AP_DL_RT_MAX_SLOTS; i++) {
		const struct u60_dl_peer_rt_slot *rs = &g_wdi3.dl_rt_slots[i];

		if (!rs->valid)
			continue;
		seq_printf(m, "dl_rt[%d]: rt_idx=%u sta=%pM bssid=%pM\n",
			   i, rs->rt_tbl_idx, rs->sta_mac, rs->ap_mac);
	}

	for (i = 0; i < (int)U60_WDI3_MAX_BI_CONNS; i++) {
		const struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[i];
		u64 p = 0, b = 0;

		if (!c->slot_used || !c->hw_installed)
			continue;
		(void)u60_wdi3_read_fnr_counter(ipa, c->ul_cnt_id, &p, &b);
		if (!c->is_ipv6) {
			seq_printf(m,
				   "bi_v4[%d]: proto=%u %pI4:%u (pub %pI4:%u) <-> %pI4:%u sta=%pM rt=%u nat=%u/%u ul_id=%u dl_id=%u cnt=%u ul_pkts=%llu ul_bytes=%llu\n",
				   i, c->ip_proto,
				   &c->v4.priv_ip, ntohs(c->priv_port),
				   &c->v4.pub_ip, ntohs(c->pub_port),
				   &c->v4.target_ip, ntohs(c->target_port),
				   c->sta_mac, c->ap_rt_idx,
				   c->nat_abs_idx, c->indx_abs_idx,
				   c->ul_rule_id, c->dl_rule_id, c->ul_cnt_id, p, b);
		} else {
			seq_printf(m,
				   "bi_v6[%d]: proto=%u %pI6c:%u <-> %pI6c:%u sta=%pM rt=%u ul_id=%u dl_id=%u cnt=%u ul_pkts=%llu ul_bytes=%llu\n",
				   i, c->ip_proto,
				   &c->v6.sta_ip, ntohs(c->priv_port),
				   &c->v6.target_ip, ntohs(c->target_port),
				   c->sta_mac, c->ap_rt_idx,
				   c->ul_rule_id, c->dl_rule_id, c->ul_cnt_id, p, b);
		}
	}

	rcu_read_lock();
	for (i = 0; i < U60_WDI3_MAX_VDEVS; i++) {
		struct net_device *ndev;

		if (!READ_ONCE(g_wdi3.vdevs[i].valid))
			continue;
		ndev = READ_ONCE(g_wdi3.vdevs[i].ndev);
		seq_printf(m, "vdev[%d]: id=%u dev=%s mac=%pM\n",
			   i, g_wdi3.vdevs[i].vdev_id,
			   ndev ? ndev->name : "null", g_wdi3.vdevs[i].mac);
	}
	for (i = 0; i < U60_WDI3_MAX_PEERS; i++) {
		if (!READ_ONCE(g_wdi3.peers[i].valid))
			continue;
		seq_printf(m, "peer[%d]: vdev=%u peer_id=%u ast_hash=0x%x mac=%pM\n",
			   i, g_wdi3.peers[i].vdev_id,
			   g_wdi3.peers[i].peer_id,
			   g_wdi3.peers[i].ast_hash,
			   g_wdi3.peers[i].mac);
	}
	rcu_read_unlock();

	mutex_unlock(&g_wdi3.lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(u60_wdi3_stats);

/*
 * Debugfs control interface (/sys/kernel/debug/ipa_wdi3_ctrl):
 *   mux <id>
 *   add4 <cookie_hex> <proto> <saddr_hex_host> <daddr_hex_host> <sport> <dport>
 *   add6 <cookie_hex> <proto> <s0> <s1> <s2> <s3> <d0> <d1> <d2> <d3> <sport> <dport>
 *   del <cookie_hex>
 *   clear
 */
static ssize_t u60_wdi3_ctrl_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	char buf[256];
	size_t len = min(count, sizeof(buf) - 1);
	unsigned long cookie;
	unsigned int proto, sport, dport, mux;
	int ret = 0;

	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';

	if (strncmp(buf, "clear", 5) == 0) {
		bool bi_changed = false;
		u32 i;

		mutex_lock(&g_wdi3.lock);
		for (i = 0; i < U60_WDI3_MAX_UL_V4_FLOWS; i++) {
			if (g_wdi3.ul_v4_flows[i].active) {
				u60_accum_and_free_flow_cnt_locked(g_wdi3.ipa,
								   g_wdi3.ul_v4_flows[i].cnt_id,
								   false);
				g_wdi3.ul_v4_flows[i].active = false;
			}
		}
		for (i = 0; i < U60_WDI3_MAX_UL_V6_FLOWS; i++) {
			if (g_wdi3.ul_v6_flows[i].active) {
				u60_accum_and_free_flow_cnt_locked(g_wdi3.ipa,
								   g_wdi3.ul_v6_flows[i].cnt_id,
								   true);
				g_wdi3.ul_v6_flows[i].active = false;
			}
		}
		for (i = 0; i < U60_WDI3_MAX_BI_CONNS; i++) {
			if (g_wdi3.bi_conns[i].slot_used) {
				if (g_wdi3.bi_conns[i].hw_installed)
					u60_wdi3_teardown_bi_conn_hw_locked(
						&g_wdi3.bi_conns[i], &bi_changed);
				memset(&g_wdi3.bi_conns[i], 0,
				       sizeof(g_wdi3.bi_conns[i]));
			}
		}
		g_wdi3.active_ul_v4_cnt = 0;
		g_wdi3.active_ul_v6_cnt = 0;
		if (g_wdi3.ipa && g_wdi3.pipes_active)
			ret = u60_wdi3_commit_ep1_filters_locked(g_wdi3.ipa);
		if (bi_changed)
			schedule_work(&g_wdi3.qmi_dl_work);
		mutex_unlock(&g_wdi3.lock);
		if (bi_changed)
			flush_work(&g_wdi3.qmi_dl_work);
		return ret ? ret : (ssize_t)count;
	}

	if (strncmp(buf, "nat_init", 8) == 0) {
		u32 pub_h = 0;

		if (sscanf(buf + 8, "%x", &pub_h) != 1 || !pub_h)
			pub_h = u60_wdi3_get_wan_ipv4_host();
		if (!pub_h)
			return -EADDRNOTAVAIL;
		mutex_lock(&g_wdi3.lock);
		if (!g_wdi3.ipa || !g_wdi3.pm_held)
			ret = -ENODEV;
		else
			ret = u60_wdi3_ensure_nat_init_locked(g_wdi3.ipa, pub_h);
		mutex_unlock(&g_wdi3.lock);
		return ret ? ret : (ssize_t)count;
	}

	if (strncmp(buf, "add_bi4 ", 8) == 0) {
		u32 priv_h, pub_h, trgt_h, pport, pub_p, tport;
		unsigned int m[6];
		u8 smac[ETH_ALEN];
		int idx = -1, k;

		if (sscanf(buf + 8, "%lx %u %x %u %x %u %x %u %x:%x:%x:%x:%x:%x",
			   &cookie, &proto, &priv_h, &pport, &pub_h, &pub_p,
			   &trgt_h, &tport, &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 14)
			return -EINVAL;
		for (k = 0; k < 6; k++)
			smac[k] = (u8)m[k];

		(void)u60_wdi3_sync_wan_ul_qmi_notif();

		mutex_lock(&g_wdi3.lock);
		for (k = 0; k < (int)U60_WDI3_MAX_BI_CONNS; k++) {
			if (!g_wdi3.bi_conns[k].slot_used) {
				idx = k;
				break;
			}
		}
		if (idx < 0) {
			mutex_unlock(&g_wdi3.lock);
			return -ENOSPC;
		}
		{
			struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[idx];

			memset(c, 0, sizeof(*c));
			c->slot_used = true;
			c->ul_seen = true;
			c->dl_seen = true;
			c->ul_cookie = cookie;
			c->dl_cookie = cookie ^ 1UL;
			c->is_ipv6 = false;
			c->ip_proto = (u8)proto;
			ether_addr_copy(c->sta_mac, smac);
			c->v4.priv_ip = htonl(priv_h);
			c->priv_port = htons((u16)pport);
			c->v4.pub_ip = htonl(pub_h ? pub_h : u60_wdi3_get_wan_ipv4_host());
			c->pub_port = htons((u16)pub_p);
			c->v4.target_ip = htonl(trgt_h);
			c->target_port = htons((u16)tport);
			ret = u60_wdi3_install_bi_conn_hw_locked(c, (u32)idx);
			if (ret)
				c->slot_used = false;
		}
		mutex_unlock(&g_wdi3.lock);
		if (!ret)
			flush_work(&g_wdi3.qmi_dl_work);
		return ret ? ret : (ssize_t)count;
	}

	if (strncmp(buf, "add_bi6 ", 8) == 0) {
		u32 s0, s1, s2, s3, d0, d1, d2, d3, pport, tport;
		unsigned int m[6];
		u8 smac[ETH_ALEN];
		int idx = -1, k;

		if (sscanf(buf + 8,
			   "%lx %u %x %x %x %x %u %x %x %x %x %u %x:%x:%x:%x:%x:%x",
			   &cookie, &proto, &s0, &s1, &s2, &s3, &pport,
			   &d0, &d1, &d2, &d3, &tport,
			   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 18)
			return -EINVAL;
		for (k = 0; k < 6; k++)
			smac[k] = (u8)m[k];

		(void)u60_wdi3_sync_wan_ul_qmi_notif();

		mutex_lock(&g_wdi3.lock);
		for (k = 0; k < (int)U60_WDI3_MAX_BI_CONNS; k++) {
			if (!g_wdi3.bi_conns[k].slot_used) {
				idx = k;
				break;
			}
		}
		if (idx < 0) {
			mutex_unlock(&g_wdi3.lock);
			return -ENOSPC;
		}
		{
			struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[idx];

			memset(c, 0, sizeof(*c));
			c->slot_used = true;
			c->ul_seen = true;
			c->dl_seen = true;
			c->ul_cookie = cookie;
			c->dl_cookie = cookie ^ 1UL;
			c->is_ipv6 = true;
			c->ip_proto = (u8)proto;
			ether_addr_copy(c->sta_mac, smac);
			c->v6.sta_ip.s6_addr32[0] = htonl(s0);
			c->v6.sta_ip.s6_addr32[1] = htonl(s1);
			c->v6.sta_ip.s6_addr32[2] = htonl(s2);
			c->v6.sta_ip.s6_addr32[3] = htonl(s3);
			c->priv_port = htons((u16)pport);
			c->v6.target_ip.s6_addr32[0] = htonl(d0);
			c->v6.target_ip.s6_addr32[1] = htonl(d1);
			c->v6.target_ip.s6_addr32[2] = htonl(d2);
			c->v6.target_ip.s6_addr32[3] = htonl(d3);
			c->target_port = htons((u16)tport);
			ret = u60_wdi3_install_bi_conn_hw_locked(c, (u32)idx);
			if (ret)
				c->slot_used = false;
		}
		mutex_unlock(&g_wdi3.lock);
		if (!ret)
			flush_work(&g_wdi3.qmi_dl_work);
		return ret ? ret : (ssize_t)count;
	}

	if (sscanf(buf, "mux %u", &mux) == 1 && mux <= 255) {
		mutex_lock(&g_wdi3.lock);
		g_wdi3.wan_mux_id = (u8)mux;
		g_wdi3.qmi_ul_0x24_notified = false;
		g_wdi3.qmi_ul_0x24_sig = 0;
		u60_wdi3_update_rx_qmap_id_locked();
		u60_wdi3_refresh_modem_ul_routes_locked();
		if (g_wdi3.ipa && g_wdi3.pipes_active)
			schedule_work(&g_wdi3.qmi_dl_work);
		mutex_unlock(&g_wdi3.lock);
		return (ssize_t)count;
	}

	if (sscanf(buf, "del %lx", &cookie) == 1) {
		bool bi_found = false, need_commit = false;
		u32 k;

		mutex_lock(&g_wdi3.lock);
		for (k = 0; k < U60_WDI3_MAX_BI_CONNS; k++) {
			struct u60_bi_conn_entry *c = &g_wdi3.bi_conns[k];

			if (!c->slot_used)
				continue;
			if ((c->ul_seen && c->ul_cookie == cookie) ||
			    (c->dl_seen && c->dl_cookie == cookie)) {
				if (c->hw_installed)
					u60_wdi3_teardown_bi_conn_hw_locked(c, &need_commit);
				c->slot_used = false;
				bi_found = true;
			}
		}
		if (need_commit && g_wdi3.ipa && g_wdi3.pipes_active) {
			ret = u60_wdi3_commit_ep1_filters_locked(g_wdi3.ipa);
			schedule_work(&g_wdi3.qmi_dl_work);
		}
		mutex_unlock(&g_wdi3.lock);
		if (bi_found) {
			flush_work(&g_wdi3.qmi_dl_work);
			return ret ? ret : (ssize_t)count;
		}
		ret = ipa_u60_wdi3_ul_flow_destroy(cookie);
		return ret ? ret : (ssize_t)count;
	}

	if (strncmp(buf, "add4 ", 5) == 0) {
		struct ipa_u60_ul_flow_spec spec = {};
		u32 s4, d4;

		if (sscanf(buf + 5, "%lx %u %x %x %u %u",
			   &cookie, &proto, &s4, &d4, &sport, &dport) != 6)
			return -EINVAL;
		spec.cookie = cookie;
		spec.is_ipv6 = false;
		spec.ip_proto = (u8)proto;
		spec.v4.saddr = htonl(s4);
		spec.v4.daddr = htonl(d4);
		spec.sport = htons((u16)sport);
		spec.dport = htons((u16)dport);
		ret = ipa_u60_wdi3_ul_flow_replace(&spec, false);
		return ret ? ret : (ssize_t)count;
	}

	if (strncmp(buf, "add6 ", 5) == 0) {
		struct ipa_u60_ul_flow_spec spec = {};
		u32 s0, s1, s2, s3, d0, d1, d2, d3;

		if (sscanf(buf + 5, "%lx %u %x %x %x %x %x %x %x %x %u %u",
			   &cookie, &proto, &s0, &s1, &s2, &s3,
			   &d0, &d1, &d2, &d3, &sport, &dport) != 12)
			return -EINVAL;
		spec.cookie = cookie;
		spec.is_ipv6 = true;
		spec.ip_proto = (u8)proto;
		spec.v6.saddr.s6_addr32[0] = htonl(s0);
		spec.v6.saddr.s6_addr32[1] = htonl(s1);
		spec.v6.saddr.s6_addr32[2] = htonl(s2);
		spec.v6.saddr.s6_addr32[3] = htonl(s3);
		spec.v6.daddr.s6_addr32[0] = htonl(d0);
		spec.v6.daddr.s6_addr32[1] = htonl(d1);
		spec.v6.daddr.s6_addr32[2] = htonl(d2);
		spec.v6.daddr.s6_addr32[3] = htonl(d3);
		spec.sport = htons((u16)sport);
		spec.dport = htons((u16)dport);
		ret = ipa_u60_wdi3_ul_flow_replace(&spec, false);
		return ret ? ret : (ssize_t)count;
	}

	return -EINVAL;
}

static const struct file_operations u60_wdi3_ctrl_fops = {
	.owner	= THIS_MODULE,
	.write	= u60_wdi3_ctrl_write,
	.llseek	= noop_llseek,
};

static int u60_wdi3_pm_notify(struct notifier_block *nb,
			      unsigned long mode, void *_unused)
{
	switch (mode) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		mutex_lock(&g_wdi3.lock);
		g_wdi3.pm_suspending = true;
		u60_wdi3_pause_locked();
		mutex_unlock(&g_wdi3.lock);
		if (READ_ONCE(g_wdi3.ipa_ready)) {
			cancel_delayed_work_sync(&g_wdi3.qmi_ul_retry_work);
			flush_work(&g_wdi3.peer_purge_work);
			flush_work(&g_wdi3.qmi_dl_work);
		}
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		mutex_lock(&g_wdi3.lock);
		g_wdi3.pm_suspending = false;
		(void)u60_wdi3_resume_locked();
		mutex_unlock(&g_wdi3.lock);
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

void ipa_u60_wdi3_on_ipa_ready(struct ipa *ipa)
{
	INIT_WORK(&g_wdi3.peer_purge_work, u60_wdi3_peer_purge_work_fn);
	INIT_WORK(&g_wdi3.qmi_dl_work, u60_wdi3_qmi_dl_work_fn);
	INIT_DELAYED_WORK(&g_wdi3.qmi_ul_retry_work, u60_wdi3_qmi_ul_retry_work_fn);

	mutex_lock(&g_wdi3.lock);
	g_wdi3.ipa = ipa;
	g_wdi3.ipa_ready = true;
	/* XBL pre-loads IPA uC (qcom,gsi-loader = "skip"), so enable ipa_pc retention explicitly */
	ipa_power_retention(ipa, true);
	if (!g_wdi3.pm_nb_registered) {
		g_wdi3.pm_nb.notifier_call = u60_wdi3_pm_notify;
		if (!register_pm_notifier(&g_wdi3.pm_nb))
			g_wdi3.pm_nb_registered = true;
	}
	if (!g_wdi3.ft_indr_registered) {
		if (!flow_indr_dev_register(u60_wdi3_flow_indr_cb, &g_wdi3))
			g_wdi3.ft_indr_registered = true;
	}
	if (!g_wdi3.dbg_stats_file)
		g_wdi3.dbg_stats_file = debugfs_create_file("ipa_wdi3_stats", 0444,
							    NULL, NULL,
							    &u60_wdi3_stats_fops);
	if (!g_wdi3.dbg_ctrl_file)
		g_wdi3.dbg_ctrl_file = debugfs_create_file("ipa_wdi3_ctrl", 0200,
							   NULL, NULL,
							   &u60_wdi3_ctrl_fops);
	(void)u60_wdi3_try_activate_locked();
	mutex_unlock(&g_wdi3.lock);
}

void ipa_u60_wdi3_on_ipa_teardown(struct ipa *ipa)
{
	if (READ_ONCE(g_wdi3.pm_nb_registered)) {
		unregister_pm_notifier(&g_wdi3.pm_nb);
		WRITE_ONCE(g_wdi3.pm_nb_registered, false);
	}
	if (READ_ONCE(g_wdi3.ft_indr_registered)) {
		flow_indr_dev_unregister(u60_wdi3_flow_indr_cb, &g_wdi3, NULL);
		WRITE_ONCE(g_wdi3.ft_indr_registered, false);
	}
	cancel_delayed_work_sync(&g_wdi3.qmi_ul_retry_work);
	cancel_work_sync(&g_wdi3.peer_purge_work);
	cancel_work_sync(&g_wdi3.qmi_dl_work);

	mutex_lock(&g_wdi3.lock);
	u60_wdi3_deactivate_locked();
	if (g_wdi3.nat_virt && ipa) {
		dma_free_coherent(ipa->dev, U60_NAT_DMA_BYTES,
				  g_wdi3.nat_virt, g_wdi3.nat_dma);
		g_wdi3.nat_virt = NULL;
		g_wdi3.nat_dma = 0;
	}
	g_wdi3.nat_hw_ready = false;
	g_wdi3.nat_pub_ip_h = 0;
	g_wdi3.nat_active_entries = 0;
	memset(g_wdi3.dl_rt_slots, 0, sizeof(g_wdi3.dl_rt_slots));
	memset(g_wdi3.bi_conns, 0, sizeof(g_wdi3.bi_conns));
	g_wdi3.active_bi_v4_cnt = 0;
	g_wdi3.active_bi_v6_cnt = 0;
	if (g_wdi3.rule_virt && ipa) {
		dma_free_coherent(ipa->dev, U60_WDI3_RULE_DMA_BYTES,
				  g_wdi3.rule_virt, g_wdi3.rule_dma);
		g_wdi3.rule_virt = NULL;
		g_wdi3.rule_dma = 0;
	}
	g_wdi3.fnr_stats_ready = false;
	g_wdi3.ipa_ready = false;
	g_wdi3.ipa = NULL;
	debugfs_remove(g_wdi3.dbg_ctrl_file);
	g_wdi3.dbg_ctrl_file = NULL;
	debugfs_remove(g_wdi3.dbg_stats_file);
	g_wdi3.dbg_stats_file = NULL;
	mutex_unlock(&g_wdi3.lock);
}

void ipa_u60_wdi3_suspend(struct ipa *ipa)
{
	if (!READ_ONCE(g_wdi3.pipes_active) || READ_ONCE(g_wdi3.suspended))
		return;

	WRITE_ONCE(g_wdi3.suspended, true);
	(void)gsi_u60_wdi3_channel_stop(&ipa->gsi, U60_WDI3_CH_RX);
	(void)gsi_u60_wdi3_channel_stop(&ipa->gsi, U60_WDI3_CH_TX);
}

void ipa_u60_wdi3_resume(struct ipa *ipa)
{
	if (!READ_ONCE(g_wdi3.pipes_active) || !READ_ONCE(g_wdi3.suspended))
		return;

	(void)gsi_u60_wdi3_channel_start(&ipa->gsi, U60_WDI3_CH_TX);
	(void)gsi_u60_wdi3_channel_start(&ipa->gsi, U60_WDI3_CH_RX);
	WRITE_ONCE(g_wdi3.suspended, false);
}
