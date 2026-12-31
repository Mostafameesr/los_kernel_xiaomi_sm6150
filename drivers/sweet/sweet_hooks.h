/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SWEET_HOOKS_H
#define _SWEET_HOOKS_H

#include <linux/types.h>

struct file;
struct task_struct;

enum sweet_millet_binder_stat_reason {
	SWEET_BINDER_IN_IDLE = 0,
	SWEET_BINDER_IN_BUSY = 1,
	SWEET_BINDER_THREAD_IN_BUSY = 2,
	SWEET_BINDER_PROC_IN_BUSY = 3,
	SWEET_BINDER_IN_TRANSACTION = 4,
};

#ifdef CONFIG_SWEET_MILLET
void sweet_millet_binder_trans(int reply, int target_pid, u32 target_uid,
			       bool target_frozen, int caller_pid,
			       int caller_tid, u32 caller_uid,
			       size_t buf_size, size_t free_async,
			       u32 tr_flags, u32 code);
void sweet_millet_binder_overflow(int target_pid, u32 target_uid,
				  bool target_frozen, int caller_pid,
				  int caller_tid, u32 caller_uid,
				  u32 tr_flags, u32 code);
void sweet_millet_binder_wait4(int target_pid, u32 target_uid,
			       int caller_pid, int caller_tid, u32 caller_uid,
			       u32 tr_flags, u32 code);
int sweet_millet_binder_stat(u32 target_uid, int *out_pid, int *out_tid,
			     u32 *out_reason);
void sweet_millet_sig_notify(int sig, struct task_struct *killer,
			     struct task_struct *dst);
#else
static inline void sweet_millet_binder_trans(int reply, int target_pid,
					     u32 target_uid,
					     bool target_frozen,
					     int caller_pid, int caller_tid,
					     u32 caller_uid, size_t buf_size,
					     size_t free_async, u32 tr_flags,
					     u32 code)
{
}
static inline void sweet_millet_binder_overflow(int target_pid, u32 target_uid,
						bool target_frozen,
						int caller_pid, int caller_tid,
						u32 caller_uid, u32 tr_flags,
						u32 code)
{
}
static inline void sweet_millet_binder_wait4(int target_pid, u32 target_uid,
					     int caller_pid, int caller_tid,
					     u32 caller_uid, u32 tr_flags,
					     u32 code)
{
}
static inline int sweet_millet_binder_stat(u32 target_uid, int *out_pid,
					   int *out_tid, u32 *out_reason)
{
	return 0;
}
static inline void sweet_millet_sig_notify(int sig,
					   struct task_struct *killer,
					   struct task_struct *dst)
{
}
#endif

#ifdef CONFIG_SWEET_IORAP
void sweet_iorap_record_page(struct file *filp, pgoff_t index);
#else
static inline void sweet_iorap_record_page(struct file *filp, pgoff_t index)
{
}
#endif

#endif /* _SWEET_HOOKS_H */
