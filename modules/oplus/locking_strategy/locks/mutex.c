// SPDX-License-Identifier: GPL-2.0-only
/*
 * Mutex UX waiter priority ordering and task-local optimistic spin cap.
 *
 * Omitted sub-features on SM8250 Linux 6.18:
 *   - mutex->android_oem_data1 UX waiter counter: __mutex_init() and
 *     __MUTEX_INITIALIZER do not zero android_oem_data1, so pre-insmod
 *     mutexes may hold uninitialized heap data.
 *   - set_inherit_ux/unset_inherit_ux (INHERIT_UX_MUTEX): oplus_sched_assist
 *     does not export generic lock UX-inheritance APIs.
 *
 * Copyright (C) 2020-2026 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_locking_strategy: " fmt

#include <linux/atomic.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/oplus_sched_assist.h>
#include <linux/sched/clock.h>
#include <linux/sched/rt.h>
#include <trace/hooks/dtask.h>

#include "../locking_main.h"

/* Must match kernel/locking/mutex.h for !CONFIG_PREEMPT_RT. */
struct mutex_waiter {
	struct list_head	list;
	struct task_struct	*task;
	struct ww_acquire_ctx	*ww_ctx;
#ifdef CONFIG_DEBUG_MUTEXES
	void			*magic;
#endif
};

#define MUTEX_FLAG_HANDOFF	0x02UL

static int mutex_opt_spin_time_threshold = NSEC_PER_USEC * 60;
static int mutex_ux_opt_spin_time_threshold = NSEC_PER_USEC * 100;
static atomic64_t mutex_opt_spin_total_cnt = ATOMIC64_INIT(0);
static atomic64_t mutex_opt_spin_timeout_exit_cnt = ATOMIC64_INIT(0);

module_param(mutex_opt_spin_time_threshold, int, 0644);
module_param(mutex_ux_opt_spin_time_threshold, int, 0644);

static void mutex_list_add_ux(struct list_head *entry, struct list_head *head)
{
	struct mutex_waiter *waiter;

	list_for_each_entry(waiter, head, list) {
		if (!test_task_ux(waiter->task)) {
			list_add_tail(entry, &waiter->list);
			return;
		}
	}

	list_add_tail(entry, head);
}

static void android_vh_alter_mutex_list_add_handler(void *unused,
						    struct mutex *lock,
						    struct mutex_waiter *waiter,
						    struct list_head *list,
						    bool *already_on_list)
{
	struct list_head *head = list;

	if (!static_branch_unlikely(&lk_mutex_key))
		return;

	if (!lock || !waiter || !list || *already_on_list)
		return;

	if (!test_task_ux(current))
		return;

	/* Preserve first waiter when handoff is pending to avoid starvation. */
	if ((atomic_long_read(&lock->owner) & MUTEX_FLAG_HANDOFF) &&
	    !list_empty(list))
		head = list->next;

	mutex_list_add_ux(&waiter->list, head);
	*already_on_list = true;
}

static void android_vh_mutex_opt_spin_start_handler(void *unused,
						    struct mutex *lock,
						    bool *time_out,
						    int *cnt)
{
	u64 start, now, delta, limit;

	if (!static_branch_unlikely(&lk_osq_key))
		return;

	start = lk_task_opt_spin_read(current);
	if (!start) {
		atomic64_inc(&mutex_opt_spin_total_cnt);
		now = sched_clock() & LK_OPT_SPIN_NS_MASK;
		/* Avoid 0 sentinel collision. */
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
		(u64)max(mutex_ux_opt_spin_time_threshold, 0) :
		(u64)max(mutex_opt_spin_time_threshold, 0);

	if (limit && delta > limit) {
		atomic64_inc(&mutex_opt_spin_timeout_exit_cnt);
		*time_out = true;
	}
}

static void android_vh_mutex_opt_spin_finish_handler(void *unused,
						     struct mutex *lock,
						     bool taken)
{
	if (!static_branch_unlikely(&lk_osq_key))
		return;

	if (lk_task_opt_spin_read(current))
		lk_task_opt_spin_write(current, 0);
}

int register_mutex_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_alter_mutex_list_add(
		android_vh_alter_mutex_list_add_handler, NULL);
	if (ret) {
		pr_err("register alter_mutex_list_add failed: %d\n", ret);
		return ret;
	}

	ret = register_trace_android_vh_mutex_opt_spin_start(
		android_vh_mutex_opt_spin_start_handler, NULL);
	if (ret) {
		pr_err("register mutex_opt_spin_start failed: %d\n", ret);
		goto err_list_add;
	}

	ret = register_trace_android_vh_mutex_opt_spin_finish(
		android_vh_mutex_opt_spin_finish_handler, NULL);
	if (ret) {
		pr_err("register mutex_opt_spin_finish failed: %d\n", ret);
		goto err_spin_start;
	}

	return 0;

err_spin_start:
	unregister_trace_android_vh_mutex_opt_spin_start(
		android_vh_mutex_opt_spin_start_handler, NULL);
err_list_add:
	unregister_trace_android_vh_alter_mutex_list_add(
		android_vh_alter_mutex_list_add_handler, NULL);
	return ret;
}

void unregister_mutex_vendor_hooks(void)
{
	unregister_trace_android_vh_mutex_opt_spin_finish(
		android_vh_mutex_opt_spin_finish_handler, NULL);
	unregister_trace_android_vh_mutex_opt_spin_start(
		android_vh_mutex_opt_spin_start_handler, NULL);
	unregister_trace_android_vh_alter_mutex_list_add(
		android_vh_alter_mutex_list_add_handler, NULL);
}
