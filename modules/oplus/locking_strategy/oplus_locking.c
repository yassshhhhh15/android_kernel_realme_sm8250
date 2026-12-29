// SPDX-License-Identifier: GPL-2.0-only
/*
 * On-demand kernel lock reliability observer (/proc/boot_reliab_dir/).
 *
 * Disabled (0) by default: zero vendor hooks registered and zero timers
 * armed until userspace writes 1 to /proc/boot_reliab_dir/debug_enable.
 *
 * Stores per-task held-lock records in a module-local hashtable instead of
 * touching task_struct->android_vendor_data1 (owned by HMBird II).
 *
 * Copyright (C) 2022-2026 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_locking_strategy: " fmt

#include <linux/atomic.h>
#include <linux/hashtable.h>
#include <linux/jiffies.h>
#include <linux/kallsyms.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/rbtree.h>
#include <linux/rwsem.h>
#include <linux/rtmutex.h>
#include <linux/sched/clock.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/stacktrace.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <trace/hooks/dtask.h>

#include "locking_main.h"

#define KRN_RELIAB_DIR		"boot_reliab_dir"
#define CONTEND_INFO_FILE	"contend_info"
#define WAITER_CNTS_FILE	"waiter_cnts"
#define CS_DURATION_FILE	"cs_duration"
#define MAX_DEPTH_FILE		"max_depth"

#define SAVE_TRACE_NUMS		4
#define MAX_TRACE_DEPTH		8
#define CLEAR_PERIOD_MSEC	5000
#define HOLD_EXPIRE_NS		(10ULL * NSEC_PER_SEC)
#define CS_STATS_LVLS		6

enum reliab_lock_type {
	REL_MUTEX = 0,
	REL_RWSEM,
	REL_RTMUTEX,
	REL_LOCK_TYPES,
};

static const char * const rel_lock_str[REL_LOCK_TYPES] = {
	"mutex", "rwsem", "rtmutex",
};

static const u64 rel_scopes[CS_STATS_LVLS][2] = {
	{ 0, 2ULL * NSEC_PER_MSEC },
	{ 2ULL * NSEC_PER_MSEC, 10ULL * NSEC_PER_MSEC },
	{ 10ULL * NSEC_PER_MSEC, 50ULL * NSEC_PER_MSEC },
	{ 50ULL * NSEC_PER_MSEC, 200ULL * NSEC_PER_MSEC },
	{ 200ULL * NSEC_PER_MSEC, 1ULL * NSEC_PER_SEC },
	{ 1ULL * NSEC_PER_SEC, U64_MAX },
};

struct lock_record {
	struct hlist_node hnode;
	struct task_struct *task;
	u64 lock_id;
	u64 start_time;
	int type;
	unsigned long traces[SAVE_TRACE_NUMS];
	unsigned int nr_traces;
};

#define REL_HASH_BITS	8
static DEFINE_HASHTABLE(rel_table, REL_HASH_BITS);
static DEFINE_RAW_SPINLOCK(rel_table_lock);
static DEFINE_MUTEX(rel_ctrl_lock);

static atomic64_t rel_wait_cnt[REL_LOCK_TYPES];
static atomic64_t rel_lock_cnt[REL_LOCK_TYPES];
static atomic64_t rel_max_wait_cnt[REL_LOCK_TYPES];
static atomic64_t rel_cs_duration[REL_LOCK_TYPES][CS_STATS_LVLS];
static atomic_t rel_max_depth;

static struct timer_list rel_cleanup_timer;
static bool rel_timer_active;
static bool rel_hooks_registered;
static bool rel_proc_files_created;
static int rel_debug_enable;

static struct proc_dir_entry *d_krn_reliab;

static void rel_stats_cs_duration(int type, u64 duration)
{
	int i;

	for (i = 0; i < CS_STATS_LVLS; i++) {
		if (duration >= rel_scopes[i][0] &&
		    duration < rel_scopes[i][1]) {
			atomic64_inc(&rel_cs_duration[type][i]);
			return;
		}
	}
}

static void rel_log_trace(const char *tag, int type, u64 lock_id,
			  unsigned long *entries, unsigned int nr)
{
	char sym[KSYM_SYMBOL_LEN];
	char line[512];
	unsigned int i;
	int pos = 0;

	for (i = 0; i < nr && pos < (int)sizeof(line) - 2; i++) {
		sprint_symbol_no_offset(sym, entries[i]);
		pos += scnprintf(line + pos, sizeof(line) - pos, "%s ", sym);
	}
	pr_warn_ratelimited("krn_reliab: %s type=%s lock=%#llx trace=%s\n",
			    tag, rel_lock_str[type], lock_id, line);
}

static void rel_lock_acquired(struct task_struct *tsk, u64 lock_id, int type)
{
	struct lock_record *rec, *it;
	unsigned long flags;
	int depth = 0;

	rec = kmalloc(sizeof(*rec), GFP_ATOMIC);
	if (!rec)
		return;

	rec->task = tsk;
	rec->lock_id = lock_id;
	rec->type = type;
	rec->start_time = sched_clock();
	rec->nr_traces = stack_trace_save(rec->traces, SAVE_TRACE_NUMS, 2);

	raw_spin_lock_irqsave(&rel_table_lock, flags);
	hash_add(rel_table, &rec->hnode, (unsigned long)tsk);
	hash_for_each_possible(rel_table, it, hnode, (unsigned long)tsk) {
		if (it->task == tsk)
			depth++;
	}
	raw_spin_unlock_irqrestore(&rel_table_lock, flags);

	if (depth > atomic_read(&rel_max_depth))
		atomic_set(&rel_max_depth, depth);
}

static void rel_lock_released(struct task_struct *tsk, u64 lock_id, int type)
{
	struct lock_record *rec = NULL, *it;
	struct hlist_node *tmp;
	unsigned long flags;
	u64 duration;

	raw_spin_lock_irqsave(&rel_table_lock, flags);
	hash_for_each_possible_safe(rel_table, it, tmp, hnode,
				    (unsigned long)tsk) {
		if (it->task == tsk && it->lock_id == lock_id) {
			hash_del(&it->hnode);
			rec = it;
			break;
		}
	}
	raw_spin_unlock_irqrestore(&rel_table_lock, flags);

	if (!rec)
		return;

	duration = sched_clock() - rec->start_time;
	rel_stats_cs_duration(type, duration);
	if (duration > 10ULL * NSEC_PER_SEC)
		rel_log_trace("hold>10s", type, lock_id,
			      rec->traces, rec->nr_traces);
	kfree(rec);
}

static void rel_cleanup_expired(struct timer_list *t)
{
	struct lock_record *rec;
	struct hlist_node *tmp;
	unsigned long flags;
	int bkt;
	u64 now = sched_clock();

	raw_spin_lock_irqsave(&rel_table_lock, flags);
	hash_for_each_safe(rel_table, bkt, tmp, rec, hnode) {
		if (now - rec->start_time >= HOLD_EXPIRE_NS) {
			hash_del(&rec->hnode);
			kfree(rec);
		}
	}
	raw_spin_unlock_irqrestore(&rel_table_lock, flags);

	if (READ_ONCE(rel_debug_enable))
		mod_timer(&rel_cleanup_timer,
			  jiffies + msecs_to_jiffies(CLEAR_PERIOD_MSEC));
}

static void rel_clear_all_records(void)
{
	struct lock_record *rec;
	struct hlist_node *tmp;
	unsigned long flags;
	int bkt;

	raw_spin_lock_irqsave(&rel_table_lock, flags);
	hash_for_each_safe(rel_table, bkt, tmp, rec, hnode) {
		hash_del(&rec->hnode);
		kfree(rec);
	}
	raw_spin_unlock_irqrestore(&rel_table_lock, flags);
}

static int count_list_elems(const struct list_head *head)
{
	const struct list_head *pos;
	int cnt = 0;

	list_for_each(pos, head) {
		if (++cnt >= 1024)
			break;
	}
	return cnt;
}

static int count_rbtree_elems(const struct rb_root *root)
{
	const struct rb_node *node;
	int cnt = 0;

	for (node = rb_first(root); node; node = rb_next(node)) {
		if (++cnt >= 1024)
			break;
	}
	return cnt;
}

static void rel_update_max_waiters(int type, int cnt)
{
	long prev = atomic64_read(&rel_max_wait_cnt[type]);

	if (cnt > prev)
		atomic64_set(&rel_max_wait_cnt[type], cnt);
}

static void rel_mutex_acq(void *unused, struct mutex *lock)
{
	atomic64_inc(&rel_lock_cnt[REL_MUTEX]);
	rel_lock_acquired(current, (unsigned long)lock, REL_MUTEX);
}

static void rel_mutex_rel(void *unused, struct mutex *lock)
{
	rel_lock_released(current, (unsigned long)lock, REL_MUTEX);
}

static void rel_rwsem_acq(void *unused, struct rw_semaphore *sem)
{
	atomic64_inc(&rel_lock_cnt[REL_RWSEM]);
	rel_lock_acquired(current, (unsigned long)sem, REL_RWSEM);
}

static void rel_rwsem_rel(void *unused, struct rw_semaphore *sem)
{
	rel_lock_released(current, (unsigned long)sem, REL_RWSEM);
}

static void rel_rtmutex_acq(void *unused, struct rt_mutex *lock)
{
	atomic64_inc(&rel_lock_cnt[REL_RTMUTEX]);
	rel_lock_acquired(current, (unsigned long)lock, REL_RTMUTEX);
}

static void rel_rtmutex_rel(void *unused, struct rt_mutex *lock)
{
	rel_lock_released(current, (unsigned long)lock, REL_RTMUTEX);
}

static void rel_mutex_wait(void *unused, struct mutex *lock)
{
	unsigned long flags;

	atomic64_inc(&rel_wait_cnt[REL_MUTEX]);
	/* Use trylock to avoid lock-order inversion (blocked_lock may be held). */
	if (raw_spin_trylock_irqsave(&lock->wait_lock, flags)) {
		int cnt = count_list_elems(&lock->wait_list);

		raw_spin_unlock_irqrestore(&lock->wait_lock, flags);
		rel_update_max_waiters(REL_MUTEX, cnt);
	}
}

