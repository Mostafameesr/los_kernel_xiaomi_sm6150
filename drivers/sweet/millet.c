// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/build_bug.h>
#include <linux/init.h>
#include <linux/atomic.h>
#include <linux/netlink.h>
#include <linux/netdevice.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/cred.h>
#include <linux/cgroup.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/signal.h>
#include <linux/uidgid.h>
#include <linux/user_namespace.h>
#include <linux/jiffies.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <net/net_namespace.h>
#include <net/sock.h>
#include <net/inet_sock.h>
#include <net/inet_hashtables.h>
#include <net/inet6_hashtables.h>
#include <net/tcp.h>
#include <uapi/linux/android/binder.h>

#include "sweet_hooks.h"

#ifndef CONFIG_MILLET_NETLINK_PROTO
#define MILLET_NETLINK_PROTO	31
#else
#define MILLET_NETLINK_PROTO	CONFIG_MILLET_NETLINK_PROTO
#endif

#define MILLET_KERNEL_ID	0x12341234ULL
#define MILLET_USER_ID		0xabcddcbaULL

#define MILLET_PRI_USER_LEN	6
#define MILLET_PRI_KERN_LEN	7

static int freezebinder_enable = 1;
module_param(freezebinder_enable, int, 0644);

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

enum millet_pkg_cmd {
	PKG_CMD_ADD_UID = 1,
	PKG_CMD_DEL_UID = 2,
	PKG_CMD_CLEAR_ALL_UID = 3,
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

typedef void (*millet_recv_fn_t)(const struct millet_userconf *uc,
				 u32 src_pid);

#define MILLET_TX_RING_SIZE	256
#define MILLET_TX_RING_MASK	(MILLET_TX_RING_SIZE - 1)

#define MILLET_MAX_CONCERNED_UIDS	256
#define MILLET_PKG_RATELIMIT_MS		1000

struct millet_uid_entry {
	u32 uid;
	unsigned long last_report_jiffies;
};

static struct sock *millet_nl_sk;
static atomic_t millet_portids[MILLET_TYPES_NUM];
static millet_recv_fn_t millet_recv_hooks[MILLET_TYPES_NUM];
static DEFINE_SPINLOCK(millet_hook_lock);

static struct millet_msg millet_tx_ring[MILLET_TX_RING_SIZE];
static unsigned int millet_tx_head;
static unsigned int millet_tx_tail;
static DEFINE_RAW_SPINLOCK(millet_tx_lock);

static atomic64_t stat_tx_sent[MILLET_TYPES_NUM];
static atomic64_t stat_tx_drop;
static atomic64_t stat_rx_loopback;
static atomic64_t stat_rx_cmd;
static atomic64_t stat_nl_err;
static atomic64_t stat_sig_events;
static atomic64_t stat_binder_events;
static atomic64_t stat_binder_overflow;
static atomic64_t stat_binder_wait4;
static atomic64_t stat_pkg_in_events;
static atomic64_t stat_pkg_out_events;
static atomic64_t stat_pkg_cleared;
static atomic64_t stat_binder_queries;

static struct millet_uid_entry concerned_uids[MILLET_MAX_CONCERNED_UIDS];
static unsigned int concerned_count;
static atomic_t concerned_count_fast = ATOMIC_INIT(0);
static DEFINE_SPINLOCK(concerned_lock);

static bool millet_valid_type(enum millet_type type)
{
	return type > O_TYPE && type < MILLET_TYPES_NUM;
}

static bool millet_is_wakeup_signal(int sig)
{
	switch (sig) {
	case SIGKILL:
	case SIGTERM:
	case SIGABRT:
	case SIGQUIT:
	case SIGSEGV:
	case SIGBUS:
	case SIGFPE:
	case SIGILL:
	case SIGSYS:
	case SIGCONT:
		return true;
	default:
		return false;
	}
}

static void millet_register_recv_hook(enum millet_type type,
				      millet_recv_fn_t fn)
{
	unsigned long flags;

	if (!millet_valid_type(type))
		return;
	spin_lock_irqsave(&millet_hook_lock, flags);
	millet_recv_hooks[type] = fn;
	spin_unlock_irqrestore(&millet_hook_lock, flags);
}

static void millet_unregister_recv_hook(enum millet_type type)
{
	millet_register_recv_hook(type, NULL);
}

static u32 millet_get_portid(enum millet_type type)
{
	if (!millet_valid_type(type))
		return 0;
	return (u32)atomic_read(&millet_portids[type]);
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

static void millet_hs_recv(const struct millet_userconf *uc, u32 src_pid)
{
	millet_hs_send();
}

static void millet_hs_notify_online(void)
{
	mod_delayed_work(system_highpri_wq, &millet_hs_online_work,
			 msecs_to_jiffies(2000));
}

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
		millet_hs_notify_online();
}

static unsigned int millet_pkg_concerned_count(void)
{
	return (unsigned int)atomic_read(&concerned_count_fast);
}

static void millet_pkg_add_uid(u32 uid)
{
	unsigned long flags;
	unsigned int i;

	if (uid < 10000)
		return;

	spin_lock_irqsave(&concerned_lock, flags);
	for (i = 0; i < concerned_count; i++) {
		if (concerned_uids[i].uid == uid) {
			concerned_uids[i].last_report_jiffies = 0;
			spin_unlock_irqrestore(&concerned_lock, flags);
			return;
		}
	}
	if (concerned_count < MILLET_MAX_CONCERNED_UIDS) {
		concerned_uids[concerned_count].uid = uid;
		concerned_uids[concerned_count].last_report_jiffies = 0;
		concerned_count++;
		atomic_set(&concerned_count_fast, (int)concerned_count);
	}
	spin_unlock_irqrestore(&concerned_lock, flags);
}

static void millet_pkg_del_uid(u32 uid)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&concerned_lock, flags);
	for (i = 0; i < concerned_count; i++) {
		if (concerned_uids[i].uid == uid) {
			concerned_count--;
			if (i < concerned_count)
				concerned_uids[i] = concerned_uids[concerned_count];
			atomic_set(&concerned_count_fast, (int)concerned_count);
			break;
		}
	}
	spin_unlock_irqrestore(&concerned_lock, flags);
}

