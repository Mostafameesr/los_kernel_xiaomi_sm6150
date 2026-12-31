// SPDX-License-Identifier: GPL-2.0
/*
 * sweet_millet - NETLINK_MILLET (protocol 31) core for sweet
 *
 * Userspace millet_monitor / libmillet_comm.so from HyperOS create an
 * AF_NETLINK socket with protocol 31.  The stock 4.14 sweet kernel has no
 * such netlink family, so socket() returns EPROTONOSUPPORT and the monitor
 * loops forever logging "failed to create socket for type 1".
 *
 * This module implements the wire ABI of the Millet monitor (netlink protocol
 * 31, loopback registration, online handshake and message ring) as a
 * standalone loadable module.  Kernel-side event producers (binder/signal/pkg
 * vendor hooks) do not exist in 4.14, so this module focuses on keeping the
 * transport alive and answering the monitor's handshake.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/build_bug.h>
#include <linux/init.h>
#include <linux/atomic.h>
#include <linux/netlink.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#ifndef CONFIG_MILLET_NETLINK_PROTO
#define MILLET_NETLINK_PROTO	31
#endif

#define MILLET_KERNEL_ID	0x12341234ULL
#define MILLET_USER_ID		0xabcddcbaULL

#define MILLET_PRI_USER_LEN	6
#define MILLET_PRI_KERN_LEN	7

enum millet_type {
	O_TYPE = 0,
	SIG_TYPE = 1,
	BINDER_TYPE = 2,
	BINDER_ST_TYPE = 3,
	MEM_TYPE = 4,
	PKG_TYPE = 5,
	HANDSHK_TYPE = 6,
	MILLET_TYPES_NUM = 7,
};

enum millet_msg_type {
	O_MSG = 0,
	LOOPBACK_MSG = 1,
	MSG_TO_USER = 2,
	MSG_TO_KERN = 3,
	MSG_TYPE_MAX = 4,
};

struct millet_userconf {
	u32 owner;
	u32 msg_type;
	u64 src_port;
	u64 dest_port;
	u64 pri[MILLET_PRI_USER_LEN];
	union {
		struct {
			u32 cmd;
			u32 uid;
		} pkg;
		struct {
			u32 uid;
			u32 reserved;
		} binder_st;
		u64 raw;
	} mod;
};

struct millet_msg {
	u32 type;
	u32 owner;
	u32 msg_type;
	u32 pad0;
	u64 src_port;
	u64 dest_port;
	u32 uid;
	u32 pad1;
	s64 tv_sec;
	s64 tv_nsec;
	u64 pri[MILLET_PRI_KERN_LEN];
	union {
		struct {
			u64 pad;
			s32 killed_pid;
			u32 reserved;
		} k_sig;
		struct {
			u64 pad;
			u32 caller_uid;
			s32 caller_pid;
			s32 caller_tid;
			s32 dst_pid;
			u8 is_oneway;
			u8 pad2[3];
			u32 code;
		} k_binder;
		struct {
			s32 pid;
			s32 tid;
			u32 reason;
			u32 reserved;
		} k_binder_stat;
		u8 raw[32];
	} mod;
};

#define MILLET_TX_RING_SIZE	256
#define MILLET_TX_RING_MASK	(MILLET_TX_RING_SIZE - 1)

static struct sock *millet_nl_sk;
static atomic_t millet_portids[MILLET_TYPES_NUM];

static struct millet_msg millet_tx_ring[MILLET_TX_RING_SIZE];
static unsigned int millet_tx_head;
static unsigned int millet_tx_tail;
static DEFINE_RAW_SPINLOCK(millet_tx_lock);

static atomic64_t stat_tx_sent[MILLET_TYPES_NUM];
static atomic64_t stat_tx_drop;
static atomic64_t stat_rx_loopback;
static atomic64_t stat_rx_cmd;
static atomic64_t stat_nl_err;

static bool millet_valid_type(enum millet_type type)
{
	return type > O_TYPE && type < MILLET_TYPES_NUM;
}

static u32 millet_get_portid(enum millet_type owner)
{
	if (!millet_valid_type(owner))
		return 0;
	return (u32)atomic_read(&millet_portids[owner]);
}

static enum millet_type millet_get_any_active_owner(void)
{
	static const enum millet_type pref[] = { PKG_TYPE, BINDER_TYPE, SIG_TYPE };
	int i;

	for (i = 0; i < ARRAY_SIZE(pref); i++) {
		if (millet_get_portid(pref[i]) != 0)
			return pref[i];
	}
	return O_TYPE;
}

static void millet_fill_common(struct millet_msg *msg,
			       enum millet_type type,
			       enum millet_type owner,
			       enum millet_msg_type msg_type,
			       u32 uid)
{
	struct timespec64 ts;

	memset(msg, 0, sizeof(*msg));
	ktime_get_ts64(&ts);
	msg->type = type;
	msg->owner = owner;
	msg->msg_type = msg_type;
	msg->src_port = MILLET_KERNEL_ID;
	msg->dest_port = MILLET_USER_ID;
	msg->uid = uid;
	msg->tv_sec = ts.tv_sec;
	msg->tv_nsec = ts.tv_nsec;
}

static int millet_nl_unicast_now(const struct millet_msg *msg, u32 portid)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	struct sock *sk = READ_ONCE(millet_nl_sk);
	int ret;

	if (!sk || !portid)
		return -ENOTCONN;

	skb = nlmsg_new(sizeof(*msg), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	nlh = nlmsg_put(skb, 0, 0, NLMSG_DONE, sizeof(*msg), 0);
	if (!nlh) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}

	memcpy(nlmsg_data(nlh), msg, sizeof(*msg));
	ret = netlink_unicast(sk, skb, portid, MSG_DONTWAIT);
	if (ret < 0) {
		atomic64_inc(&stat_nl_err);
		if (ret == -ECONNREFUSED) {
			if (millet_valid_type(msg->owner))
				atomic_cmpxchg(&millet_portids[msg->owner],
					       portid, 0);
		}
		return ret;
	}

	if (millet_valid_type(msg->type))
		atomic64_inc(&stat_tx_sent[msg->type]);
	return 0;
}

static void millet_tx_work_fn(struct work_struct *work)
{
	struct millet_msg msg;
	unsigned long flags;
	bool has_msg;
	u32 portid;

	for (;;) {
		raw_spin_lock_irqsave(&millet_tx_lock, flags);
		if (millet_tx_head != millet_tx_tail) {
			msg = millet_tx_ring[millet_tx_tail & MILLET_TX_RING_MASK];
			millet_tx_tail++;
			has_msg = true;
		} else {
			has_msg = false;
		}
		raw_spin_unlock_irqrestore(&millet_tx_lock, flags);

		if (!has_msg)
			break;

		portid = millet_get_portid(msg.owner);
		if (!portid)
			continue;

		millet_nl_unicast_now(&msg, portid);
	}
}

static DECLARE_WORK(millet_tx_work, millet_tx_work_fn);

static int millet_sendmsg(const struct millet_msg *msg)
{
	unsigned long flags;

	if (!msg || !millet_valid_type(msg->type) ||
	    !millet_valid_type(msg->owner))
		return -EINVAL;

	if (!millet_get_portid(msg->owner))
		return -ENOTCONN;

	raw_spin_lock_irqsave(&millet_tx_lock, flags);
	if ((millet_tx_head - millet_tx_tail) >= MILLET_TX_RING_SIZE) {
		raw_spin_unlock_irqrestore(&millet_tx_lock, flags);
		atomic64_inc(&stat_tx_drop);
		return -ENOBUFS;
	}
	millet_tx_ring[millet_tx_head & MILLET_TX_RING_MASK] = *msg;
	millet_tx_head++;
	raw_spin_unlock_irqrestore(&millet_tx_lock, flags);

	queue_work(system_highpri_wq, &millet_tx_work);
	return 0;
}

static void millet_hs_send(void)
{
	struct millet_msg msg;
	enum millet_type owner = millet_get_any_active_owner();

	if (owner == O_TYPE)
		return;

	millet_fill_common(&msg, HANDSHK_TYPE, owner, MSG_TO_USER, 0);
	millet_sendmsg(&msg);
}

static void millet_hs_online_work_fn(struct work_struct *work)
{
	millet_hs_send();
}

static DECLARE_DELAYED_WORK(millet_hs_online_work, millet_hs_online_work_fn);

static void millet_handle_loopback(enum millet_type owner, u32 src_pid)
{
	struct millet_msg reply;

	atomic_set(&millet_portids[owner], (int)src_pid);
	atomic64_inc(&stat_rx_loopback);

	millet_fill_common(&reply, owner, owner, LOOPBACK_MSG, 0);
	millet_nl_unicast_now(&reply, src_pid);

	if (millet_get_portid(SIG_TYPE) &&
	    millet_get_portid(BINDER_TYPE) &&
	    millet_get_portid(PKG_TYPE))
		mod_delayed_work(system_highpri_wq, &millet_hs_online_work,
				 msecs_to_jiffies(2000));
}

static void millet_nl_recv(struct sk_buff *skb)
{
	struct nlmsghdr *nlh;
	struct millet_userconf uc;

	if (!skb || skb->len < nlmsg_total_size(sizeof(uc)))
		return;

	nlh = nlmsg_hdr(skb);
	if (nlmsg_len(nlh) < sizeof(uc))
		return;

	memcpy(&uc, nlmsg_data(nlh), sizeof(uc));

	if (uc.src_port != MILLET_USER_ID || uc.dest_port != MILLET_KERNEL_ID)
		return;

	if (!millet_valid_type(uc.owner))
		return;

	if (uc.msg_type == LOOPBACK_MSG) {
		millet_handle_loopback(uc.owner, nlh->nlmsg_pid);
		return;
	}

	if (uc.msg_type == MSG_TO_KERN) {
		atomic64_inc(&stat_rx_cmd);
		/* Only HANDSHK has a kernel handler in this module. */
		if (uc.owner == HANDSHK_TYPE)
			millet_hs_send();
	}
}