static void rel_rwsem_read_wait(void *unused, struct rw_semaphore *sem)
{
	unsigned long flags;

	atomic64_inc(&rel_wait_cnt[REL_RWSEM]);
	if (raw_spin_trylock_irqsave(&sem->wait_lock, flags)) {
		int cnt = count_list_elems(&sem->wait_list);

		raw_spin_unlock_irqrestore(&sem->wait_lock, flags);
		rel_update_max_waiters(REL_RWSEM, cnt);
	}
}

static void rel_rwsem_write_wait(void *unused, struct rw_semaphore *sem)
{
	unsigned long flags;

	atomic64_inc(&rel_wait_cnt[REL_RWSEM]);
	if (raw_spin_trylock_irqsave(&sem->wait_lock, flags)) {
		int cnt = count_list_elems(&sem->wait_list);

		raw_spin_unlock_irqrestore(&sem->wait_lock, flags);
		rel_update_max_waiters(REL_RWSEM, cnt);
	}
}

static void rel_rtmutex_wait(void *unused, struct rt_mutex_base *lock)
{
	unsigned long flags;

	atomic64_inc(&rel_wait_cnt[REL_RTMUTEX]);
	if (raw_spin_trylock_irqsave(&lock->wait_lock, flags)) {
		int cnt = count_rbtree_elems(&lock->waiters.rb_root);

		raw_spin_unlock_irqrestore(&lock->wait_lock, flags);
		rel_update_max_waiters(REL_RTMUTEX, cnt);
	}
}

