// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS File Read Record (FRR) observability module for SM8250 Linux 6.18.
 *
 * Ported from OnePlus 16 SM8975 (b1a6ffbf) with mm_osvelte decoupled,
 * native 6.18 file_user_path() support, separated mutex/spinlock locking,
 * on-demand buffer allocation, and bounded session watchdog cleanup.
 *
 * Copyright (C) 2019-2025 OPLUS Mobile Comm Corp., Ltd.
 */

#define pr_fmt(fmt) "frr: " fmt

#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/errno.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/jump_label.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <trace/hooks/mm.h>

#define FRR_FILEPATH_STR_MAX		256U
#define FRR_PROC_CMD_BUF_MAX		128U
#define FRR_FORMAT_MAGIC		0x4D414749434E554DULL /* "MAGICNUM" */
#define FRR_RECORD_MIN			1024U
#define FRR_RECORD_DEFAULT		(96U * 1024U)
#define FRR_RECORD_MAX			(96U * 1024U)
#define FRR_FORMAT_BUF_MIN		(64U * 1024U)
#define FRR_FORMAT_BUF_DEFAULT		(2U * 1024U * 1024U)
#define FRR_FORMAT_BUF_MAX		(2U * 1024U * 1024U)
#define FRR_SYSTEM_GID			1000U
#define FRR_TIMEOUT_DEFAULT_SEC		30U
#define FRR_TIMEOUT_MAX_SEC		300U

static bool enable = true;
module_param(enable, bool, 0444);

static unsigned int max_records = FRR_RECORD_DEFAULT;
module_param(max_records, uint, 0444);

static unsigned int format_buf_size = FRR_FORMAT_BUF_DEFAULT;
module_param(format_buf_size, uint, 0444);

static unsigned int session_timeout_sec = FRR_TIMEOUT_DEFAULT_SEC;
module_param(session_timeout_sec, uint, 0644);

enum io_monitor_status {
	IO_MONITOR_STATUS_INIT = 0,
	IO_MONITOR_STATUS_START = 1,
	IO_MONITOR_STATUS_STOP = 2,
	IO_MONITOR_STATUS_FINISH = 3,
	IO_MONITOR_STATUS_FINISHED = 4,
	IO_MONITOR_STATUS_RESET = 5,
	IO_MONITOR_STATUS_UNKNOWN = 6,
};

struct frr_io_info {
	struct file *file;
	struct inode *inode;
	pgoff_t offset;
	pgoff_t size;
	bool valid;
};

struct frr_io_monitor {
	struct mutex ctl_lock;		/* Serializes proc control, read, reset */
	spinlock_t rec_lock;		/* Protects active hot-path appends */
	enum io_monitor_status status;
	pid_t tgid;
	struct frr_io_info *r_buf;
	unsigned int r_cur;
	unsigned int r_max;
	bool should_fput;
	char *format_buf;
	unsigned int format_buf_size;
	unsigned int format_buf_cur;
	u64 session_gen;
	u64 armed_gen;
	struct delayed_work timeout_work;
};

static DEFINE_STATIC_KEY_FALSE(frr_recording_active);
static struct frr_io_monitor *g_read_monitor;
static struct proc_dir_entry *g_frr_proc_entry;
static bool g_hooks_registered;

static int frr_io_info_cmp(const void *a, const void *b)
{
	const struct frr_io_info *ia = a;
	const struct frr_io_info *ib = b;

	if ((uintptr_t)ia->inode > (uintptr_t)ib->inode)
		return 1;
	if ((uintptr_t)ia->inode < (uintptr_t)ib->inode)
		return -1;
	if (ia->offset > ib->offset)
		return 1;
	if (ia->offset < ib->offset)
		return -1;
	return 0;
}

static void frr_io_info_swap(void *a, void *b, int size)
{
	struct frr_io_info tmp;
	struct frr_io_info *ia = a;
	struct frr_io_info *ib = b;

	tmp = *ia;
	*ia = *ib;
	*ib = tmp;
}

static void frr_buffer_compact(struct frr_io_monitor *mon)
{
	struct frr_io_info *pre;
	unsigned int i;

	if (!mon->r_buf || mon->r_cur <= 1)
		return;

	sort(mon->r_buf, mon->r_cur, sizeof(struct frr_io_info),
	     frr_io_info_cmp, frr_io_info_swap);

	pre = &mon->r_buf[0];
	for (i = 1; i < mon->r_cur; i++) {
		struct frr_io_info *cur = &mon->r_buf[i];
		pgoff_t pre_end, cur_end;

		if (cur->inode != pre->inode) {
			pre = cur;
			continue;
		}
		if (check_add_overflow(pre->offset, pre->size, &pre_end) ||
		    check_add_overflow(cur->offset, cur->size, &cur_end)) {
			pre = cur;
			continue;
		}

		if (pre_end < cur->offset) {
			pre = cur;
		} else {
			if (cur_end > pre_end)
				pre->size = cur_end - pre->offset;
			cur->valid = false;
		}
	}
}

