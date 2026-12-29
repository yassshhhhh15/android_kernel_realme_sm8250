// SPDX-License-Identifier: GPL-2.0-only
/*
 * RWSEM UX writer ordering, OSQ spin cap, UX/RT waiter spin blocking, and
 * priority reader bypass for SM8250 Linux 6.18.
 *
 * rw_semaphore->android_oem_data1[0] is zeroed by __init_rwsem() via
 * android_init_oem_data(sem, 1) and by BSS for DEFINE_RWSEM(); we also hook
 * android_vh_rwsem_init as defense in depth.
 *
 * Omitted sub-features on SM8250 Linux 6.18:
 *   - set_inherit_ux/unset_inherit_ux (INHERIT_UX_RWSEM): oplus_sched_assist
 *     does not export generic lock UX-inheritance APIs.
 *
 * Copyright (C) 2020-2026 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_locking_strategy: " fmt

#include <linux/atomic.h>
#include <linux/build_bug.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/oplus_sched_assist.h>
#include <linux/proc_fs.h>
#include <linux/rwsem.h>
#include <linux/sched/clock.h>
#include <linux/sched/rt.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <trace/hooks/dtask.h>
#include <trace/hooks/rwsem.h>

#include "../locking_main.h"

/* Must match kernel/locking/rwsem.c. */
#define RWSEM_WRITER_LOCKED	(1UL << 0)
#define RWSEM_WRITER_MASK	RWSEM_WRITER_LOCKED
#define RWSEM_READER_SHIFT	8
#define RWSEM_READER_BIAS	(1UL << RWSEM_READER_SHIFT)
#define RWSEM_READER_MASK	(~(RWSEM_READER_BIAS - 1))
#define RWSEM_FLAG_WAITERS	(1UL << 1)
#define RWSEM_FLAG_HANDOFF	(1UL << 2)

#define WAIT_TIMEOUT_MS		5000
#define MAX_VALID_BLOCK_UX_CNT	1000L

enum rwsem_waiter_type {
	RWSEM_WAITING_FOR_WRITE,
	RWSEM_WAITING_FOR_READ
};

/* Must match kernel/locking/rwsem.c (Linux 6.18). */
struct rwsem_waiter {
	struct list_head list;
	struct task_struct *task;
	enum rwsem_waiter_type type;
	unsigned long timeout;
	bool handoff_set;
	bool donor_wakeup;
};

#define rwsem_first_waiter(sem) \
	list_first_entry(&(sem)->wait_list, struct rwsem_waiter, list)

struct oplus_rw_semaphore {
	atomic_long_t count;
};

static_assert(sizeof(struct oplus_rw_semaphore) <=
	      sizeof(((struct rw_semaphore *)0)->android_oem_data1[0]));

static inline struct oplus_rw_semaphore *
get_oplus_rw_semaphore(struct rw_semaphore *sem)
{
	return (struct oplus_rw_semaphore *)&sem->android_oem_data1[0];
}

enum rwsem_process_type {
	RWSEM_PROCESS_NORMAL = 0,
	RWSEM_PROCESS_UX = 1,
	RWSEM_PROCESS_RT = 2,
	RWSEM_PROCESS_MAX
};

static int rwsem_opt_spin_time_threshold = NSEC_PER_USEC * 15;
static int rwsem_ux_opt_spin_time_threshold = NSEC_PER_USEC * 40;
static atomic64_t rwsem_opt_spin_total_cnt = ATOMIC64_INIT(0);
static atomic64_t rwsem_opt_spin_timeout_exit_cnt = ATOMIC64_INIT(0);

module_param(rwsem_opt_spin_time_threshold, int, 0644);
module_param(rwsem_ux_opt_spin_time_threshold, int, 0644);

static unsigned long rwsem_priority_wait_thresholds[RWSEM_PROCESS_MAX];
static unsigned int rwsem_priority_normal_threshold = 64;
static unsigned int rwsem_priority_ux_threshold = 8;