static int contend_info_show(struct seq_file *m, void *v)
{
	int i;

	seq_printf(m, "%-12s%-16s%-16s\n", "", "total", "contend");
	for (i = 0; i < REL_LOCK_TYPES; i++)
		seq_printf(m, "%-12s%-16lld%-16lld\n", rel_lock_str[i],
			   atomic64_read(&rel_lock_cnt[i]),
			   atomic64_read(&rel_wait_cnt[i]));
	return 0;
}

static int waiter_cnts_show(struct seq_file *m, void *v)
{
	int i;

	seq_printf(m, "%-12s%-16s\n", "", "max_waiters");
	for (i = 0; i < REL_LOCK_TYPES; i++)
		seq_printf(m, "%-12s%-16lld\n", rel_lock_str[i],
			   atomic64_read(&rel_max_wait_cnt[i]));
	return 0;
}

static int cs_duration_show(struct seq_file *m, void *v)
{
	int i, j;

	seq_printf(m, "%-12s%-10s%-10s%-10s%-10s%-10s%-10s\n",
		   "", "0-2ms", "2-10ms", "10-50ms", "50-200ms",
		   "200ms-1s", ">1s");
	for (i = 0; i < REL_LOCK_TYPES; i++) {
		seq_printf(m, "%-12s", rel_lock_str[i]);
		for (j = 0; j < CS_STATS_LVLS; j++)
			seq_printf(m, "%-10lld",
				   atomic64_read(&rel_cs_duration[i][j]));
		seq_putc(m, '\n');
	}
	return 0;
}