static void frr_buffer_put_files(struct frr_io_monitor *mon)
{
	unsigned int i;

	if (!mon->should_fput)
		return;
	if (mon->r_buf) {
		for (i = 0; i < mon->r_cur; i++) {
			if (mon->r_buf[i].file) {
				fput(mon->r_buf[i].file);
				mon->r_buf[i].file = NULL;
			}
		}
	}
	mon->should_fput = false;
}

static void frr_release_raw_buf(struct frr_io_monitor *mon)
{
	frr_buffer_put_files(mon);
	vfree(mon->r_buf);
	mon->r_buf = NULL;
	mon->r_cur = 0;
}

static void frr_release_format_buf(struct frr_io_monitor *mon)
{
	vfree(mon->format_buf);
	mon->format_buf = NULL;
	mon->format_buf_cur = 0;
}

/*
 * Must be called under mon->ctl_lock. Stops hot-path recording under rec_lock
 * before disabling the static key so no concurrent record can slip in.
 */
static void frr_stop_recording_locked(struct frr_io_monitor *mon,
				      enum io_monitor_status next_status)
{
	bool was_started = false;

	spin_lock(&mon->rec_lock);
	if (mon->status == IO_MONITOR_STATUS_START)
		was_started = true;
	mon->status = next_status;
	spin_unlock(&mon->rec_lock);

	if (was_started)
		static_branch_disable(&frr_recording_active);
}

static void frr_arm_watchdog_locked(struct frr_io_monitor *mon)
{
	unsigned int sec = READ_ONCE(session_timeout_sec);

	if (!sec)
		return;
	if (sec > FRR_TIMEOUT_MAX_SEC)
		sec = FRR_TIMEOUT_MAX_SEC;
	mon->armed_gen = mon->session_gen;
	mod_delayed_work(system_wq, &mon->timeout_work,
			 msecs_to_jiffies(sec * MSEC_PER_SEC));
}

static void frr_cancel_watchdog_locked(struct frr_io_monitor *mon)
{
	mon->armed_gen = 0;
	cancel_delayed_work(&mon->timeout_work);
}

static void frr_reset_locked(struct frr_io_monitor *mon,
			     enum io_monitor_status next_status)
{
	mon->session_gen++;
	frr_cancel_watchdog_locked(mon);
	frr_stop_recording_locked(mon, next_status);
	frr_release_raw_buf(mon);
	frr_release_format_buf(mon);
	WRITE_ONCE(mon->tgid, -1);
}

static void frr_timeout_work_fn(struct work_struct *work)
{
	struct frr_io_monitor *mon =
		container_of(work, struct frr_io_monitor, timeout_work.work);

	mutex_lock(&mon->ctl_lock);
	if (mon->armed_gen && mon->armed_gen == mon->session_gen &&
	    (mon->status == IO_MONITOR_STATUS_START ||
	     mon->status == IO_MONITOR_STATUS_STOP)) {
		pr_warn("session for tgid %d timed out in state %d, resetting\n",
			mon->tgid, mon->status);
		frr_reset_locked(mon, IO_MONITOR_STATUS_UNKNOWN);
	}
	mutex_unlock(&mon->ctl_lock);
}

static bool frr_format_append_bytes(struct frr_io_monitor *mon,
				    const void *src, size_t len)
{
	if (!mon->format_buf || len > mon->format_buf_size - mon->format_buf_cur)
		return false;
	memcpy(mon->format_buf + mon->format_buf_cur, src, len);
	mon->format_buf_cur += len;
	return true;
}

static bool frr_format_append_u64(struct frr_io_monitor *mon, u64 val)
{
	return frr_format_append_bytes(mon, &val, sizeof(val));
}

/*
 * Format binary stream compatible with ColorOS iopgp:
 *   | u64 path_len | path_bytes | (u64 offset, u64 size)+ | u64 FRR_FORMAT_MAGIC | ...
 * Called under mon->ctl_lock with hot-path recording already stopped.
 */