#define RWSEM_BYPASS_CONFIG_NORMAL_MASK	0xffffULL
#define RWSEM_BYPASS_CONFIG_UX_SHIFT	16
#define RWSEM_BYPASS_CONFIG_UX_MASK	(0xffffULL << RWSEM_BYPASS_CONFIG_UX_SHIFT)

static atomic64_t rwsem_priority_bypass_count = ATOMIC64_INIT(0);
static atomic64_t rwsem_priority_blocked_count = ATOMIC64_INIT(0);
static atomic64_t rwsem_priority_attempt_count = ATOMIC64_INIT(0);

static void parse_rwsem_bypass_dts(void)
{
	struct device_node *np;
	u64 config;

	np = of_find_node_by_name(NULL, "oplus_rwsem_bypass");
	if (!np)
		return;

	if (!of_property_read_u64(np, "config", &config)) {
		rwsem_priority_normal_threshold =
			config & RWSEM_BYPASS_CONFIG_NORMAL_MASK;
		rwsem_priority_ux_threshold =
			(config & RWSEM_BYPASS_CONFIG_UX_MASK) >>
			RWSEM_BYPASS_CONFIG_UX_SHIFT;
		pr_info("oplus_rwsem_bypass: normal=%u ms, ux=%u ms\n",
			rwsem_priority_normal_threshold,
			rwsem_priority_ux_threshold);
	}
	of_node_put(np);
}

static void rwsem_init_wait_thresholds(void)
{
	rwsem_priority_wait_thresholds[RWSEM_PROCESS_NORMAL] =
		msecs_to_jiffies(rwsem_priority_normal_threshold);
	rwsem_priority_wait_thresholds[RWSEM_PROCESS_UX] =
		msecs_to_jiffies(rwsem_priority_ux_threshold);
	rwsem_priority_wait_thresholds[RWSEM_PROCESS_RT] = 0;
}

static bool rwsem_list_add_ux(struct list_head *entry, struct list_head *head)
{
	struct rwsem_waiter *waiter;
	struct rwsem_waiter *ux_waiter;

	ux_waiter = list_entry(entry, struct rwsem_waiter, list);
	list_for_each_entry(waiter, head, list) {
		if (!waiter->task)
			continue;

		if (waiter->task->prio > MAX_RT_PRIO &&
		    !test_task_ux(waiter->task)) {
			list_add_tail(entry, &waiter->list);
			ux_waiter->timeout = waiter->timeout;
			return true;
		}
	}

	list_add_tail(entry, head);
	return true;
}

static bool rwsem_first_waiter_timed_out(struct rw_semaphore *sem)
{
	struct rwsem_waiter *waiter;

	if (!(atomic_long_read(&sem->count) & RWSEM_FLAG_WAITERS))
		return false;

	if (list_empty(&sem->wait_list))
		return false;

	waiter = rwsem_first_waiter(sem);
	if (!waiter->task)
		return false;

	return time_after(jiffies,
			  waiter->timeout + msecs_to_jiffies(WAIT_TIMEOUT_MS));
}

static void rwsem_update_ux_cnt_when_add(struct rw_semaphore *sem)
{
	struct oplus_rw_semaphore *osem = get_oplus_rw_semaphore(sem);

	if (test_task_ux(current) || rt_prio(current->prio)) {
		lk_task_flag_set(current, LK_TASK_RWSEM_BLOCK_UX_BIT);
		atomic_long_inc(&osem->count);
	} else {
		lk_task_flag_clear(current, LK_TASK_RWSEM_BLOCK_UX_BIT);
	}
}

static void rwsem_update_ux_cnt_when_remove(struct rw_semaphore *sem)
{
	struct oplus_rw_semaphore *osem = get_oplus_rw_semaphore(sem);

	if (lk_task_flag_test_and_clear(current, LK_TASK_RWSEM_BLOCK_UX_BIT))
		atomic_long_add_unless(&osem->count, -1, 0);
}

static void android_vh_rwsem_init_handler(void *unused,
					  struct rw_semaphore *sem)
{
	WRITE_ONCE(sem->android_oem_data1[0], 0);
}

