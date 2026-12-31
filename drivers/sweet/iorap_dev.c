// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/build_bug.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/dcache.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/sched.h>
#include <linux/cred.h>
#include <linux/user_namespace.h>
#include <linux/rcupdate.h>
#include <linux/pid.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/atomic.h>

#include "sweet_hooks.h"

#define IORAP_DEV_NAME		"iorap_dev"

#define LB_COLLECT		0xc1084c01U
#define LB_PREREAD		0xc1084c02U
#define LB_CLEAR		0xc1084c03U
#define LB_FLUSH		0xc1084c04U
#define LB_STOP			0xc1084c05U
#define LB_RECOVERY		0xc1084c06U
#define LB_GET_PREREAD_INFO	0xc1084c07U
#define LB_DO_PREREAD		0xc1084c08U
#define LB_GET_VERSION		0x80044c14U

#define IORAP_PKG_LEN		256
#define IORAP_PATH_LEN		256

#define IORAP_A_UID_OFF		0x004
#define IORAP_A_PKG_OFF		0x00c
#define IORAP_A_SIZE_OFF	0x110
#define IORAP_A_COUNT_OFF	0x118
#define IORAP_A_ENTRIES_OFF	0x130

#define IORAP_B_UID_OFF		0x000
#define IORAP_B_PKG_OFF		0x008
#define IORAP_B_GET_SIZE_OFF	0x108
#define IORAP_B_DO_SIZE_OFF	0x110
#define IORAP_B_COUNT_OFF	0x108
#define IORAP_B_ENTRIES_OFF	0x118

#define IORAP_MAX_PKGS		64
#define IORAP_MAX_FILES		32
#define IORAP_MAX_BITMAP_WORDS	64
#define IORAP_MAX_RA_PAGES	(IORAP_MAX_BITMAP_WORDS * 64)
#define IORAP_RA_CHUNK_PAGES	32
#define IORAP_MAX_BLOB_SIZE	(1U << 20)
#define IORAP_DEFAULT_RA_PAGES	64
#define IORAP_COLLECT_MS	2000
#define IORAP_RING_SIZE		256
#define IORAP_RING_MASK		(IORAP_RING_SIZE - 1)

struct iorap_entry_hdr {
	u64 mtime;
	u64 reserved0;
	u64 reserved1;
	u32 bitmap_bits;
	u32 reserved2;
	char path[IORAP_PATH_LEN];
	u32 bitmap_words;
	u32 reserved3;
} __packed;

struct iorap_file_rec {
	char path[IORAP_PATH_LEN];
	u32 bitmap_bits;
	u32 bitmap_words;
	u64 bitmap[IORAP_MAX_BITMAP_WORDS];
	bool used;
};

struct iorap_pkg_rec {
	u32 uid;
	char pkg[IORAP_PKG_LEN];
	unsigned int file_count;
	bool collected;
	struct iorap_file_rec files[IORAP_MAX_FILES];
	bool used;
};

struct iorap_cmd_req {
	u32 uid;
	u32 pid;
	char pkg[IORAP_PKG_LEN];
} __packed;

struct iorap_sample {
	struct file *filp;
	pgoff_t index;
};

enum iorap_layout {
	IORAP_LAYOUT_A = 1,
	IORAP_LAYOUT_B = 2,
};

static const char iorap_version_str[] = "iorap version: 2.0.0\n";

static DEFINE_MUTEX(iorap_lock);
static struct iorap_pkg_rec iorap_pkgs[IORAP_MAX_PKGS];

static atomic_t iorap_collect_active = ATOMIC_INIT(0);
static atomic_t iorap_collect_uid = ATOMIC_INIT(0);
static int iorap_collect_idx = -1;

static DEFINE_RAW_SPINLOCK(iorap_ring_lock);
static struct iorap_sample iorap_ring[IORAP_RING_SIZE];
static unsigned int iorap_ring_head;
static unsigned int iorap_ring_tail;

static atomic64_t stat_get_calls;
static atomic64_t stat_do_calls;
static atomic64_t stat_cache_hits;
static atomic64_t stat_cache_misses;
static atomic64_t stat_files_ra;
static atomic64_t stat_pages_ra;
static atomic64_t stat_collected_samples;
static atomic64_t stat_collect_cmds;
static atomic64_t stat_stop_cmds;
static atomic64_t stat_clear_cmds;
static atomic64_t stat_errors;