static bool millet_pkg_find_and_clear_uid(u32 uid)
{
	unsigned long flags;
	unsigned int i;
	bool found = false;

	if (likely(atomic_read(&concerned_count_fast) == 0))
		return false;

	spin_lock_irqsave(&concerned_lock, flags);
	for (i = 0; i < concerned_count; i++) {
		if (concerned_uids[i].uid == uid) {
			concerned_count--;
			if (i < concerned_count)
				concerned_uids[i] = concerned_uids[concerned_count];
			atomic_set(&concerned_count_fast, (int)concerned_count);
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&concerned_lock, flags);
	if (found)
		atomic64_inc(&stat_pkg_cleared);
	return found;
}

static void millet_pkg_clear_uids(void)
{
	unsigned long flags;

	spin_lock_irqsave(&concerned_lock, flags);
	concerned_count = 0;
	atomic_set(&concerned_count_fast, 0);
	spin_unlock_irqrestore(&concerned_lock, flags);
}

static void millet_pkg_recv(const struct millet_userconf *uc, u32 src_pid)
{
	switch (uc->mod.pkg.cmd) {
	case PKG_CMD_ADD_UID:
		millet_pkg_add_uid(uc->mod.pkg.uid);
		break;
	case PKG_CMD_DEL_UID:
		millet_pkg_del_uid(uc->mod.pkg.uid);
		break;
	case PKG_CMD_CLEAR_ALL_UID:
		millet_pkg_clear_uids();
		break;
	default:
		break;
	}
}

#ifdef CONFIG_NETFILTER
static bool millet_pkg_check_and_stamp(u32 uid)
{
	unsigned long flags;
	unsigned long now = jiffies;
	unsigned int i;
	bool should_report = false;

	spin_lock_irqsave(&concerned_lock, flags);
	for (i = 0; i < concerned_count; i++) {
		if (concerned_uids[i].uid == uid) {
			if (!concerned_uids[i].last_report_jiffies ||
			    time_after_eq(now,
					  concerned_uids[i].last_report_jiffies +
					  msecs_to_jiffies(MILLET_PKG_RATELIMIT_MS))) {
				concerned_uids[i].last_report_jiffies = now;
				should_report = true;
			}
			break;
		}
	}
	spin_unlock_irqrestore(&concerned_lock, flags);
	return should_report;
}

static struct sock *millet_lookup_sk(struct sk_buff *skb, u8 pf,
				     bool *refcounted)
{
	struct sock *sk;

	*refcounted = false;
	sk = skb_to_full_sk(skb);
	if (sk)
		return sk;

	if (!skb_dst(skb) || !skb_dst(skb)->dev)
		return NULL;

	if (pf == NFPROTO_IPV4) {
		const struct iphdr *iph = ip_hdr(skb);
		int thoff;
		unsigned int thlen;
		const struct tcphdr *th;

		if (!iph || iph->ihl < 5 || iph->protocol != IPPROTO_TCP)
			return NULL;
		thoff = iph->ihl * 4;
		if (!pskb_may_pull(skb, thoff + sizeof(struct tcphdr)))
			return NULL;
		th = (const struct tcphdr *)(skb->data + thoff);
		thlen = __tcp_hdrlen(th);
		if (thlen < sizeof(struct tcphdr) ||
		    !pskb_may_pull(skb, thoff + thlen))
			return NULL;
		th = (const struct tcphdr *)(skb->data + thoff);
		sk = __inet_lookup_skb(&tcp_hashinfo, skb, thoff + thlen,
				       th->source, th->dest, 0, refcounted);
	}
#ifdef CONFIG_IPV6
	else if (pf == NFPROTO_IPV6) {
		const struct ipv6hdr *ip6h = ipv6_hdr(skb);
		int thoff = sizeof(struct ipv6hdr);
		unsigned int thlen;
		const struct tcphdr *th;
		int iif;

		if (!ip6h || ip6h->nexthdr != IPPROTO_TCP)
			return NULL;
		if (!pskb_may_pull(skb, thoff + sizeof(struct tcphdr)))
			return NULL;
		th = (const struct tcphdr *)(skb->data + thoff);
		thlen = __tcp_hdrlen(th);
		if (thlen < sizeof(struct tcphdr) ||
		    !pskb_may_pull(skb, thoff + thlen))
			return NULL;
		th = (const struct tcphdr *)(skb->data + thoff);
		iif = skb->dev ? skb->dev->ifindex : 0;
		sk = __inet6_lookup_skb(&tcp_hashinfo, skb, thoff + thlen,
					th->source, th->dest, iif, 0,
					refcounted);
	}
#endif
	return sk;
}

static unsigned int millet_nf_handle(struct sk_buff *skb,
				     const struct nf_hook_state *state,
				     bool is_out)
{
	struct sock *sk;
	bool refcounted = false;
	u32 uid;

	if (likely(atomic_read(&concerned_count_fast) == 0))
		return NF_ACCEPT;
	if (!millet_get_portid(PKG_TYPE))
		return NF_ACCEPT;

	sk = millet_lookup_sk(skb, state->pf, &refcounted);
	if (!sk)
		return NF_ACCEPT;

	if (sk_fullsock(sk)) {
		uid = from_kuid_munged(&init_user_ns, sk->sk_uid);
		if (uid >= 10000 && millet_pkg_check_and_stamp(uid)) {
			struct millet_msg msg;

			millet_fill_common(&msg, PKG_TYPE, PKG_TYPE,
					   MSG_TO_USER, uid);
			msg.pri[0] = is_out ? 1ULL : 0ULL;
			if (!millet_sendmsg(&msg)) {
				if (is_out)
					atomic64_inc(&stat_pkg_out_events);
				else
					atomic64_inc(&stat_pkg_in_events);
			}
		}
	}

	if (refcounted)
		sock_gen_put(sk);

	return NF_ACCEPT;
}

static unsigned int millet_nf_local_in(void *priv,
				       struct sk_buff *skb,
				       const struct nf_hook_state *state)
{
	return millet_nf_handle(skb, state, false);
}

static unsigned int millet_nf_local_out(void *priv,
					struct sk_buff *skb,
					const struct nf_hook_state *state)
{
	return millet_nf_handle(skb, state, true);
}

static const struct nf_hook_ops millet_nf_ops[] = {
	{
		.hook = millet_nf_local_in,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_LAST,
	},
	{
		.hook = millet_nf_local_out,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_LAST,
	},
#ifdef CONFIG_IPV6
	{
		.hook = millet_nf_local_in,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP6_PRI_LAST,
	},
	{
		.hook = millet_nf_local_out,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP6_PRI_LAST,
	},
#endif
};
#endif /* CONFIG_NETFILTER */

static void millet_send_binder_msg(u32 target_uid, int target_pid,
				   int caller_pid, int caller_tid,
				   u32 caller_uid, bool is_oneway,
				   u32 code, u64 pri0)
{
	struct millet_msg msg;

	millet_fill_common(&msg, BINDER_TYPE, BINDER_TYPE, MSG_TO_USER,
			   target_uid);
	msg.pri[0] = pri0;
	msg.mod.k_binder.caller_uid = caller_uid;
	msg.mod.k_binder.caller_pid = caller_pid;
	msg.mod.k_binder.caller_tid = caller_tid;
	msg.mod.k_binder.dst_pid = target_pid;
	msg.mod.k_binder.is_oneway = is_oneway ? 1 : 0;
	msg.mod.k_binder.code = code;
	if (!millet_sendmsg(&msg))
		atomic64_inc(&stat_binder_events);
}

void sweet_millet_binder_trans(int reply, int target_pid, u32 target_uid,
			       bool target_frozen, int caller_pid,
			       int caller_tid, u32 caller_uid,
			       size_t buf_size, size_t free_async,
			       u32 tr_flags, u32 code)
{
	bool is_oneway;
	u64 buf_warn = 0;

	if (!READ_ONCE(freezebinder_enable) || target_uid < 10000)
		return;
	if (!target_frozen) {
		millet_pkg_find_and_clear_uid(target_uid);
		return;
	}

	is_oneway = reply ? false : !!(tr_flags & TF_ONE_WAY);
	if (!reply && is_oneway && buf_size > 0 && free_async < (buf_size >> 1))
		buf_warn = 1;

	millet_send_binder_msg(target_uid, target_pid, caller_pid, caller_tid,
			       caller_uid, is_oneway, code, buf_warn);
}

void sweet_millet_binder_overflow(int target_pid, u32 target_uid,
				  bool target_frozen, int caller_pid,
				  int caller_tid, u32 caller_uid,
				  u32 tr_flags, u32 code)
{
	if (!READ_ONCE(freezebinder_enable) || !target_frozen ||
	    target_uid < 10000)
		return;

	atomic64_inc(&stat_binder_overflow);
	millet_send_binder_msg(target_uid, target_pid, caller_pid, caller_tid,
			       caller_uid, !!(tr_flags & TF_ONE_WAY), code, 1);
}

void sweet_millet_binder_wait4(int target_pid, u32 target_uid,
			       int caller_pid, int caller_tid, u32 caller_uid,
			       u32 tr_flags, u32 code)
{
	if (!READ_ONCE(freezebinder_enable) || target_uid < 10000)
		return;

	atomic64_inc(&stat_binder_wait4);
	millet_send_binder_msg(target_uid, target_pid, caller_pid, caller_tid,
			       caller_uid, !!(tr_flags & TF_ONE_WAY), code, 0);
}

static void millet_binder_query_stat(const struct millet_userconf *uc,
				     u32 src_pid)
{
	u32 target_uid = uc->mod.binder_st.uid;
	int pid = 0, tid = 0;
	u32 reason = SWEET_BINDER_IN_IDLE;
	struct millet_msg msg;

	atomic64_inc(&stat_binder_queries);
	if (!sweet_millet_binder_stat(target_uid, &pid, &tid, &reason))
		return;

	millet_fill_common(&msg, BINDER_ST_TYPE, BINDER_TYPE, MSG_TO_USER,
			   target_uid);
	msg.mod.k_binder_stat.pid = pid;
	msg.mod.k_binder_stat.tid = tid ? tid : pid;
	msg.mod.k_binder_stat.reason = reason;
	if (!millet_sendmsg(&msg))
		atomic64_inc(&stat_binder_events);
}

void sweet_millet_sig_notify(int sig, struct task_struct *killer,
			     struct task_struct *dst)
{
	struct millet_msg msg;
	pid_t killed_pid;
	u32 uid;

	if (!dst || !millet_is_wakeup_signal(sig))
		return;
	if (!cgroup_task_frozen(dst))
		return;

	rcu_read_lock();
	uid = from_kuid_munged(&init_user_ns, __task_cred(dst)->uid);
	killed_pid = task_tgid_nr(dst);
	rcu_read_unlock();

	if (uid < 10000)
		return;

	millet_fill_common(&msg, SIG_TYPE, SIG_TYPE, MSG_TO_USER, uid);
	msg.pri[0] = (u64)sig;
	msg.mod.k_sig.killed_pid = killed_pid;
	if (!millet_sendmsg(&msg))
		atomic64_inc(&stat_sig_events);
}

static void millet_nl_recv(struct sk_buff *skb)
{
	struct nlmsghdr *nlh;
	struct millet_userconf uc;
	millet_recv_fn_t fn = NULL;
	unsigned long flags;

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
		spin_lock_irqsave(&millet_hook_lock, flags);
		fn = millet_recv_hooks[uc.owner];
		spin_unlock_irqrestore(&millet_hook_lock, flags);

		if (fn)
			fn(&uc, nlh->nlmsg_pid);
	}
}

