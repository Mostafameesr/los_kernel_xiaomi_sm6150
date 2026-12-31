// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/cred.h>
#include <linux/cpumask.h>
#include <linux/rcupdate.h>

#define XR_FBT_NAME		"xr_fbt"

#define XR_IOC_SET_TASK_RTG	_IOW('x', 0x02, u64)
#define XR_IOC_SET_TID_QOS_LVL	_IOW('x', 0x07, u64)
#define XR_IOC_GET_PID_QOS	_IOWR('x', 0x08, u64)
#define XR_IOC_GET_TID_QOS	_IOWR('x', 0x09, u64)
#define XR_IOC_ASYNC_BINDER	_IOW('x', 0x0b, u64)
#define XR_IOC_SET_TID_QOS	_IOW('x', 0x1b, u64)
#define XR_QOS_V1_GET_PID	_IOWR('x', 0x1c, u64)
#define XR_QOS_V1_GET_TID	_IOWR('x', 0x1d, u64)

#define XR_MAX_TIDS		1024

struct xr_tid_state {
	u32 tid;
	u32 qos;
	u32 level;
	u32 rtg;
	u32 async_binder;
	int orig_nice;
	cpumask_t orig_cpus;
	bool saved;
	bool used;
};

static DEFINE_MUTEX(xr_mutex);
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
	st = &xr_table[xr_evict_next++ % XR_MAX_TIDS];
	memset(st, 0, sizeof(*st));
	st->used = true;
	st->tid = tid;
	return st;
}

static struct task_struct *xr_find_task(u32 tid)
{
	struct task_struct *p;

	rcu_read_lock();
	p = find_task_by_vpid((pid_t)tid);
	if (p)
		get_task_struct(p);
	rcu_read_unlock();
	return p;
}

static int xr_boost_score(const struct xr_tid_state *st)
{
	u32 qmask = st->qos;
	u32 level = st->level;
	int score = 0;

	if (qmask) {
		u32 low = qmask & 0xf;
		u32 sched_type = (qmask >> 4) & 0x3;
		u32 cls = qmask & 0xc0;

		if (low > 4)
			score += (int)(low - 4);
		if (low > 10)
			score += 4;
		if (sched_type == 2)
			score += 8;
		if (cls)
			score += 3;
		if ((qmask & 0xff) == 0x13)
			score += 8;
	} else if (level) {
		u32 low = level & 0xf;

		if (low > 4)
			score += (int)(low - 4);
		if ((level & 0xff) == 0x13)
			score += 8;
	}

	if (st->rtg)
		score += (int)(st->rtg > 10 ? 10 : st->rtg);

	if (st->async_binder)
		score += 2;

	return clamp(score, 0, 20);
}

static void xr_apply_task(struct xr_tid_state *st)
{
	struct task_struct *p;
	int score, nice;
	bool want_perf;

	p = xr_find_task(st->tid);
	if (!p)
		return;

	if ((p->flags & (PF_KTHREAD | PF_EXITING)) || p->state == TASK_DEAD) {
		put_task_struct(p);
		return;
	}

	if (!st->saved) {
		st->orig_nice = task_nice(p);
		cpumask_copy(&st->orig_cpus, &p->cpus_allowed);
		st->saved = true;
	}

	score = xr_boost_score(st);
	nice = clamp(st->orig_nice - score, -20, 19);
	set_user_nice(p, nice);

	if (!(p->flags & PF_NO_SETAFFINITY)) {
		want_perf = (score >= 8) && !cpumask_empty(cpu_perf_mask);
		if (want_perf) {
			if (cpumask_intersects(cpu_perf_mask, cpu_online_mask))
				set_cpus_allowed_ptr(p, cpu_perf_mask);
		} else if (cpumask_intersects(&st->orig_cpus, cpu_online_mask)) {
			set_cpus_allowed_ptr(p, &st->orig_cpus);
		}
	}

	put_task_struct(p);
}

static long xr_fbt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct xr_pair p;
	struct xr_tid_state *st;

	switch (cmd) {
	case XR_IOC_GET_PID_QOS:
	case XR_IOC_GET_TID_QOS:
	case XR_QOS_V1_GET_PID:
	case XR_QOS_V1_GET_TID:
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		mutex_lock(&xr_mutex);
		st = xr_lookup(p.b, false);
		p.a = st ? (st->qos ? st->qos : st->level) : 0;
		mutex_unlock(&xr_mutex);
		if (copy_to_user((void __user *)arg, &p, sizeof(p)))
			return -EFAULT;
		return 0;

	case XR_IOC_SET_TASK_RTG:
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		mutex_lock(&xr_mutex);
		st = xr_lookup(p.a, true);
		if (st) {
			st->rtg = p.b;
			xr_apply_task(st);
		}
		mutex_unlock(&xr_mutex);
		return 0;

	case XR_IOC_SET_TID_QOS:
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		mutex_lock(&xr_mutex);
		st = xr_lookup(p.b, true);
		if (st) {
			st->qos = p.a;
			if (!p.a)
				st->rtg = 0;
			xr_apply_task(st);
		}
		mutex_unlock(&xr_mutex);
		return 0;

	case XR_IOC_SET_TID_QOS_LVL:
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		mutex_lock(&xr_mutex);
		st = xr_lookup(p.b, true);
		if (st) {
			st->level = p.a;
			st->qos = p.a;
			xr_apply_task(st);
		}
		mutex_unlock(&xr_mutex);
		return 0;

	case XR_IOC_ASYNC_BINDER:
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		mutex_lock(&xr_mutex);
		st = xr_lookup(p.b, true);
		if (st) {
			st->async_binder = p.a;
			xr_apply_task(st);
		}
		mutex_unlock(&xr_mutex);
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

static const struct file_operations xr_fbt_fops = {
	.owner		= THIS_MODULE,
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
	if (ret)
		return ret;
	ret = misc_register(&xr_perf_dev);
	if (ret) {
		misc_deregister(&xr_fbt_dev);
		return ret;
	}
	pr_info("sweet_xr_fbt: registered /dev/%s and /dev/xr_perf_actuator\n",
		XR_FBT_NAME);
	return 0;
}

static void __exit xr_fbt_exit(void)
{
	misc_deregister(&xr_perf_dev);
	misc_deregister(&xr_fbt_dev);
}

module_init(xr_fbt_init);
module_exit(xr_fbt_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("QoS driver for /dev/xr_fbt and /dev/xr_perf_actuator");