static struct proc_dir_entry *iorap_proc_dir;
static struct proc_dir_entry *iorap_proc_collect;
static struct proc_dir_entry *iorap_proc_preread;

static bool iorap_valid_path(const char *path)
{
	size_t len;

	if (!path || path[0] != '/')
		return false;
	len = strnlen(path, IORAP_PATH_LEN);
	if (len == 0 || len >= IORAP_PATH_LEN)
		return false;
	if (strstr(path, "/../") || (len >= 3 && !strcmp(path + len - 3, "/..")))
		return false;
	return true;
}

static bool iorap_trackable_path(const char *path)
{
	size_t len;

	if (!iorap_valid_path(path))
		return false;
	if (!strncmp(path, "/proc/", 6) ||
	    !strncmp(path, "/sys/", 5) ||
	    !strncmp(path, "/dev/", 5) ||
	    !strncmp(path, "/acct/", 6) ||
	    !strncmp(path, "/debug/", 7) ||
	    !strncmp(path, "/memfd:", 7) ||
	    !strncmp(path, "/anon_inode:", 12))
		return false;
	len = strnlen(path, IORAP_PATH_LEN);
	if (len >= 10 && !strcmp(path + len - 10, " (deleted)"))
		return false;
	return true;
}

static void iorap_mark_range(struct iorap_file_rec *rec, u32 start_p, u32 nr_p)
{
	u32 end_p, words, b;

	if (start_p >= IORAP_MAX_RA_PAGES || !nr_p)
		return;
	if (nr_p > IORAP_MAX_RA_PAGES - start_p)
		nr_p = IORAP_MAX_RA_PAGES - start_p;
	end_p = start_p + nr_p;
	words = (end_p + 63) / 64;
	if (words > IORAP_MAX_BITMAP_WORDS)
		words = IORAP_MAX_BITMAP_WORDS;
	if (words > rec->bitmap_words)
		rec->bitmap_words = words;
	if (end_p > rec->bitmap_bits)
		rec->bitmap_bits = end_p;
	for (b = start_p; b < end_p; b++)
		rec->bitmap[b >> 6] |= 1ULL << (b & 63);
}

static struct iorap_file_rec *iorap_get_file_slot(struct iorap_pkg_rec *rec,
						  const char *path)
{
	int i;

	for (i = 0; i < IORAP_MAX_FILES; i++) {
		if (rec->files[i].used &&
		    !strncmp(rec->files[i].path, path, IORAP_PATH_LEN))
			return &rec->files[i];
	}
	for (i = 0; i < IORAP_MAX_FILES; i++) {
		if (!rec->files[i].used) {
			struct iorap_file_rec *slot = &rec->files[i];

			memset(slot, 0, sizeof(*slot));
			strlcpy(slot->path, path, IORAP_PATH_LEN);
			slot->used = true;
			rec->file_count++;
			return slot;
		}
	}
	return NULL;
}

static void iorap_collect_work_fn(struct work_struct *work)
{
	struct iorap_sample sample;
	char *pathbuf;
	unsigned long flags;

	pathbuf = kmalloc(PATH_MAX, GFP_KERNEL);

	for (;;) {
		struct iorap_file_rec *slot;
		struct inode *inode;
		char *p;
		int idx;

		raw_spin_lock_irqsave(&iorap_ring_lock, flags);
		if (iorap_ring_head != iorap_ring_tail) {
			sample = iorap_ring[iorap_ring_tail & IORAP_RING_MASK];
			iorap_ring_tail++;
		} else {
			sample.filp = NULL;
		}
		raw_spin_unlock_irqrestore(&iorap_ring_lock, flags);

		if (!sample.filp)
			break;

		inode = file_inode(sample.filp);
		if (pathbuf && inode && S_ISREG(inode->i_mode) &&
		    sample.index < IORAP_MAX_RA_PAGES) {
			p = d_path(&sample.filp->f_path, pathbuf, PATH_MAX);
			if (!IS_ERR(p) && iorap_trackable_path(p)) {
				mutex_lock(&iorap_lock);
				idx = iorap_collect_idx;
				if (idx >= 0 && idx < IORAP_MAX_PKGS &&
				    iorap_pkgs[idx].used) {
					slot = iorap_get_file_slot(&iorap_pkgs[idx], p);
					if (slot) {
						iorap_mark_range(slot,
								 (u32)sample.index, 1);
						atomic64_inc(&stat_collected_samples);
					}
				}
				mutex_unlock(&iorap_lock);
			}
		}

		fput(sample.filp);
	}

	kfree(pathbuf);
}