static int max_depth_show(struct seq_file *m, void *v)
{
	seq_printf(m, "max_depth: %d\n", atomic_read(&rel_max_depth));
	return 0;
}

static void rel_remove_proc_files(void)
{
	if (!rel_proc_files_created || !d_krn_reliab)
		return;

	remove_proc_entry(MAX_DEPTH_FILE, d_krn_reliab);
	remove_proc_entry(CS_DURATION_FILE, d_krn_reliab);
	remove_proc_entry(WAITER_CNTS_FILE, d_krn_reliab);
	remove_proc_entry(CONTEND_INFO_FILE, d_krn_reliab);
	rel_proc_files_created = false;
}

static int rel_create_proc_files(void)
{
	if (!proc_create_single(CONTEND_INFO_FILE, 0444, d_krn_reliab,
				contend_info_show))
		return -ENOMEM;
	if (!proc_create_single(WAITER_CNTS_FILE, 0444, d_krn_reliab,
				waiter_cnts_show))
		goto err_contend;
	if (!proc_create_single(CS_DURATION_FILE, 0444, d_krn_reliab,
				cs_duration_show))
		goto err_waiter;
	if (!proc_create_single(MAX_DEPTH_FILE, 0444, d_krn_reliab,
				max_depth_show))
		goto err_dur;

	rel_proc_files_created = true;
	return 0;

err_dur:
	remove_proc_entry(CS_DURATION_FILE, d_krn_reliab);
err_waiter:
	remove_proc_entry(WAITER_CNTS_FILE, d_krn_reliab);
err_contend:
	remove_proc_entry(CONTEND_INFO_FILE, d_krn_reliab);
	return -ENOMEM;
}

static void rel_unregister_hooks(void)
{
	if (!rel_hooks_registered)
		return;

	unregister_trace_android_vh_rwsem_write_wait_start(
		rel_rwsem_write_wait, NULL);
	unregister_trace_android_vh_rwsem_read_wait_start(
		rel_rwsem_read_wait, NULL);
	unregister_trace_android_vh_rtmutex_wait_start(rel_rtmutex_wait, NULL);
	unregister_trace_android_vh_mutex_wait_start(rel_mutex_wait, NULL);
	unregister_trace_android_vh_rwsem_lock_released(rel_rwsem_rel, NULL);
	unregister_trace_android_vh_rwsem_lock_acquired(rel_rwsem_acq, NULL);
	unregister_trace_android_vh_rtmutex_lock_released(rel_rtmutex_rel, NULL);
	unregister_trace_android_vh_rtmutex_lock_acquired(rel_rtmutex_acq, NULL);
	unregister_trace_android_vh_mutex_lock_released(rel_mutex_rel, NULL);
	unregister_trace_android_vh_mutex_lock_acquired(rel_mutex_acq, NULL);
	tracepoint_synchronize_unregister();
	rel_hooks_registered = false;
}