static void android_vh_alter_rwsem_list_add_handler(void *unused,
						    struct rwsem_waiter *waiter,
						    struct rw_semaphore *sem,
						    bool *already_on_list)
{
	if (!waiter || !sem)
		return;

	if (static_branch_unlikely(&lk_rwsem_key) && !*already_on_list &&
	    waiter->type != RWSEM_WAITING_FOR_READ &&
	    waiter->task && test_task_ux(waiter->task) &&
	    !rwsem_first_waiter_timed_out(sem)) {
		bool handoff_set = !!(atomic_long_read(&sem->count) &
				      RWSEM_FLAG_HANDOFF);
		struct list_head *head = &sem->wait_list;

		if (!handoff_set && !list_empty(&sem->wait_list))
			handoff_set = rwsem_first_waiter(sem)->handoff_set;

		if (handoff_set && !list_empty(&sem->wait_list))
			head = sem->wait_list.next;

		if (rwsem_list_add_ux(&waiter->list, head))
			*already_on_list = true;
	}

	if (static_branch_unlikely(&lk_osq_key))
		rwsem_update_ux_cnt_when_add(sem);
}

static void android_vh_rwsem_opt_spin_start_handler(void *unused,
						    struct rw_semaphore *sem,
						    bool *time_out,
						    int *cnt,
						    bool chk_only)
{
	u64 start, now, delta, limit;

	if (!static_branch_unlikely(&lk_osq_key))
		return;

	start = lk_task_opt_spin_read(current);
	if (!start) {
		if (chk_only)
			return;
		atomic64_inc(&rwsem_opt_spin_total_cnt);
		now = sched_clock() & LK_OPT_SPIN_NS_MASK;
		if (!now)
			now = 1;
		lk_task_opt_spin_write(current, now);
		return;
	}

	++(*cnt);
	if ((*cnt) & 0xf)
		return;

	now = sched_clock() & LK_OPT_SPIN_NS_MASK;
	delta = (now - start) & LK_OPT_SPIN_NS_MASK;
	limit = test_task_ux(current) ?
		(u64)max(rwsem_ux_opt_spin_time_threshold, 0) :
		(u64)max(rwsem_opt_spin_time_threshold, 0);

	if (limit && delta > limit) {
		atomic64_inc(&rwsem_opt_spin_timeout_exit_cnt);
		*time_out = true;
	}
}

static void android_vh_rwsem_opt_spin_finish_handler(void *unused,
						     struct rw_semaphore *sem,
						     bool taken)
{
	if (!static_branch_unlikely(&lk_osq_key))
		return;

	if (lk_task_opt_spin_read(current))
		lk_task_opt_spin_write(current, 0);
}

static void android_vh_rwsem_can_spin_on_owner_handler(void *unused,
						       struct rw_semaphore *sem,
						       bool *ret)
{
	struct oplus_rw_semaphore *osem = get_oplus_rw_semaphore(sem);
	long block_ux_cnt;

	if (!static_branch_unlikely(&lk_osq_key))
		return;

	if (test_task_ux(current) || rt_prio(current->prio))
		return;

	block_ux_cnt = atomic_long_read(&osem->count);
	if (block_ux_cnt > 0 && block_ux_cnt < MAX_VALID_BLOCK_UX_CNT)
		*ret = false;
}

static void android_vh_rwsem_read_wait_finish_handler(void *unused,
						      struct rw_semaphore *sem)
{
	if (!static_branch_unlikely(&lk_osq_key))
		return;

	rwsem_update_ux_cnt_when_remove(sem);
}

static void android_vh_rwsem_write_wait_finish_handler(void *unused,
						       struct rw_semaphore *sem)
{
	if (!static_branch_unlikely(&lk_osq_key))
		return;

	rwsem_update_ux_cnt_when_remove(sem);
}

static enum rwsem_process_type rwsem_get_process_type(struct task_struct *task)
{
	if (!task)
		return RWSEM_PROCESS_NORMAL;

	if (rt_prio(task->prio))
		return RWSEM_PROCESS_RT;

	if (test_task_ux(task))
		return RWSEM_PROCESS_UX;

	return RWSEM_PROCESS_NORMAL;
}