static DECLARE_WORK(iorap_collect_work, iorap_collect_work_fn);

static void iorap_collect_finish_fn(struct work_struct *work)
{
	int idx;

	atomic_set(&iorap_collect_active, 0);
	flush_work(&iorap_collect_work);

	mutex_lock(&iorap_lock);
	idx = iorap_collect_idx;
	if (idx >= 0 && idx < IORAP_MAX_PKGS && iorap_pkgs[idx].used)
		iorap_pkgs[idx].collected = true;
	iorap_collect_idx = -1;
	mutex_unlock(&iorap_lock);
}

static DECLARE_DELAYED_WORK(iorap_collect_finish_work, iorap_collect_finish_fn);

void sweet_iorap_record_page(struct file *filp, pgoff_t index)
{
	unsigned long flags;
	struct inode *inode;

	if (likely(!atomic_read(&iorap_collect_active)))
		return;
	if (!filp || index >= IORAP_MAX_RA_PAGES)
		return;
	if (current_uid().val != (uid_t)atomic_read(&iorap_collect_uid))
		return;
	inode = file_inode(filp);
	if (!inode || !S_ISREG(inode->i_mode))
		return;
	if (!get_file_rcu(filp))
		return;

	raw_spin_lock_irqsave(&iorap_ring_lock, flags);
	if ((iorap_ring_head - iorap_ring_tail) >= IORAP_RING_SIZE) {
		raw_spin_unlock_irqrestore(&iorap_ring_lock, flags);
		fput(filp);
		return;
	}
	iorap_ring[iorap_ring_head & IORAP_RING_MASK].filp = filp;
	iorap_ring[iorap_ring_head & IORAP_RING_MASK].index = index;
	iorap_ring_head++;
	raw_spin_unlock_irqrestore(&iorap_ring_lock, flags);

	queue_work(system_unbound_wq, &iorap_collect_work);
}

static enum iorap_layout iorap_detect_layout(const u32 hdr[3])
{
	if (hdr[0] && !hdr[1])
		return IORAP_LAYOUT_B;
	if (!hdr[0] && hdr[1] && !hdr[2])
		return IORAP_LAYOUT_A;
	return 0;
}

static int iorap_read_req_hdr(void __user *up, enum iorap_layout *layout_out,
			      u32 *uid_out, char pkg_out[IORAP_PKG_LEN])
{
	u32 hdr[3];
	enum iorap_layout layout;
	size_t uid_off, pkg_off;

	if (copy_from_user(hdr, up, sizeof(hdr)))
		return -EFAULT;

	layout = iorap_detect_layout(hdr);
	if (!layout)
		return -EOPNOTSUPP;

	uid_off = (layout == IORAP_LAYOUT_A) ? IORAP_A_UID_OFF : IORAP_B_UID_OFF;
	pkg_off = (layout == IORAP_LAYOUT_A) ? IORAP_A_PKG_OFF : IORAP_B_PKG_OFF;

	if (copy_from_user(uid_out, (u8 __user *)up + uid_off, sizeof(*uid_out)))
		return -EFAULT;
	if (copy_from_user(pkg_out, (u8 __user *)up + pkg_off, IORAP_PKG_LEN))
		return -EFAULT;
	pkg_out[IORAP_PKG_LEN - 1] = '\0';

	*layout_out = layout;
	return 0;
}

static struct iorap_pkg_rec *iorap_find_pkg(u32 uid, const char *pkg,
					    bool alloc, int *idx_out)
{
	int i, free_idx = -1;

	for (i = 0; i < IORAP_MAX_PKGS; i++) {
		if (!iorap_pkgs[i].used) {
			if (free_idx < 0)
				free_idx = i;
			continue;
		}
		if (!strncmp(iorap_pkgs[i].pkg, pkg, IORAP_PKG_LEN) &&
		    (!uid || !iorap_pkgs[i].uid || iorap_pkgs[i].uid == uid)) {
			if (idx_out)
				*idx_out = i;
			return &iorap_pkgs[i];
		}
	}
	if (!alloc || free_idx < 0)
		return NULL;

	memset(&iorap_pkgs[free_idx], 0, sizeof(iorap_pkgs[free_idx]));
	iorap_pkgs[free_idx].used = true;
	iorap_pkgs[free_idx].uid = uid;
	strlcpy(iorap_pkgs[free_idx].pkg, pkg, IORAP_PKG_LEN);
	if (idx_out)
		*idx_out = free_idx;
	return &iorap_pkgs[free_idx];
}