static int frr_fill_format_buf(struct frr_io_monitor *mon)
{
	char path_buf[FRR_FILEPATH_STR_MAX];
	struct frr_io_info *pre = NULL;
	unsigned int i;

	mon->format_buf = vzalloc(mon->format_buf_size);
	if (!mon->format_buf)
		return -ENOMEM;
	mon->format_buf_cur = 0;

	for (i = 0; i < mon->r_cur; i++) {
		struct frr_io_info *cur = &mon->r_buf[i];
		const struct path *real_path;
		char *f_path;
		u64 path_len;
		size_t avail, need;

		if (!cur->valid)
			continue;

		if (pre && pre->inode == cur->inode) {
			avail = mon->format_buf_size - mon->format_buf_cur;
			/* Reserve space for this range plus trailing magic. */
			if (avail < sizeof(u64) * 3)
				break;
			frr_format_append_u64(mon, cur->offset);
			frr_format_append_u64(mon, cur->size);
			continue;
		}

		if (pre) {
			if (!frr_format_append_u64(mon, FRR_FORMAT_MAGIC))
				break;
			pre = NULL;
		}

		if (!cur->file)
			continue;
		real_path = file_user_path(cur->file);
		if (!real_path)
			continue;

		f_path = d_path(real_path, path_buf, sizeof(path_buf));
		if (IS_ERR(f_path))
			continue;

		path_len = strlen(f_path);
		avail = mon->format_buf_size - mon->format_buf_cur;
		/* Header + path + first range + trailing group magic. */
		need = sizeof(u64) + path_len + sizeof(u64) * 2 + sizeof(u64);
		if (need > avail)
			break;

		frr_format_append_u64(mon, path_len);
		frr_format_append_bytes(mon, f_path, path_len);
		frr_format_append_u64(mon, cur->offset);
		frr_format_append_u64(mon, cur->size);
		pre = cur;
	}

	frr_format_append_u64(mon, FRR_FORMAT_MAGIC);
	return 0;
}

static void frr_record(struct file *file, pgoff_t offset,
		       unsigned long req_size)
{
	struct frr_io_monitor *mon = READ_ONCE(g_read_monitor);
	struct frr_io_info *info;
	pgoff_t end_off;
	pid_t tgid;

	if (!static_branch_unlikely(&frr_recording_active))
		return;
	if (!file || !mon || !req_size)
		return;

	tgid = task_tgid_nr(current);
	if (tgid != READ_ONCE(mon->tgid))
		return;

	if (offset >= ULONG_MAX || req_size >= ULONG_MAX ||
	    check_add_overflow(offset, (pgoff_t)req_size, &end_off))
		return;

	spin_lock(&mon->rec_lock);
	if (mon->status != IO_MONITOR_STATUS_START ||
	    mon->tgid != tgid || !mon->r_buf || mon->r_cur >= mon->r_max)
		goto out_unlock;

	if (!file_inode(file))
		goto out_unlock;

	get_file(file);
	info = &mon->r_buf[mon->r_cur++];
	info->file = file;
	info->inode = file_inode(file);
	info->offset = offset;
	info->size = req_size;
	info->valid = true;

out_unlock:
	spin_unlock(&mon->rec_lock);
}

static void frr_filemap_read_hook(void *data, struct file *file,
				  loff_t pos, size_t size)
{
	u64 start_byte, end_byte;
	pgoff_t index, last_index;

	if (!static_branch_unlikely(&frr_recording_active))
		return;
	if (!file || !size || pos < 0)
		return;

	start_byte = (u64)pos;
	if (check_add_overflow(start_byte, (u64)size, &end_byte))
		return;

	index = start_byte >> PAGE_SHIFT;
	last_index = (end_byte - 1) >> PAGE_SHIFT;
	frr_record(file, index, (unsigned long)(last_index - index) + 1UL);
}

static void frr_filemap_map_pages_hook(void *data, struct file *file,
				       pgoff_t orig_start_pgoff,
				       pgoff_t first_pgoff,
				       pgoff_t last_pgoff,
				       vm_fault_t ret)
{
	pgoff_t delta;

	if (!static_branch_unlikely(&frr_recording_active))
		return;
	if (!file || last_pgoff < orig_start_pgoff)
		return;

	delta = last_pgoff - orig_start_pgoff;
	if (delta == ULONG_MAX)
		return;

	frr_record(file, orig_start_pgoff, (unsigned long)delta + 1UL);
}

static void frr_do_read_fault_hook(void *data, struct vm_fault *vmf,
				   unsigned long fault_around_bytes)
{
	if (!static_branch_unlikely(&frr_recording_active))
		return;
	if (!vmf || !vmf->vma || !vmf->vma->vm_file)
		return;

	frr_record(vmf->vma->vm_file, vmf->pgoff, 1UL);
}