static bool rwsem_priority_check_allowed(struct rw_semaphore *sem,
					 struct task_struct *reader)
{
	struct rwsem_waiter *first_waiter;
	enum rwsem_process_type reader_type, writer_type;
	unsigned long threshold, flags;
	bool allowed = false;

	raw_spin_lock_irqsave(&sem->wait_lock, flags);
	if (list_empty(&sem->wait_list))
		goto out;

	first_waiter = rwsem_first_waiter(sem);
	if (first_waiter->type != RWSEM_WAITING_FOR_WRITE ||
	    !first_waiter->task || first_waiter->handoff_set)
		goto out;

	reader_type = rwsem_get_process_type(reader);
	writer_type = rwsem_get_process_type(first_waiter->task);
	if (reader_type <= writer_type)
		goto out;

	threshold = rwsem_priority_wait_thresholds[writer_type];
	if (time_after(jiffies, first_waiter->timeout + threshold))
		goto out;

	allowed = true;
out:
	raw_spin_unlock_irqrestore(&sem->wait_lock, flags);
	return allowed;
}

static void android_vh_rwsem_read_trylock_failed_handler(void *unused,
							 struct rw_semaphore *sem,
							 long *cntp,
							 int *ret)
{
	bool is_read_trylock_path = (cntp != NULL);
	long count;

	if (!static_branch_unlikely(&lk_rwsem_prio_key) || !ret)
		return;

	count = is_read_trylock_path ? *cntp : atomic_long_read(&sem->count);

	if ((count & RWSEM_WRITER_MASK) || (count & RWSEM_FLAG_HANDOFF))
		return;
	if (!(count & RWSEM_READER_MASK) || !(count & RWSEM_FLAG_WAITERS))
		return;

	atomic64_inc(&rwsem_priority_attempt_count);

	if (!rwsem_priority_check_allowed(sem, current))
		return;

	if (is_read_trylock_path) {
		*ret = 1;
	} else {
		long tmp = count;

		if (atomic_long_try_cmpxchg_acquire(&sem->count, &tmp,
						    tmp + RWSEM_READER_BIAS))
			*ret = 1;
		else
			*ret = 0;
	}

	if (*ret == 1) {
		atomic64_inc(&rwsem_priority_bypass_count);
		if (locking_opt_debug(LK_DEBUG_PRINTK))
			pr_debug("rwsem %p bypassed by pid %d\n",
				 sem, current->pid);
	} else if (rwsem_get_process_type(current) != RWSEM_PROCESS_NORMAL) {
		atomic64_inc(&rwsem_priority_blocked_count);
	}
}

static int rwsem_priority_stats_show(struct seq_file *m, void *v)
{
	u64 bypass = atomic64_read(&rwsem_priority_bypass_count);
	u64 blocked = atomic64_read(&rwsem_priority_blocked_count);
	u64 attempt = atomic64_read(&rwsem_priority_attempt_count);

	seq_printf(m, "enabled %u\n",
		   static_key_enabled(&lk_rwsem_prio_key) ? 1 : 0);
	seq_printf(m, "bypass_count %llu\n", bypass);
	seq_printf(m, "blocked_count %llu\n", blocked);
	seq_printf(m, "attempt_count %llu\n", attempt);
	seq_printf(m, "normal_threshold_ms %u\n",
		   rwsem_priority_normal_threshold);
	seq_printf(m, "ux_threshold_ms %u\n", rwsem_priority_ux_threshold);
	seq_printf(m, "osq_spin_total %llu\n",
		   atomic64_read(&rwsem_opt_spin_total_cnt));
	seq_printf(m, "osq_spin_timeout_exit %llu\n",
		   atomic64_read(&rwsem_opt_spin_timeout_exit_cnt));
	return 0;
}

static int rwsem_priority_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, rwsem_priority_stats_show, NULL);
}