static void iorap_start_collect(int idx, u32 uid)
{
	if (uid < 10000 || atomic_read(&iorap_collect_active))
		return;
	iorap_collect_idx = idx;
	atomic_set(&iorap_collect_uid, (int)uid);
	atomic_set(&iorap_collect_active, 1);
	mod_delayed_work(system_unbound_wq, &iorap_collect_finish_work,
			 msecs_to_jiffies(IORAP_COLLECT_MS));
}

static size_t iorap_calc_blob_size(const struct iorap_pkg_rec *rec,
				   enum iorap_layout layout)
{
	size_t total;
	int i;

	if (!rec || !rec->file_count || !rec->collected)
		return 0;

	total = (layout == IORAP_LAYOUT_A) ?
		IORAP_A_ENTRIES_OFF : IORAP_B_ENTRIES_OFF;

	for (i = 0; i < IORAP_MAX_FILES; i++) {
		const struct iorap_file_rec *f = &rec->files[i];

		if (!f->used || !f->bitmap_words)
			continue;
		total += sizeof(struct iorap_entry_hdr) +
			 (size_t)f->bitmap_words * sizeof(u64);
	}
	if (total > IORAP_MAX_BLOB_SIZE)
		return 0;
	return total;
}

static int iorap_do_file_readahead(const struct iorap_file_rec *rec,
				   struct iorap_entry_hdr *hdr,
				   u64 *bitmap)
{
	struct file *filp;
	struct inode *inode;
	struct address_space *mapping;
	loff_t isize;
	u32 file_pages, words, b, run_start, run_len, ra_total = 0;

	if (!iorap_valid_path(rec->path))
		return -EINVAL;

	filp = filp_open(rec->path, O_RDONLY, 0);
	if (IS_ERR(filp))
		return PTR_ERR(filp);

	inode = file_inode(filp);
	mapping = filp->f_mapping;
	if (!inode || !mapping || !S_ISREG(inode->i_mode)) {
		filp_close(filp, NULL);
		return -EINVAL;
	}

	isize = i_size_read(inode);
	if (isize <= 0) {
		filp_close(filp, NULL);
		return -ENODATA;
	}

	file_pages = (u32)((isize + PAGE_SIZE - 1) >> PAGE_SHIFT);
	words = min_t(u32, rec->bitmap_words, IORAP_MAX_BITMAP_WORDS);
	memset(bitmap, 0, (size_t)words * sizeof(u64));

	b = 0;
	while (b < rec->bitmap_bits && b < file_pages && b < words * 64) {
		if (!(rec->bitmap[b >> 6] & (1ULL << (b & 63)))) {
			b++;
			continue;
		}
		run_start = b;
		while (b < rec->bitmap_bits && b < file_pages && b < words * 64 &&
		       (rec->bitmap[b >> 6] & (1ULL << (b & 63))))
			b++;
		run_len = b - run_start;
		while (run_len > 0) {
			u32 chunk = min_t(u32, run_len, IORAP_RA_CHUNK_PAGES);

			force_page_cache_readahead(mapping, filp,
						   (pgoff_t)run_start, chunk);
			run_start += chunk;
			run_len -= chunk;
			ra_total += chunk;
		}
	}

	for (b = 0; b < words; b++)
		bitmap[b] = rec->bitmap[b];

	memset(hdr, 0, sizeof(*hdr));
	hdr->mtime = (u64)inode->i_mtime.tv_sec;
	hdr->bitmap_bits = min_t(u32, rec->bitmap_bits, file_pages);
	strlcpy(hdr->path, rec->path, sizeof(hdr->path));
	hdr->bitmap_words = words;

	filp_close(filp, NULL);

	atomic64_inc(&stat_files_ra);
	atomic64_add(ra_total, &stat_pages_ra);
	return 0;
}