static int frr_register_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_filemap_read(frr_filemap_read_hook,
						     NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_filemap_map_pages(
		frr_filemap_map_pages_hook, NULL);
	if (ret)
		goto err_unreg_read;

	ret = register_trace_android_vh_do_read_fault(frr_do_read_fault_hook,
						      NULL);
	if (ret)
		goto err_unreg_map;

	g_hooks_registered = true;
	return 0;

err_unreg_map:
	unregister_trace_android_vh_filemap_map_pages(
		frr_filemap_map_pages_hook, NULL);
err_unreg_read:
	unregister_trace_android_vh_filemap_read(frr_filemap_read_hook, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

static void frr_unregister_hooks(void)
{
	if (!g_hooks_registered)
		return;

	unregister_trace_android_vh_do_read_fault(frr_do_read_fault_hook, NULL);
	unregister_trace_android_vh_filemap_map_pages(
		frr_filemap_map_pages_hook, NULL);
	unregister_trace_android_vh_filemap_read(frr_filemap_read_hook, NULL);
	tracepoint_synchronize_unregister();
	g_hooks_registered = false;
}

static int frr_status_set(enum io_monitor_status status, pid_t tgid)
{
	struct frr_io_monitor *mon = g_read_monitor;
	int ret = -EIO;

	if (!mon)
		return -ENODEV;

	if ((status < IO_MONITOR_STATUS_INIT ||
	     status > IO_MONITOR_STATUS_FINISH) &&
	    status != IO_MONITOR_STATUS_RESET)
		return -EINVAL;

	mutex_lock(&mon->ctl_lock);
	switch (status) {
	case IO_MONITOR_STATUS_INIT:
		if (mon->status != IO_MONITOR_STATUS_INIT &&
		    mon->status != IO_MONITOR_STATUS_FINISHED &&
		    mon->status != IO_MONITOR_STATUS_STOP &&
		    mon->status != IO_MONITOR_STATUS_UNKNOWN)
			break;

		frr_reset_locked(mon, IO_MONITOR_STATUS_UNKNOWN);
		mon->r_buf = vzalloc(array_size(mon->r_max,
						sizeof(struct frr_io_info)));
		if (!mon->r_buf) {
			ret = -ENOMEM;
			break;
		}
		WRITE_ONCE(mon->tgid, tgid);
		spin_lock(&mon->rec_lock);
		mon->status = IO_MONITOR_STATUS_INIT;
		spin_unlock(&mon->rec_lock);
		ret = 0;
		break;

	case IO_MONITOR_STATUS_START:
		if (mon->status != IO_MONITOR_STATUS_INIT ||
		    mon->tgid != tgid || !mon->r_buf)
			break;

		mon->session_gen++;
		mon->should_fput = true;
		spin_lock(&mon->rec_lock);
		mon->status = IO_MONITOR_STATUS_START;
		spin_unlock(&mon->rec_lock);
		static_branch_enable(&frr_recording_active);
		frr_arm_watchdog_locked(mon);
		ret = 0;
		break;

	case IO_MONITOR_STATUS_STOP:
		if ((mon->status != IO_MONITOR_STATUS_START &&
		     mon->status != IO_MONITOR_STATUS_STOP) ||
		    mon->tgid != tgid)
			break;

		mon->session_gen++;
		frr_stop_recording_locked(mon, IO_MONITOR_STATUS_STOP);
		frr_arm_watchdog_locked(mon);
		ret = 0;
		break;

	case IO_MONITOR_STATUS_FINISH:
		if (mon->status != IO_MONITOR_STATUS_STOP || mon->tgid != tgid)
			break;

		mon->session_gen++;
		frr_cancel_watchdog_locked(mon);
		mon->status = IO_MONITOR_STATUS_FINISH;
		frr_buffer_compact(mon);
		ret = frr_fill_format_buf(mon);
		frr_release_raw_buf(mon);
		if (ret) {
			frr_release_format_buf(mon);
			mon->status = IO_MONITOR_STATUS_UNKNOWN;
			WRITE_ONCE(mon->tgid, -1);
		} else {
			mon->status = IO_MONITOR_STATUS_FINISHED;
		}
		break;

	case IO_MONITOR_STATUS_RESET:
		frr_reset_locked(mon, IO_MONITOR_STATUS_UNKNOWN);
		ret = 0;
		break;

	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&mon->ctl_lock);

	return ret;
}

static ssize_t oplus_frr_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *off)
{
	char kbuf[FRR_PROC_CMD_BUF_MAX];
	char *cursor, *tok;
	struct task_struct *task = NULL;
	int status = 0;
	pid_t pid = -1, tgid = -1;
	int ret;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;

	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	cursor = strim(kbuf);
	tok = strsep(&cursor, " ");
	if (!tok || kstrtoint(tok, 10, &status))
		return -EINVAL;

	if (status != IO_MONITOR_STATUS_RESET) {
		if (!cursor)
			return -EINVAL;
		cursor = skip_spaces(cursor);
		tok = strsep(&cursor, " ");
		if (!tok || kstrtoint(tok, 10, &pid) || pid <= 0)
			return -EINVAL;

		rcu_read_lock();
		task = find_task_by_vpid(pid);
		if (task)
			get_task_struct(task);
		rcu_read_unlock();
		if (!task)
			return -EINVAL;

		tgid = task_tgid_nr(task);
	}

	ret = frr_status_set((enum io_monitor_status)status, tgid);
	if (task)
		put_task_struct(task);

	return ret ? ret : count;
}

static ssize_t oplus_frr_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	struct frr_io_monitor *mon = g_read_monitor;
	ssize_t ret;

	if (!mon)
		return -ENODEV;

	mutex_lock(&mon->ctl_lock);
	if (!mon->format_buf || mon->status != IO_MONITOR_STATUS_FINISHED) {
		ret = -ENODEV;
		goto out_unlock;
	}

	ret = simple_read_from_buffer(buf, count, ppos,
				      mon->format_buf, mon->format_buf_cur);
out_unlock:
	mutex_unlock(&mon->ctl_lock);
	return ret;
}

