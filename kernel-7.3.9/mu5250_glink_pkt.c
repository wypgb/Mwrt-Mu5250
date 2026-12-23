// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SDX75 G-Link RPMSG Packet Character Device Driver
 * for U60 Pro (MU5250)
 *
 * Exposes standard /dev/{at_mdm0,at_mdm1,at_mdm2,smd7,smd11,smd21,smd22,
 * smdcntl0,smdcntl1,smdcntl8} character devices over mainline rpmsg channels
 * matching the factory SDX75 qcom,glinkpkt ABI.
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/rpmsg.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/termios.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define GLINK_PKT_MAX_FRAME	16384

struct mu5250_gpkt_map {
	const char *ch_name;
	const char *dev_name;
};

static const struct mu5250_gpkt_map gpkt_maps[] = {
	{ "DS",          "at_mdm0"  },
	{ "DATA5_CNTL",  "smdcntl0" },
	{ "DATA6_CNTL",  "smdcntl1" },
	{ "DATA40_CNTL", "smdcntl8" },
	{ "DATA1",       "smd7"     },
	{ "DATA11",      "smd11"    },
	{ "DATA21",      "smd21"    },
	{ "DATA22",      "smd22"    },
	{ "DATA2",       "at_mdm1"  },
	{ "DATA3",       "at_mdm2"  },
};

#define NUM_GPKT_PORTS	ARRAY_SIZE(gpkt_maps)

struct mu5250_gpkt_port {
	const char		*ch_name;
	const char		*dev_name;
	int			minor;
	struct cdev		cdev;
	struct device		*dev;

	struct mutex		tx_lock;
	struct rpmsg_device	*rpdev;
	bool			online;

	spinlock_t		rx_lock;
	struct sk_buff_head	rx_queue;
	wait_queue_head_t	readq;
	u32			tiocm;
};

static dev_t gpkt_devt;
static struct class *gpkt_class;
static struct mu5250_gpkt_port gpkt_ports[NUM_GPKT_PORTS];

static int gpkt_open(struct inode *inode, struct file *filp)
{
	unsigned int minor = iminor(inode);

	if (minor >= NUM_GPKT_PORTS)
		return -ENODEV;

	filp->private_data = &gpkt_ports[minor];
	return nonseekable_open(inode, filp);
}

static int gpkt_release(struct inode *inode, struct file *filp)
{
	filp->private_data = NULL;
	return 0;
}

static ssize_t gpkt_read(struct file *filp, char __user *buf,
			 size_t count, loff_t *ppos)
{
	struct mu5250_gpkt_port *port = filp->private_data;
	struct sk_buff *skb;
	unsigned long flags;
	size_t copy_len;
	int ret;

	if (!port || !count)
		return 0;

	for (;;) {
		spin_lock_irqsave(&port->rx_lock, flags);
		skb = skb_dequeue(&port->rx_queue);
		spin_unlock_irqrestore(&port->rx_lock, flags);
		if (skb)
			break;

		if (!port->online && (filp->f_flags & O_NONBLOCK))
			return -EAGAIN;
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(port->readq,
					       !skb_queue_empty(&port->rx_queue));
		if (ret)
			return ret;
	}

	copy_len = min_t(size_t, count, skb->len);
	if (copy_to_user(buf, skb->data, copy_len)) {
		kfree_skb(skb);
		return -EFAULT;
	}

	if (skb->len > copy_len) {
		skb_pull(skb, copy_len);
		spin_lock_irqsave(&port->rx_lock, flags);
		skb_queue_head(&port->rx_queue, skb);
		spin_unlock_irqrestore(&port->rx_lock, flags);
		wake_up_interruptible(&port->readq);
	} else {
		kfree_skb(skb);
	}

	return copy_len;
}