static int iorap_read_cmd_req(void __user *up, struct iorap_cmd_req *req)
{
	if (copy_from_user(req, up, sizeof(*req)))
		return -EFAULT;
	req->pkg[IORAP_PKG_LEN - 1] = '\0';
	if (!req->uid && req->pid) {
		struct task_struct *t;

		rcu_read_lock();
		t = find_task_by_vpid((pid_t)req->pid);
		if (t)
			req->uid = from_kuid_munged(&init_user_ns,
						    __task_cred(t)->uid);
		rcu_read_unlock();
	}
	return 0;
}

static void iorap_finish_active_collect(void)
{
	int idx;

	atomic_set(&iorap_collect_active, 0);
	flush_work(&iorap_collect_work);

	mutex_lock(&iorap_lock);
	idx = iorap_collect_idx;
	if (idx >= 0 && idx < IORAP_MAX_PKGS && iorap_pkgs[idx].used)
		iorap_pkgs[idx].collected = true;
	iorap_collect_idx = -1;
	mutex_unlock(&iorap_lock);
}

static long iorap_handle_collect(void __user *up)
{
	struct iorap_cmd_req req;
	struct iorap_pkg_rec *rec;
	int idx = -1, ret;

	ret = iorap_read_cmd_req(up, &req);
	if (ret)
		return ret;
	if (!req.pkg[0] || req.uid < 10000)
		return 0;

	atomic64_inc(&stat_collect_cmds);
	if (atomic_read(&iorap_collect_active) &&
	    (u32)atomic_read(&iorap_collect_uid) == req.uid) {
		mod_delayed_work(system_unbound_wq,
				 &iorap_collect_finish_work,
				 msecs_to_jiffies(IORAP_COLLECT_MS));
		return 0;
	}
	if (atomic_read(&iorap_collect_active)) {
		cancel_delayed_work_sync(&iorap_collect_finish_work);
		iorap_finish_active_collect();
	}

	mutex_lock(&iorap_lock);
	rec = iorap_find_pkg(req.uid, req.pkg, true, &idx);
	if (rec && !rec->collected)
		iorap_start_collect(idx, req.uid);
	mutex_unlock(&iorap_lock);
	return 0;
}

static long iorap_handle_stop(void __user *up)
{
	struct iorap_cmd_req req;
	int ret;

	ret = iorap_read_cmd_req(up, &req);
	if (ret)
		return ret;

	atomic64_inc(&stat_stop_cmds);
	if (atomic_read(&iorap_collect_active) &&
	    (!req.uid || (u32)atomic_read(&iorap_collect_uid) == req.uid)) {
		cancel_delayed_work_sync(&iorap_collect_finish_work);
		iorap_finish_active_collect();
	}
	return 0;
}

static long iorap_handle_clear(void __user *up)
{
	struct iorap_cmd_req req;
	int i, ret;

	ret = iorap_read_cmd_req(up, &req);
	if (ret)
		return ret;

	atomic64_inc(&stat_clear_cmds);
	mutex_lock(&iorap_lock);
	for (i = 0; i < IORAP_MAX_PKGS; i++) {
		if (iorap_pkgs[i].used &&
		    !strncmp(iorap_pkgs[i].pkg, req.pkg, IORAP_PKG_LEN)) {
			if (iorap_collect_idx == i) {
				atomic_set(&iorap_collect_active, 0);
				iorap_collect_idx = -1;
			}
			memset(&iorap_pkgs[i], 0, sizeof(iorap_pkgs[i]));
			break;
		}
	}
	mutex_unlock(&iorap_lock);
	return 0;
}


static long iorap_handle_get_info(void __user *up)
{
	enum iorap_layout layout;
	char pkg[IORAP_PKG_LEN];
	u32 uid = 0;
	u64 size = 0;
	size_t size_off;
	struct iorap_pkg_rec *rec;
	int idx = -1, ret;

	atomic64_inc(&stat_get_calls);
	ret = iorap_read_req_hdr(up, &layout, &uid, pkg);
	if (ret) {
		atomic64_inc(&stat_errors);
		return ret;
	}

	mutex_lock(&iorap_lock);
	rec = iorap_find_pkg(uid, pkg, false, &idx);
	if (!rec) {
		rec = iorap_find_pkg(uid, pkg, true, &idx);
		if (rec)
			iorap_start_collect(idx, uid);
	} else if (!rec->collected) {
		iorap_start_collect(idx, uid);
	}
	size = iorap_calc_blob_size(rec, layout);
	mutex_unlock(&iorap_lock);

	if (size)
		atomic64_inc(&stat_cache_hits);
	else
		atomic64_inc(&stat_cache_misses);

	size_off = (layout == IORAP_LAYOUT_A) ?
		   IORAP_A_SIZE_OFF : IORAP_B_GET_SIZE_OFF;
	if (copy_to_user((u8 __user *)up + size_off, &size, sizeof(size)))
		return -EFAULT;
	return 0;
}