static const struct proc_ops oplus_frr_fops = {
	.proc_read = oplus_frr_read,
	.proc_write = oplus_frr_write,
	.proc_lseek = default_llseek,
};

static int __init file_read_record_init(void)
{
	struct frr_io_monitor *mon;
	int ret;

	if (!enable) {
		pr_info("disabled by module parameter\n");
		return 0;
	}

	mon = kzalloc(sizeof(*mon), GFP_KERNEL);
	if (!mon)
		return -ENOMEM;

	mutex_init(&mon->ctl_lock);
	spin_lock_init(&mon->rec_lock);
	INIT_DELAYED_WORK(&mon->timeout_work, frr_timeout_work_fn);
	mon->status = IO_MONITOR_STATUS_UNKNOWN;
	mon->tgid = -1;
	mon->r_max = clamp(max_records, FRR_RECORD_MIN, FRR_RECORD_MAX);
	mon->format_buf_size = clamp(format_buf_size, FRR_FORMAT_BUF_MIN,
				     FRR_FORMAT_BUF_MAX);
	WRITE_ONCE(g_read_monitor, mon);

	ret = frr_register_hooks();
	if (ret) {
		pr_err("vendor hook register failed: %d\n", ret);
		goto err_free_mon;
	}

	/* /proc/oplus_mem is owned by built-in ZRAM on SM8250 6.18. */
	g_frr_proc_entry = proc_create("oplus_mem/oplus_frr", 0660, NULL,
				       &oplus_frr_fops);
	if (!g_frr_proc_entry) {
		pr_err("failed to create /proc/oplus_mem/oplus_frr\n");
		ret = -ENOMEM;
		goto err_unreg_hooks;
	}
	proc_set_user(g_frr_proc_entry, GLOBAL_ROOT_UID,
		      KGIDT_INIT(FRR_SYSTEM_GID));

	pr_info("init ok (max_records=%u format_buf=%u timeout=%us)\n",
		mon->r_max, mon->format_buf_size, session_timeout_sec);
	return 0;

err_unreg_hooks:
	frr_unregister_hooks();
err_free_mon:
	WRITE_ONCE(g_read_monitor, NULL);
	kfree(mon);
	return ret;
}

static void __exit file_read_record_exit(void)
{
	struct frr_io_monitor *mon = g_read_monitor;

	if (g_frr_proc_entry) {
		proc_remove(g_frr_proc_entry);
		g_frr_proc_entry = NULL;
	}

	if (mon) {
		cancel_delayed_work_sync(&mon->timeout_work);
		mutex_lock(&mon->ctl_lock);
		frr_reset_locked(mon, IO_MONITOR_STATUS_UNKNOWN);
		mutex_unlock(&mon->ctl_lock);
	}

	frr_unregister_hooks();

	if (mon) {
		WRITE_ONCE(g_read_monitor, NULL);
		kfree(mon);
	}

	pr_info("exit\n");
}

module_init(file_read_record_init);
module_exit(file_read_record_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS File Read Record (FRR) observability module");