static int millet_stat_show(struct seq_file *m, void *v)
{
	static const char *const names[MILLET_TYPES_NUM] = {
		"NONE", "SIG", "BINDER", "BINDER_STAT", "MEM", "PKG", "HANDSHK"
	};
	int i;

	seq_printf(m, "millet_netlink_proto: %d\n", MILLET_NETLINK_PROTO);
	seq_printf(m, "freezebinder_enable: %d\n", READ_ONCE(freezebinder_enable));
	seq_printf(m, "rx_loopback: %lld\n", atomic64_read(&stat_rx_loopback));
	seq_printf(m, "rx_cmd: %lld\n", atomic64_read(&stat_rx_cmd));
	seq_printf(m, "tx_drop: %lld\n", atomic64_read(&stat_tx_drop));
	seq_printf(m, "nl_err: %lld\n", atomic64_read(&stat_nl_err));
	seq_printf(m, "concerned_uids: %u\n", millet_pkg_concerned_count());
	seq_printf(m, "sig_events: %lld\n", atomic64_read(&stat_sig_events));
	seq_printf(m, "binder_events: %lld\n",
		   atomic64_read(&stat_binder_events));
	seq_printf(m, "binder_overflow: %lld\n",
		   atomic64_read(&stat_binder_overflow));
	seq_printf(m, "binder_wait4: %lld\n",
		   atomic64_read(&stat_binder_wait4));
	seq_printf(m, "pkg_events: %lld\n",
		   atomic64_read(&stat_pkg_in_events) +
		   atomic64_read(&stat_pkg_out_events));
	seq_printf(m, "pkg_in_events: %lld\n",
		   atomic64_read(&stat_pkg_in_events));
	seq_printf(m, "pkg_out_events: %lld\n",
		   atomic64_read(&stat_pkg_out_events));
	seq_printf(m, "pkg_cleared: %lld\n",
		   atomic64_read(&stat_pkg_cleared));
	seq_printf(m, "binder_queries: %lld\n",
		   atomic64_read(&stat_binder_queries));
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
	.owner		= THIS_MODULE,
	.open		= millet_stat_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static const char millet_version_str[] = "millet version: 2.0\n";

static ssize_t millet_version_read(struct file *file, char __user *buf,
				   size_t count, loff_t *ppos)
{
	return simple_read_from_buffer(buf, count, ppos,
				       millet_version_str,
				       sizeof(millet_version_str) - 1);
}

static const struct file_operations millet_version_fops = {
	.owner	= THIS_MODULE,
	.read	= millet_version_read,
	.llseek	= default_llseek,
};

static struct proc_dir_entry *millet_proc_stat;
static struct proc_dir_entry *millet_proc_dir;
static struct proc_dir_entry *millet_proc_dir_stat;
static struct proc_dir_entry *millet_proc_dir_ver;

static int __init millet_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = millet_nl_recv,
	};
	int ret;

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
	BUILD_BUG_ON(offsetof(struct millet_msg, mod.k_sig.killed_pid) != 0x78);
	BUILD_BUG_ON(offsetof(struct millet_msg, mod.k_binder.caller_uid) != 0x78);
	BUILD_BUG_ON(offsetof(struct millet_msg, mod.k_binder.caller_pid) != 0x7c);
	BUILD_BUG_ON(offsetof(struct millet_msg, mod.k_binder.caller_tid) != 0x80);
	BUILD_BUG_ON(offsetof(struct millet_msg, mod.k_binder.dst_pid) != 0x84);
	BUILD_BUG_ON(offsetof(struct millet_msg, mod.k_binder.is_oneway) != 0x88);
	BUILD_BUG_ON(offsetof(struct millet_msg, mod.k_binder.code) != 0x8c);
	BUILD_BUG_ON(offsetof(struct millet_msg, mod.k_binder_stat.pid) != 0x70);
	BUILD_BUG_ON(offsetof(struct millet_msg, mod.k_binder_stat.tid) != 0x74);
	BUILD_BUG_ON(offsetof(struct millet_msg, mod.k_binder_stat.reason) != 0x78);

	millet_nl_sk = netlink_kernel_create(&init_net, MILLET_NETLINK_PROTO,
					     &cfg);
	if (!millet_nl_sk)
		return -ENOMEM;

	millet_register_recv_hook(HANDSHK_TYPE, millet_hs_recv);
	millet_register_recv_hook(PKG_TYPE, millet_pkg_recv);
	millet_register_recv_hook(BINDER_ST_TYPE, millet_binder_query_stat);