static long iorap_handle_preread_cmd(void __user *up)
{
	struct iorap_cmd_req req;
	struct iorap_pkg_rec *rec;
	struct iorap_file_rec *files_copy;
	struct iorap_entry_hdr hdr;
	u64 *bitmap;
	int i, ret;

	ret = iorap_read_cmd_req(up, &req);
	if (ret)
		return ret;
	if (!req.pkg[0])
		return 0;

	files_copy = kvzalloc(sizeof(*files_copy) * IORAP_MAX_FILES, GFP_KERNEL);
	bitmap = kzalloc(sizeof(u64) * IORAP_MAX_BITMAP_WORDS, GFP_KERNEL);
	if (!files_copy || !bitmap) {
		kvfree(files_copy);
		kfree(bitmap);
		return -ENOMEM;
	}

	mutex_lock(&iorap_lock);
	rec = iorap_find_pkg(req.uid, req.pkg, false, NULL);
	if (!rec || !rec->file_count || !rec->collected) {
		mutex_unlock(&iorap_lock);
		kvfree(files_copy);
		kfree(bitmap);
		return 0;
	}
	memcpy(files_copy, rec->files, sizeof(*files_copy) * IORAP_MAX_FILES);
	mutex_unlock(&iorap_lock);

	for (i = 0; i < IORAP_MAX_FILES; i++) {
		if (!files_copy[i].used || !files_copy[i].bitmap_words)
			continue;
		iorap_do_file_readahead(&files_copy[i], &hdr, bitmap);
	}

	kvfree(files_copy);
	kfree(bitmap);
	return 0;
}

static long iorap_handle_do_preread(void __user *up)
{
	enum iorap_layout layout;
	char pkg[IORAP_PKG_LEN];
	u32 uid = 0;
	u64 user_size = 0;
	size_t size_off, count_off, entries_off, need_size, pos;
	u32 count = 0;
	struct iorap_pkg_rec *rec;
	struct iorap_file_rec *files_copy;
	u8 *blob = NULL;
	int i, ret = 0;

	atomic64_inc(&stat_do_calls);
	ret = iorap_read_req_hdr(up, &layout, &uid, pkg);
	if (ret) {
		atomic64_inc(&stat_errors);
		return ret;
	}

	size_off = (layout == IORAP_LAYOUT_A) ?
		   IORAP_A_SIZE_OFF : IORAP_B_DO_SIZE_OFF;
	count_off = (layout == IORAP_LAYOUT_A) ?
		    IORAP_A_COUNT_OFF : IORAP_B_COUNT_OFF;
	entries_off = (layout == IORAP_LAYOUT_A) ?
		      IORAP_A_ENTRIES_OFF : IORAP_B_ENTRIES_OFF;

	if (copy_from_user(&user_size, (u8 __user *)up + size_off,
			   sizeof(user_size)))
		return -EFAULT;
	if (user_size < entries_off || user_size > IORAP_MAX_BLOB_SIZE)
		return -EINVAL;

	files_copy = kvzalloc(sizeof(*files_copy) * IORAP_MAX_FILES, GFP_KERNEL);
	if (!files_copy)
		return -ENOMEM;

	mutex_lock(&iorap_lock);
	rec = iorap_find_pkg(uid, pkg, false, NULL);
	if (!rec || !rec->file_count || !rec->collected) {
		mutex_unlock(&iorap_lock);
		kvfree(files_copy);
		return -ENODATA;
	}
	need_size = iorap_calc_blob_size(rec, layout);
	memcpy(files_copy, rec->files, sizeof(*files_copy) * IORAP_MAX_FILES);
	mutex_unlock(&iorap_lock);

	if (!need_size || user_size < need_size) {
		kvfree(files_copy);
		return -ENOSPC;
	}

	blob = kvzalloc((size_t)user_size, GFP_KERNEL);
	if (!blob) {
		kvfree(files_copy);
		return -ENOMEM;
	}

	blob[0] = 0;
	pos = entries_off;

	for (i = 0; i < IORAP_MAX_FILES; i++) {
		struct iorap_entry_hdr *hdr;
		u64 *bitmap;
		size_t esize;

		if (!files_copy[i].used || !files_copy[i].bitmap_words)
			continue;

		esize = sizeof(*hdr) +
			(size_t)files_copy[i].bitmap_words * sizeof(u64);
		if (pos + esize > user_size)
			break;

		hdr = (struct iorap_entry_hdr *)(blob + pos);
		bitmap = (u64 *)(blob + pos + sizeof(*hdr));
		if (iorap_do_file_readahead(&files_copy[i], hdr, bitmap) == 0) {
			pos += esize;
			count++;
		} else {
			memset(blob + pos, 0, esize);
			atomic64_inc(&stat_errors);
		}
	}

	memcpy(blob + count_off, &count, sizeof(count));

	if (copy_to_user(up, blob, pos))
		ret = -EFAULT;

	kvfree(blob);
	kvfree(files_copy);
	return ret;
}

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

