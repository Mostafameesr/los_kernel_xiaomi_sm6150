// SPDX-License-Identifier: GPL-2.0
/*
 * sweet_iorap - minimal /dev/iorap_dev + /proc/iorap_node/collect for sweet
 *
 * iorapd (from the Xiaomi launch_boost userspace) exits immediately when
 * open("/dev/iorap_dev") fails, which makes init respawn it every few
 * seconds.  It then reads the driver version from /proc/iorap_node/collect
 * (format "iorap version: %u.%u.%u") and falls back to LB_GET_VERSION.
 *
 * This module provides the device node, the proc version file, and the two
 * preread ioctls in a safe way: LB_GET_PREREAD_INFO reports "no preread
 * info" (size 0), so iorapd runs normally and simply does no readahead.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/types.h>

#define IORAP_DEV_NAME	"iorap_dev"

/* Raw ioctl numbers used by iorapd (verified by disassembly) */
#define LB_GET_VERSION		0x80044c14U	/* _IOR('L', 0x14, u32) */
#define LB_GET_PREREAD_INFO	0xc1084c07U	/* _IOWR('L', 7, 264) */
#define LB_DO_PREREAD		0xc1084c08U	/* _IOWR('L', 8, 264) */

/*
 * iorapd uses two layouts for the preread info buffer (both verified from the
 * device iorapd binary, both passed to LB_GET_PREREAD_INFO which encodes size
 * 264 in its command word despite the larger caller stack buffers):
 *   layout A: pid at +0x04, package at +0x0c, u64 size at +0x110 (0x118 buffer)
 *   layout B: pid at +0x00, package at +0x08, u64 size at +0x108 (0x110 buffer)
 * Both callers zero-initialize the buffer before the ioctl, so offset +0x04
 * versus +0x00 (pid) and the padding word at +0x08 distinguish them:
 *   A: pid at +4 nonzero, padding word at +8 is zero
 *   B: pid at +0 nonzero, padding word at +4 is zero
 * The kernel only clears the u64 result size so iorapd sees size 0 and takes
 * its "preread skip" path instead of issuing LB_DO_PREREAD.
 */
#define IORAP_INFO_SIZE_OFF_A	0x110
#define IORAP_INFO_SIZE_OFF_B	0x108

static const char iorap_version_str[] = "iorap version: 2.0.0\n";

static struct proc_dir_entry *iorap_proc_dir;
static struct proc_dir_entry *iorap_proc_collect;

static ssize_t iorap_collect_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	return simple_read_from_buffer(buf, count, ppos,
				       iorap_version_str,
				       sizeof(iorap_version_str) - 1);
}

static const struct file_operations iorap_collect_fops = {
	.owner	= THIS_MODULE,
	.read	= iorap_collect_read,
	.llseek	= default_llseek,
};

static long iorap_dev_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	switch (cmd) {
	case LB_GET_VERSION: {
		u32 ver = 0x00020000; /* 2.0.0: matches proc version string */

		if (copy_to_user((void __user *)arg, &ver, sizeof(ver)))
			return -EFAULT;
		return 0;
	}
	case LB_GET_PREREAD_INFO: {
		void __user *up = (void __user *)arg;
		u32 hdr[3];
		u64 zero = 0;
		size_t size_off;

		if (copy_from_user(hdr, up, sizeof(hdr)))
			return -EFAULT;

		if (hdr[1] && !hdr[2])
			size_off = IORAP_INFO_SIZE_OFF_A;
		else if (hdr[0] && !hdr[1])
			size_off = IORAP_INFO_SIZE_OFF_B;
		else
			return -EOPNOTSUPP;

		/* No preread data advertised: iorapd takes its skip path. */
		if (copy_to_user((u8 __user *)up + size_off, &zero,
				 sizeof(zero)))
			return -EFAULT;
		return 0;
	}
	case LB_DO_PREREAD:
		/* No preread data is ever advertised, so this is unreachable. */
		return -EOPNOTSUPP;
	default:
		return -ENOTTY;
	}
}

#ifdef CONFIG_COMPAT
static long iorap_dev_compat_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	return iorap_dev_ioctl(file, cmd, arg);
}
#endif

static int iorap_dev_open(struct inode *inode, struct file *file)
{
	return 0;
}

static int iorap_dev_release(struct inode *inode, struct file *file)
{
	return 0;
}

static const struct file_operations iorap_dev_fops = {
	.owner		= THIS_MODULE,
	.open		= iorap_dev_open,
	.release	= iorap_dev_release,
	.unlocked_ioctl	= iorap_dev_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= iorap_dev_compat_ioctl,
#endif
	.llseek		= noop_llseek,
};

static struct miscdevice iorap_misc_dev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= IORAP_DEV_NAME,
	.fops	= &iorap_dev_fops,
	.mode	= 0666,
};

static int __init iorap_dev_init(void)
{
	int ret;

	iorap_proc_dir = proc_mkdir("iorap_node", NULL);
	if (iorap_proc_dir) {
		iorap_proc_collect = proc_create("collect", 0444,
						 iorap_proc_dir,
						 &iorap_collect_fops);
	}

	ret = misc_register(&iorap_misc_dev);
	if (ret) {
		pr_err("sweet_iorap: misc_register failed: %d\n", ret);
		if (iorap_proc_collect)
			proc_remove(iorap_proc_collect);
		if (iorap_proc_dir)
			proc_remove(iorap_proc_dir);
		return ret;
	}
	pr_info("sweet_iorap: registered /dev/%s and /proc/iorap_node/collect\n",
		IORAP_DEV_NAME);
	return 0;
}

static void __exit iorap_dev_exit(void)
{
	misc_deregister(&iorap_misc_dev);
	if (iorap_proc_collect)
		proc_remove(iorap_proc_collect);
	if (iorap_proc_dir)
		proc_remove(iorap_proc_dir);
	pr_info("sweet_iorap: unregistered\n");
}

module_init(iorap_dev_init);
module_exit(iorap_dev_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Minimal iorap_dev shim for sweet launch_boost/iorapd");
MODULE_AUTHOR("sweet kernel-fix");