static int rel_register_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_mutex_lock_acquired(rel_mutex_acq, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_mutex_lock_released(rel_mutex_rel, NULL);
	if (ret)
		goto err_m_acq;
	ret = register_trace_android_vh_rtmutex_lock_acquired(rel_rtmutex_acq, NULL);
	if (ret)
		goto err_m_rel;
	ret = register_trace_android_vh_rtmutex_lock_released(rel_rtmutex_rel, NULL);
	if (ret)
		goto err_rt_acq;
	ret = register_trace_android_vh_rwsem_lock_acquired(rel_rwsem_acq, NULL);
	if (ret)
		goto err_rt_rel;
	ret = register_trace_android_vh_rwsem_lock_released(rel_rwsem_rel, NULL);
	if (ret)
		goto err_rw_acq;
	ret = register_trace_android_vh_mutex_wait_start(rel_mutex_wait, NULL);
	if (ret)
		goto err_rw_rel;
	ret = register_trace_android_vh_rtmutex_wait_start(rel_rtmutex_wait, NULL);
	if (ret)
		goto err_m_wait;
	ret = register_trace_android_vh_rwsem_read_wait_start(rel_rwsem_read_wait, NULL);
	if (ret)
		goto err_rt_wait;
	ret = register_trace_android_vh_rwsem_write_wait_start(rel_rwsem_write_wait, NULL);
	if (ret)
		goto err_rw_rwait;

	rel_hooks_registered = true;
	return 0;

err_rw_rwait:
	unregister_trace_android_vh_rwsem_read_wait_start(rel_rwsem_read_wait, NULL);
err_rt_wait:
	unregister_trace_android_vh_rtmutex_wait_start(rel_rtmutex_wait, NULL);
err_m_wait:
	unregister_trace_android_vh_mutex_wait_start(rel_mutex_wait, NULL);
err_rw_rel:
	unregister_trace_android_vh_rwsem_lock_released(rel_rwsem_rel, NULL);
err_rw_acq:
	unregister_trace_android_vh_rwsem_lock_acquired(rel_rwsem_acq, NULL);
err_rt_rel:
	unregister_trace_android_vh_rtmutex_lock_released(rel_rtmutex_rel, NULL);
err_rt_acq:
	unregister_trace_android_vh_rtmutex_lock_acquired(rel_rtmutex_acq, NULL);
err_m_rel:
	unregister_trace_android_vh_mutex_lock_released(rel_mutex_rel, NULL);
err_m_acq:
	unregister_trace_android_vh_mutex_lock_acquired(rel_mutex_acq, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

static void rel_disable_locked(void)
{
	WRITE_ONCE(rel_debug_enable, 0);
	if (rel_timer_active) {
		timer_delete_sync(&rel_cleanup_timer);
		rel_timer_active = false;
	}
	rel_unregister_hooks();
	rel_remove_proc_files();
	rel_clear_all_records();
}

static ssize_t reliab_enable_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	char kbuf[16];
	int val, ret;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;

	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	ret = kstrtoint(strim(kbuf), 0, &val);
	if (ret)
		return ret;

	mutex_lock(&rel_ctrl_lock);
	if (val && !rel_hooks_registered) {
		ret = rel_create_proc_files();
		if (ret) {
			mutex_unlock(&rel_ctrl_lock);
			return ret;
		}
		ret = rel_register_hooks();
		if (ret) {
			rel_remove_proc_files();
			mutex_unlock(&rel_ctrl_lock);
			return ret;
		}
		WRITE_ONCE(rel_debug_enable, 1);
		timer_setup(&rel_cleanup_timer, rel_cleanup_expired, 0);
		mod_timer(&rel_cleanup_timer,
			  jiffies + msecs_to_jiffies(CLEAR_PERIOD_MSEC));
		rel_timer_active = true;
	} else if (!val) {
		rel_disable_locked();
	}
	mutex_unlock(&rel_ctrl_lock);
	return count;
}

static ssize_t reliab_enable_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	char kbuf[32];
	int len = scnprintf(kbuf, sizeof(kbuf), "debug_enable_flag=%d\n",
			    READ_ONCE(rel_debug_enable));

	return simple_read_from_buffer(buf, count, ppos, kbuf, len);
}

static const struct proc_ops reliab_enable_fops = {
	.proc_write	= reliab_enable_write,
	.proc_read	= reliab_enable_read,
};

int krn_reliab_init(void)
{
	d_krn_reliab = proc_mkdir(KRN_RELIAB_DIR, NULL);
	if (!d_krn_reliab)
		return -ENOMEM;

	if (!proc_create("debug_enable", 0644, d_krn_reliab,
			 &reliab_enable_fops)) {
		remove_proc_entry(KRN_RELIAB_DIR, NULL);
		d_krn_reliab = NULL;
		return -ENOMEM;
	}

	return 0;
}

void krn_reliab_exit(void)
{
	mutex_lock(&rel_ctrl_lock);
	rel_disable_locked();
	mutex_unlock(&rel_ctrl_lock);

	if (d_krn_reliab) {
		remove_proc_entry("debug_enable", d_krn_reliab);
		remove_proc_entry(KRN_RELIAB_DIR, NULL);
		d_krn_reliab = NULL;
	}
}