#ifdef CONFIG_NETFILTER
	ret = nf_register_net_hooks(&init_net, millet_nf_ops,
				    ARRAY_SIZE(millet_nf_ops));
	if (ret)
		pr_warn("sweet_millet: netfilter hooks failed: %d\n", ret);
#endif

	millet_proc_stat = proc_create("millet_stat", 0444, NULL,
				       &millet_stat_fops);
	millet_proc_dir = proc_mkdir("millet", NULL);
	if (millet_proc_dir) {
		millet_proc_dir_stat = proc_create("millet_stat", 0444,
						   millet_proc_dir,
						   &millet_stat_fops);
		millet_proc_dir_ver = proc_create("version", 0444,
						  millet_proc_dir,
						  &millet_version_fops);
	}
	pr_info("sweet_millet: initialized (proto=%d)\n", MILLET_NETLINK_PROTO);
	return 0;
}

static void __exit millet_exit(void)
{
	millet_unregister_recv_hook(HANDSHK_TYPE);
	millet_unregister_recv_hook(PKG_TYPE);
	millet_unregister_recv_hook(BINDER_ST_TYPE);
#ifdef CONFIG_NETFILTER
	nf_unregister_net_hooks(&init_net, millet_nf_ops,
				ARRAY_SIZE(millet_nf_ops));
#endif
	if (millet_nl_sk) {
		netlink_kernel_release(millet_nl_sk);
		WRITE_ONCE(millet_nl_sk, NULL);
	}
	cancel_delayed_work_sync(&millet_hs_online_work);
	cancel_work_sync(&millet_tx_work);
	if (millet_proc_dir_ver)
		proc_remove(millet_proc_dir_ver);
	if (millet_proc_dir_stat)
		proc_remove(millet_proc_dir_stat);
	if (millet_proc_dir)
		proc_remove(millet_proc_dir);
	if (millet_proc_stat)
		proc_remove(millet_proc_stat);
}

module_init(millet_init);
module_exit(millet_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("NETLINK_MILLET protocol 31 driver");