static int millet_stat_show(struct seq_file *m, void *v)
{
	static const char *const names[MILLET_TYPES_NUM] = {
		"NONE", "SIG", "BINDER", "BINDER_STAT", "MEM", "PKG", "HANDSHK"
	};
	int i;

	seq_printf(m, "millet_netlink_proto: %d\n", MILLET_NETLINK_PROTO);
	seq_printf(m, "rx_loopback: %lld\n", atomic64_read(&stat_rx_loopback));
	seq_printf(m, "rx_cmd: %lld\n", atomic64_read(&stat_rx_cmd));
	seq_printf(m, "tx_drop: %lld\n", atomic64_read(&stat_tx_drop));
	seq_printf(m, "nl_err: %lld\n", atomic64_read(&stat_nl_err));
	for (i = 1; i < MILLET_TYPES_NUM; i++) {
		seq_printf(m, "type[%d:%-11s] portid=%-8u tx_sent=%lld\n",
			   i, names[i], millet_get_portid(i),
			   atomic64_read(&stat_tx_sent[i]));
	}
	return 0;
}

static int millet_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, millet_stat_show, NULL);
}

static const struct file_operations millet_stat_fops = {
	.owner	= THIS_MODULE,
	.open	= millet_stat_open,
	.read	= seq_read,
	.llseek	= seq_lseek,
	.release = single_release,
};

