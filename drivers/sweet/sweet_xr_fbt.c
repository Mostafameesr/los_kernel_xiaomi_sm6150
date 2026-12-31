// SPDX-License-Identifier: GPL-2.0
/*
 * sweet_xr_fbt - /dev/xr_fbt userspace ABI for sweet (Redmi Note 10 Pro)
 *
 * The vendor system image (libxqos.so, v2 QoS) opens /dev/xr_fbt and issues
 * a small set of ioctls.  The stock 4.14 sweet kernel does not ship the
 * Xiaomi perf_actuator/xr_fbt driver, so every open() fails and the whole
 * QoS stack stays disabled.
 *
 * This module implements the exact ioctl ABI observed in libxqos.so and
 * keeps a small per-tid state table.  It is intentionally self-contained:
 * it only imports core kernel symbols (misc_register, copy_from_user, ...)
 * so it can be built as a loadable module against the running kernel.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/types.h>

#define XR_FBT_NAME	"xr_fbt"

/* ioctl numbers used verbatim by libxqos.so */
#define XR_IOC_SET_TASK_RTG	_IOW('x', 0x02, u64)	/* 0x40087802 {tid, rtg/schedType} */
#define XR_IOC_SET_TID_QOS_LVL	_IOW('x', 0x07, u64)	/* 0x40087807 {qosMask, tid} */
#define XR_IOC_GET_PID_QOS	_IOWR('x', 0x08, u64)	/* 0xc0087808 {result, tid} */
#define XR_IOC_GET_TID_QOS	_IOWR('x', 0x09, u64)	/* 0xc0087809 {result, tid} */
#define XR_IOC_ASYNC_BINDER	_IOW('x', 0x0b, u64)	/* 0x4008780b {one, tid} */
#define XR_IOC_SET_TID_QOS	_IOW('x', 0x1b, u64)	/* 0x4008781b {qos, tid} */

#define XR_MAX_TIDS		1024
#define XR_QOS_V1_GET_PID	0xc008781c
#define XR_QOS_V1_GET_TID	0xc008781d

struct xr_tid_state {
	u32 tid;
	u32 qos;
	u32 level;
	u32 rtg;
	u32 async_binder;
	bool used;
};

static DEFINE_SPINLOCK(xr_lock);
static struct xr_tid_state xr_table[XR_MAX_TIDS];
static unsigned int xr_evict_next;

struct xr_pair {
	u32 a;
	u32 b;
};

static struct xr_tid_state *xr_lookup(u32 tid, bool alloc)
{
	struct xr_tid_state *st;
	int i;

	for (i = 0; i < XR_MAX_TIDS; i++) {
		if (xr_table[i].used && xr_table[i].tid == tid)
			return &xr_table[i];
	}
	if (!alloc)
		return NULL;
	for (i = 0; i < XR_MAX_TIDS; i++) {
		if (!xr_table[i].used) {
			st = &xr_table[i];
			memset(st, 0, sizeof(*st));
			st->used = true;
			st->tid = tid;
			return st;
		}
	}
	/* Table full: recycle entries round-robin so callers never fail. */
	st = &xr_table[xr_evict_next++ % XR_MAX_TIDS];
	memset(st, 0, sizeof(*st));
	st->used = true;
	st->tid = tid;
	return st;
}

static long xr_fbt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct xr_pair p;
	struct xr_tid_state *st;
	unsigned long flags;

	switch (cmd) {
	case XR_IOC_GET_PID_QOS:
	case XR_IOC_GET_TID_QOS:
	case XR_QOS_V1_GET_PID:
	case XR_QOS_V1_GET_TID:
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		spin_lock_irqsave(&xr_lock, flags);
		st = xr_lookup(p.b, false);
		p.a = st ? (st->qos ? st->qos : st->level) : 0;
		spin_unlock_irqrestore(&xr_lock, flags);
		if (copy_to_user((void __user *)arg, &p, sizeof(p)))
			return -EFAULT;
		return 0;

	case XR_IOC_SET_TASK_RTG:	/* {tid, rtg} */
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		spin_lock_irqsave(&xr_lock, flags);
		st = xr_lookup(p.a, true);
		if (st)
			st->rtg = p.b;
		spin_unlock_irqrestore(&xr_lock, flags);
		return 0;

	case XR_IOC_SET_TID_QOS:	/* {qos, tid} */
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		spin_lock_irqsave(&xr_lock, flags);
		st = xr_lookup(p.b, true);
		if (st)
			st->qos = p.a;
		spin_unlock_irqrestore(&xr_lock, flags);
		return 0;

	case XR_IOC_SET_TID_QOS_LVL:	/* {qosMask, tid} */
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		spin_lock_irqsave(&xr_lock, flags);
		st = xr_lookup(p.b, true);
		if (st)
			st->level = p.a;
		spin_unlock_irqrestore(&xr_lock, flags);
		return 0;

	case XR_IOC_ASYNC_BINDER:	/* {one, tid} */
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		spin_lock_irqsave(&xr_lock, flags);
		st = xr_lookup(p.b, true);
		if (st)
			st->async_binder = p.a;
		spin_unlock_irqrestore(&xr_lock, flags);
		return 0;

	default:
		return -ENOTTY;
	}
}

#ifdef CONFIG_COMPAT
static long xr_fbt_compat_ioctl(struct file *file, unsigned int cmd,
				unsigned long arg)
{
	return xr_fbt_ioctl(file, cmd, arg);
}
#endif

static int xr_fbt_open(struct inode *inode, struct file *file)
{
	return 0;
}

static int xr_fbt_release(struct inode *inode, struct file *file)
{
	return 0;
}

static const struct file_operations xr_fbt_fops = {
	.owner		= THIS_MODULE,
	.open		= xr_fbt_open,
	.release	= xr_fbt_release,
	.unlocked_ioctl	= xr_fbt_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= xr_fbt_compat_ioctl,
#endif
	.llseek		= noop_llseek,
};

static struct miscdevice xr_fbt_dev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= XR_FBT_NAME,
	.fops	= &xr_fbt_fops,
	.mode	= 0666,
};

/*
 * QoS v1 userspace (ro.vendor.qos.v1.enable=true) opens
 * /dev/xr_perf_actuator instead of /dev/xr_fbt with the same ioctl layout.
 */
static struct miscdevice xr_perf_dev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "xr_perf_actuator",
	.fops	= &xr_fbt_fops,
	.mode	= 0666,
};

static int __init xr_fbt_init(void)
{
	int ret;

	ret = misc_register(&xr_fbt_dev);
	if (ret) {
		pr_err("sweet_xr_fbt: misc_register(xr_fbt) failed: %d\n", ret);
		return ret;
	}
	ret = misc_register(&xr_perf_dev);
	if (ret) {
		pr_err("sweet_xr_fbt: misc_register(xr_perf_actuator) failed: %d\n",
		       ret);
		misc_deregister(&xr_fbt_dev);
		return ret;
	}
	pr_info("sweet_xr_fbt: registered /dev/%s (minor %d) and /dev/xr_perf_actuator (minor %d)\n",
		XR_FBT_NAME, xr_fbt_dev.minor, xr_perf_dev.minor);
	return 0;
}

static void __exit xr_fbt_exit(void)
{
	misc_deregister(&xr_perf_dev);
	misc_deregister(&xr_fbt_dev);
	pr_info("sweet_xr_fbt: unregistered\n");
}

module_init(xr_fbt_init);
module_exit(xr_fbt_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Legacy /dev/xr_fbt ioctl shim for sweet QoS userspace");
MODULE_AUTHOR("sweet kernel-fix");