static int iorap_preread_show(struct seq_file *m, void *v)
{
	int i, j;

	seq_printf(m, "get_calls: %lld\n", atomic64_read(&stat_get_calls));
	seq_printf(m, "do_calls: %lld\n", atomic64_read(&stat_do_calls));
	seq_printf(m, "cache_hits: %lld\n", atomic64_read(&stat_cache_hits));
	seq_printf(m, "cache_misses: %lld\n", atomic64_read(&stat_cache_misses));
	seq_printf(m, "collected_samples: %lld\n",
		   atomic64_read(&stat_collected_samples));
	seq_printf(m, "collect_cmds: %lld\n",
		   atomic64_read(&stat_collect_cmds));
	seq_printf(m, "stop_cmds: %lld\n",
		   atomic64_read(&stat_stop_cmds));
	seq_printf(m, "clear_cmds: %lld\n",
		   atomic64_read(&stat_clear_cmds));
	seq_printf(m, "files_readahead: %lld\n", atomic64_read(&stat_files_ra));
	seq_printf(m, "pages_readahead: %lld\n", atomic64_read(&stat_pages_ra));
	seq_printf(m, "errors: %lld\n", atomic64_read(&stat_errors));

	mutex_lock(&iorap_lock);
	for (i = 0; i < IORAP_MAX_PKGS; i++) {
		const struct iorap_pkg_rec *rec = &iorap_pkgs[i];

		if (!rec->used)
			continue;
		seq_printf(m, "pkg uid=%u name=%s files=%u collected=%d\n",
			   rec->uid, rec->pkg, rec->file_count,
			   rec->collected ? 1 : 0);
		for (j = 0; j < IORAP_MAX_FILES; j++) {
			const struct iorap_file_rec *f = &rec->files[j];

			if (!f->used)
				continue;
			seq_printf(m, "  file bits=%u words=%u path=%s\n",
				   f->bitmap_bits, f->bitmap_words, f->path);
		}
	}
	mutex_unlock(&iorap_lock);
	return 0;
}

static int iorap_preread_open(struct inode *inode, struct file *file)
{
	return single_open(file, iorap_preread_show, NULL);
}

static ssize_t iorap_preread_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	char buf[600];
	char cmd[16], pkg[IORAP_PKG_LEN], path[IORAP_PATH_LEN];
	u32 uid = 0, start_p = 0, nr_p = IORAP_DEFAULT_RA_PAGES;
	int n, i;

	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (count > 0 && buf[count - 1] == '\n')
		buf[count - 1] = '\0';

	if (!strcmp(buf, "clear")) {
		mutex_lock(&iorap_lock);
		memset(iorap_pkgs, 0, sizeof(iorap_pkgs));
		mutex_unlock(&iorap_lock);
		return count;
	}

	n = sscanf(buf, "%15s %255s", cmd, pkg);
	if (n == 2 && !strcmp(cmd, "del")) {
		mutex_lock(&iorap_lock);
		for (i = 0; i < IORAP_MAX_PKGS; i++) {
			if (iorap_pkgs[i].used &&
			    !strncmp(iorap_pkgs[i].pkg, pkg, IORAP_PKG_LEN)) {
				memset(&iorap_pkgs[i], 0, sizeof(iorap_pkgs[i]));
				break;
			}
		}
		mutex_unlock(&iorap_lock);
		return count;
	}

	n = sscanf(buf, "%15s %u %255s %255s %u %u",
		   cmd, &uid, pkg, path, &start_p, &nr_p);
	if (n >= 4 && !strcmp(cmd, "add")) {
		struct iorap_pkg_rec *rec;
		struct iorap_file_rec *slot;

		if (!iorap_valid_path(path))
			return -EINVAL;
		if (!nr_p)
			nr_p = IORAP_DEFAULT_RA_PAGES;

		mutex_lock(&iorap_lock);
		rec = iorap_find_pkg(uid, pkg, true, NULL);
		if (!rec) {
			mutex_unlock(&iorap_lock);
			return -ENOSPC;
		}
		slot = iorap_get_file_slot(rec, path);
		if (!slot) {
			mutex_unlock(&iorap_lock);
			return -ENOSPC;
		}
		iorap_mark_range(slot, start_p, nr_p);
		rec->collected = true;
		mutex_unlock(&iorap_lock);
		return count;
	}

	return -EINVAL;
}