static const struct proc_ops rwsem_priority_stats_proc_ops = {
	.proc_open	= rwsem_priority_stats_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static struct proc_dir_entry *rwsem_stats_entry;

int register_rwsem_vendor_hooks(void)
{
	int ret;

	parse_rwsem_bypass_dts();
	rwsem_init_wait_thresholds();

	ret = register_trace_android_vh_rwsem_init(
		android_vh_rwsem_init_handler, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_alter_rwsem_list_add(
		android_vh_alter_rwsem_list_add_handler, NULL);
	if (ret)
		goto err_init;

	ret = register_trace_android_vh_rwsem_opt_spin_start(
		android_vh_rwsem_opt_spin_start_handler, NULL);
	if (ret)
		goto err_list_add;

	ret = register_trace_android_vh_rwsem_opt_spin_finish(
		android_vh_rwsem_opt_spin_finish_handler, NULL);
	if (ret)
		goto err_spin_start;

	ret = register_trace_android_vh_rwsem_can_spin_on_owner(
		android_vh_rwsem_can_spin_on_owner_handler, NULL);
	if (ret)
		goto err_spin_finish;

	ret = register_trace_android_vh_rwsem_read_wait_finish(
		android_vh_rwsem_read_wait_finish_handler, NULL);
	if (ret)
		goto err_can_spin;

	ret = register_trace_android_vh_rwsem_write_wait_finish(
		android_vh_rwsem_write_wait_finish_handler, NULL);
	if (ret)
		goto err_read_fin;

	ret = register_trace_android_vh_rwsem_read_trylock_failed(
		android_vh_rwsem_read_trylock_failed_handler, NULL);
	if (ret)
		goto err_write_fin;

	if (d_oplus_locking) {
		rwsem_stats_entry = proc_create("rwsem_priority_stats", 0444,
						d_oplus_locking,
						&rwsem_priority_stats_proc_ops);
		if (!rwsem_stats_entry)
			pr_warn("failed to create rwsem_priority_stats\n");
	}

	return 0;

err_write_fin:
	unregister_trace_android_vh_rwsem_write_wait_finish(
		android_vh_rwsem_write_wait_finish_handler, NULL);
err_read_fin:
	unregister_trace_android_vh_rwsem_read_wait_finish(
		android_vh_rwsem_read_wait_finish_handler, NULL);
err_can_spin:
	unregister_trace_android_vh_rwsem_can_spin_on_owner(
		android_vh_rwsem_can_spin_on_owner_handler, NULL);
err_spin_finish:
	unregister_trace_android_vh_rwsem_opt_spin_finish(
		android_vh_rwsem_opt_spin_finish_handler, NULL);
err_spin_start:
	unregister_trace_android_vh_rwsem_opt_spin_start(
		android_vh_rwsem_opt_spin_start_handler, NULL);
err_list_add:
	unregister_trace_android_vh_alter_rwsem_list_add(
		android_vh_alter_rwsem_list_add_handler, NULL);
err_init:
	unregister_trace_android_vh_rwsem_init(
		android_vh_rwsem_init_handler, NULL);
	return ret;
}

void unregister_rwsem_vendor_hooks(void)
{
	if (rwsem_stats_entry && d_oplus_locking) {
		remove_proc_entry("rwsem_priority_stats", d_oplus_locking);
		rwsem_stats_entry = NULL;
	}

	unregister_trace_android_vh_rwsem_read_trylock_failed(
		android_vh_rwsem_read_trylock_failed_handler, NULL);
	unregister_trace_android_vh_rwsem_write_wait_finish(
		android_vh_rwsem_write_wait_finish_handler, NULL);
	unregister_trace_android_vh_rwsem_read_wait_finish(
		android_vh_rwsem_read_wait_finish_handler, NULL);
	unregister_trace_android_vh_rwsem_can_spin_on_owner(
		android_vh_rwsem_can_spin_on_owner_handler, NULL);
	unregister_trace_android_vh_rwsem_opt_spin_finish(
		android_vh_rwsem_opt_spin_finish_handler, NULL);
	unregister_trace_android_vh_rwsem_opt_spin_start(
		android_vh_rwsem_opt_spin_start_handler, NULL);
	unregister_trace_android_vh_alter_rwsem_list_add(
		android_vh_alter_rwsem_list_add_handler, NULL);
	unregister_trace_android_vh_rwsem_init(
		android_vh_rwsem_init_handler, NULL);
}