static struct proc_dir_entry *millet_proc;

static int __init millet_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = millet_nl_recv,
	};

	BUILD_BUG_ON(sizeof(struct millet_userconf) != 80);
	BUILD_BUG_ON(sizeof(struct millet_msg) != 144);
	BUILD_BUG_ON(offsetof(struct millet_userconf, src_port) != 0x08);
	BUILD_BUG_ON(offsetof(struct millet_userconf, dest_port) != 0x10);
	BUILD_BUG_ON(offsetof(struct millet_userconf, mod) != 0x48);
	BUILD_BUG_ON(offsetof(struct millet_msg, owner) != 0x04);
	BUILD_BUG_ON(offsetof(struct millet_msg, msg_type) != 0x08);
	BUILD_BUG_ON(offsetof(struct millet_msg, src_port) != 0x10);
	BUILD_BUG_ON(offsetof(struct millet_msg, dest_port) != 0x18);
	BUILD_BUG_ON(offsetof(struct millet_msg, uid) != 0x20);
	BUILD_BUG_ON(offsetof(struct millet_msg, tv_sec) != 0x28);
	BUILD_BUG_ON(offsetof(struct millet_msg, tv_nsec) != 0x30);
	BUILD_BUG_ON(offsetof(struct millet_msg, pri) != 0x38);
	BUILD_BUG_ON(offsetof(struct millet_msg, mod) != 0x70);

	millet_nl_sk = netlink_kernel_create(&init_net, MILLET_NETLINK_PROTO,
					     &cfg);
	if (!millet_nl_sk) {
		pr_err("sweet_millet: failed to create netlink socket proto=%d\n",
		       MILLET_NETLINK_PROTO);
		return -ENOMEM;
	}

	millet_proc = proc_create("millet_stat", 0444, NULL, &millet_stat_fops);
	pr_info("sweet_millet: initialized (netlink proto=%d)\n",
		MILLET_NETLINK_PROTO);
	return 0;
}

static void __exit millet_exit(void)
{
	/* Stop new incoming callbacks before tearing down worker queues. */
	if (millet_nl_sk) {
		netlink_kernel_release(millet_nl_sk);
		WRITE_ONCE(millet_nl_sk, NULL);
	}
	cancel_delayed_work_sync(&millet_hs_online_work);
	cancel_work_sync(&millet_tx_work);
	if (millet_proc)
		proc_remove(millet_proc);
	pr_info("sweet_millet: unloaded\n");
}

module_init(millet_init);
module_exit(millet_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("NETLINK_MILLET protocol 31 shim for sweet HyperOS userspace");
MODULE_AUTHOR("sweet kernel-fix");