static const struct file_operations iorap_preread_fops = {
	.owner		= THIS_MODULE,
	.open		= iorap_preread_open,
	.read		= seq_read,
	.write		= iorap_preread_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static long iorap_dev_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	switch (cmd) {
	case LB_GET_VERSION: {
		u32 ver = 0x00020000;

		if (copy_to_user((void __user *)arg, &ver, sizeof(ver)))
			return -EFAULT;
		return 0;
	}
	case LB_COLLECT:
		return iorap_handle_collect((void __user *)arg);
	case LB_PREREAD:
		return iorap_handle_preread_cmd((void __user *)arg);
	case LB_CLEAR:
		return iorap_handle_clear((void __user *)arg);
	case LB_FLUSH:
		flush_work(&iorap_collect_work);
		return 0;
	case LB_STOP:
		return iorap_handle_stop((void __user *)arg);
	case LB_RECOVERY:
		cancel_delayed_work_sync(&iorap_collect_finish_work);
		iorap_finish_active_collect();
		return 0;
	case LB_GET_PREREAD_INFO:
		return iorap_handle_get_info((void __user *)arg);
	case LB_DO_PREREAD:
		return iorap_handle_do_preread((void __user *)arg);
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

static const struct file_operations iorap_dev_fops = {
	.owner		= THIS_MODULE,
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

	BUILD_BUG_ON(sizeof(struct iorap_cmd_req) != 0x108);
	BUILD_BUG_ON(sizeof(struct iorap_entry_hdr) != 0x128);
	BUILD_BUG_ON(offsetof(struct iorap_entry_hdr, mtime) != 0x00);
	BUILD_BUG_ON(offsetof(struct iorap_entry_hdr, bitmap_bits) != 0x18);
	BUILD_BUG_ON(offsetof(struct iorap_entry_hdr, path) != 0x20);
	BUILD_BUG_ON(offsetof(struct iorap_entry_hdr, bitmap_words) != 0x120);

	iorap_proc_dir = proc_mkdir("iorap_node", NULL);
	if (iorap_proc_dir) {
		iorap_proc_collect = proc_create("collect", 0444,
						 iorap_proc_dir,
						 &iorap_collect_fops);
		iorap_proc_preread = proc_create("preread", 0644,
						 iorap_proc_dir,
						 &iorap_preread_fops);
	}

	ret = misc_register(&iorap_misc_dev);
	if (ret) {
		if (iorap_proc_preread)
			proc_remove(iorap_proc_preread);
		if (iorap_proc_collect)
			proc_remove(iorap_proc_collect);
		if (iorap_proc_dir)
			proc_remove(iorap_proc_dir);
		return ret;
	}
	pr_info("sweet_iorap: registered /dev/%s\n", IORAP_DEV_NAME);
	return 0;
}

static void __exit iorap_dev_exit(void)
{
	atomic_set(&iorap_collect_active, 0);
	cancel_delayed_work_sync(&iorap_collect_finish_work);
	cancel_work_sync(&iorap_collect_work);
	misc_deregister(&iorap_misc_dev);
	if (iorap_proc_preread)
		proc_remove(iorap_proc_preread);
	if (iorap_proc_collect)
		proc_remove(iorap_proc_collect);
	if (iorap_proc_dir)
		proc_remove(iorap_proc_dir);
}

module_init(iorap_dev_init);
module_exit(iorap_dev_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("iorap_dev launch_boost preread driver");