static ssize_t gpkt_write(struct file *filp, const char __user *buf,
			  size_t count, loff_t *ppos)
{
	struct mu5250_gpkt_port *port = filp->private_data;
	void *kbuf;
	int ret;

	if (!port)
		return -ENODEV;
	if (!count || count > GLINK_PKT_MAX_FRAME)
		return -EINVAL;

	if (!(filp->f_flags & O_NONBLOCK)) {
		ret = wait_event_interruptible_timeout(port->readq,
						       port->online,
						       msecs_to_jiffies(5000));
		if (ret < 0)
			return ret;
	}

	kbuf = memdup_user(buf, count);
	if (IS_ERR(kbuf))
		return PTR_ERR(kbuf);

	mutex_lock(&port->tx_lock);
	if (!port->online || !port->rpdev || !port->rpdev->ept) {
		ret = -ENETRESET;
	} else if (filp->f_flags & O_NONBLOCK) {
		ret = rpmsg_trysend(port->rpdev->ept, kbuf, count);
	} else {
		ret = rpmsg_send(port->rpdev->ept, kbuf, count);
	}
	mutex_unlock(&port->tx_lock);

	kfree(kbuf);
	return ret < 0 ? ret : (ssize_t)count;
}

static __poll_t gpkt_poll(struct file *filp, poll_table *wait)
{
	struct mu5250_gpkt_port *port = filp->private_data;
	unsigned long flags;
	__poll_t mask = 0;

	if (!port)
		return EPOLLERR;

	poll_wait(filp, &port->readq, wait);

	spin_lock_irqsave(&port->rx_lock, flags);
	if (!skb_queue_empty(&port->rx_queue))
		mask |= EPOLLIN | EPOLLRDNORM;
	spin_unlock_irqrestore(&port->rx_lock, flags);

	if (port->online)
		mask |= EPOLLOUT | EPOLLWRNORM;

	return mask;
}

static long gpkt_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct mu5250_gpkt_port *port = filp->private_data;
	u32 val;

	if (!port)
		return -ENODEV;

	switch (cmd) {
	case TIOCMGET:
		val = port->tiocm;
		return put_user(val, (u32 __user *)arg);
	case TIOCMSET:
		if (get_user(val, (u32 __user *)arg))
			return -EFAULT;
		port->tiocm = val;
		return 0;
	case TIOCMBIS:
		if (get_user(val, (u32 __user *)arg))
			return -EFAULT;
		port->tiocm |= val;
		return 0;
	case TIOCMBIC:
		if (get_user(val, (u32 __user *)arg))
			return -EFAULT;
		port->tiocm &= ~val;
		return 0;
	default:
		return -ENOIOCTLCMD;
	}
}

static const struct file_operations gpkt_fops = {
	.owner		= THIS_MODULE,
	.open		= gpkt_open,
	.release	= gpkt_release,
	.read		= gpkt_read,
	.write		= gpkt_write,
	.poll		= gpkt_poll,
	.unlocked_ioctl	= gpkt_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static struct mu5250_gpkt_port *gpkt_find_port(const char *ch_name)
{
	int i;

	for (i = 0; i < NUM_GPKT_PORTS; i++) {
		if (!strcmp(gpkt_ports[i].ch_name, ch_name))
			return &gpkt_ports[i];
	}
	return NULL;
}

static int gpkt_rpmsg_cb(struct rpmsg_device *rpdev, void *data,
			 int len, void *priv, u32 src)
{
	struct mu5250_gpkt_port *port = dev_get_drvdata(&rpdev->dev);
	struct sk_buff *skb;
	unsigned long flags;

	if (!port || len <= 0)
		return 0;

	skb = alloc_skb(len, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	skb_put_data(skb, data, len);

	spin_lock_irqsave(&port->rx_lock, flags);
	if (skb_queue_len(&port->rx_queue) > 256) {
		struct sk_buff *old = skb_dequeue(&port->rx_queue);
		kfree_skb(old);
	}
	skb_queue_tail(&port->rx_queue, skb);
	spin_unlock_irqrestore(&port->rx_lock, flags);

	wake_up_interruptible(&port->readq);
	return 0;
}

static int gpkt_rpmsg_probe(struct rpmsg_device *rpdev)
{
	struct mu5250_gpkt_port *port = gpkt_find_port(rpdev->id.name);

	if (!port)
		return -ENODEV;

	dev_set_drvdata(&rpdev->dev, port);

	mutex_lock(&port->tx_lock);
	port->rpdev = rpdev;
	port->online = true;
	port->tiocm = TIOCM_DTR | TIOCM_RTS | TIOCM_CTS | TIOCM_DSR | TIOCM_CD;
	mutex_unlock(&port->tx_lock);

	wake_up_interruptible_all(&port->readq);
	return 0;
}

static void gpkt_rpmsg_remove(struct rpmsg_device *rpdev)
{
	struct mu5250_gpkt_port *port = dev_get_drvdata(&rpdev->dev);
	struct sk_buff *skb;
	unsigned long flags;

	if (!port)
		return;

	mutex_lock(&port->tx_lock);
	port->online = false;
	port->rpdev = NULL;
	mutex_unlock(&port->tx_lock);

	spin_lock_irqsave(&port->rx_lock, flags);
	while ((skb = skb_dequeue(&port->rx_queue)) != NULL)
		kfree_skb(skb);
	spin_unlock_irqrestore(&port->rx_lock, flags);

	wake_up_interruptible_all(&port->readq);
}

static const struct rpmsg_device_id gpkt_rpmsg_id_table[] = {
	{ .name = "DS"          },
	{ .name = "DATA5_CNTL"  },
	{ .name = "DATA6_CNTL"  },
	{ .name = "DATA40_CNTL" },
	{ .name = "DATA1"       },
	{ .name = "DATA11"      },
	{ .name = "DATA21"      },
	{ .name = "DATA22"      },
	{ .name = "DATA2"       },
	{ .name = "DATA3"       },
	{ }
};
MODULE_DEVICE_TABLE(rpmsg, gpkt_rpmsg_id_table);

static struct rpmsg_driver gpkt_rpmsg_driver = {
	.drv = {
		.name = "mu5250_glink_pkt",
	},
	.id_table	= gpkt_rpmsg_id_table,
	.probe		= gpkt_rpmsg_probe,
	.remove		= gpkt_rpmsg_remove,
	.callback	= gpkt_rpmsg_cb,
};

static int __init mu5250_gpkt_init(void)
{
	int i, ret;

	ret = alloc_chrdev_region(&gpkt_devt, 0, NUM_GPKT_PORTS, "glinkpkt");
	if (ret < 0)
		return ret;

	gpkt_class = class_create("glinkpkt");
	if (IS_ERR(gpkt_class)) {
		ret = PTR_ERR(gpkt_class);
		unregister_chrdev_region(gpkt_devt, NUM_GPKT_PORTS);
		return ret;
	}

	for (i = 0; i < NUM_GPKT_PORTS; i++) {
		struct mu5250_gpkt_port *p = &gpkt_ports[i];

		p->ch_name = gpkt_maps[i].ch_name;
		p->dev_name = gpkt_maps[i].dev_name;
		p->minor = i;
		p->tiocm = TIOCM_DTR | TIOCM_RTS | TIOCM_CTS | TIOCM_DSR | TIOCM_CD;
		mutex_init(&p->tx_lock);
		spin_lock_init(&p->rx_lock);
		skb_queue_head_init(&p->rx_queue);
		init_waitqueue_head(&p->readq);

		cdev_init(&p->cdev, &gpkt_fops);
		p->cdev.owner = THIS_MODULE;
		ret = cdev_add(&p->cdev, MKDEV(MAJOR(gpkt_devt), i), 1);
		if (ret)
			continue;

		p->dev = device_create(gpkt_class, NULL,
				       MKDEV(MAJOR(gpkt_devt), i), p,
				       "%s", p->dev_name);
	}

	return register_rpmsg_driver(&gpkt_rpmsg_driver);
}
device_initcall(mu5250_gpkt_init);

MODULE_DESCRIPTION("Qualcomm SDX75 G-Link Packet Character Driver for MU5250");
MODULE_LICENSE("GPL");
