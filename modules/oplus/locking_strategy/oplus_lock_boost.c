// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lock boost preemption delay via per-CPU hrtimers.
 *
 * Uses android_vh_lock_delay_schedule, android_vh_lock_task_fork, and
 * android_vh_lock_task_exit (all unregisterable DECLARE_HOOKs).
 * Gated behind lk_lock_boost_key (default disabled).
 *
 * Copyright (C) 2025-2026 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_locking_strategy: " fmt

#include <linux/cpumask.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/thread_info.h>
#include <linux/tracepoint.h>
#include <trace/hooks/dtask.h>

#include "locking_main.h"
#include "oplus_lock_boost.h"
#include "shared_mem_channel.h"

/* Matches kernel/sched/core.c. */
#define SM_PREEMPT	1

static DEFINE_PER_CPU(struct hrtimer, lock_boost_timer);
static DEFINE_PER_CPU(struct task_struct *, lock_boost_timer_owner);
static bool lock_boost_timers_ready;

#ifdef CONFIG_SCHED_HRTICK
static enum hrtimer_restart lock_boost_timer_callback(struct hrtimer *timer)
{
	struct task_struct *owner;

	owner = __this_cpu_read(lock_boost_timer_owner);
	__this_cpu_write(lock_boost_timer_owner, NULL);

	if (owner) {
		if (owner == current) {
			set_tsk_thread_flag(owner, TIF_NEED_RESCHED);
			set_preempt_need_resched();
			lk_task_flag_set(owner, LK_TASK_LOCK_BOOST_TICKOUT_BIT);
		}
		put_task_struct(owner);
	}

	return HRTIMER_NORESTART;
}

static void lock_boost_timer_init(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct hrtimer *timer = &per_cpu(lock_boost_timer, cpu);

		hrtimer_setup(timer, lock_boost_timer_callback, CLOCK_MONOTONIC,
			      HRTIMER_MODE_REL_HARD);
		per_cpu(lock_boost_timer_owner, cpu) = NULL;
	}
	lock_boost_timers_ready = true;
}

static void hrtick_local_start(u64 delay_ns)
{
	struct hrtimer *timer = this_cpu_ptr(&lock_boost_timer);
	struct task_struct *prev_owner;

	if (hrtimer_is_queued(timer) &&
	    __this_cpu_read(lock_boost_timer_owner) == current)
		return;

	hrtimer_cancel(timer);

	prev_owner = __this_cpu_read(lock_boost_timer_owner);
	if (prev_owner) {
		__this_cpu_write(lock_boost_timer_owner, NULL);
		put_task_struct(prev_owner);
	}

	lk_task_flag_set(current, LK_TASK_LOCK_BOOST_COUNT_BIT);
	get_task_struct(current);
	__this_cpu_write(lock_boost_timer_owner, current);
	hrtimer_start(timer, ns_to_ktime(delay_ns), HRTIMER_MODE_REL_HARD);
}

static void hrtick_local_cancel(void)
{
	struct task_struct *owner;

	hrtimer_cancel(this_cpu_ptr(&lock_boost_timer));
	owner = __this_cpu_read(lock_boost_timer_owner);
	if (owner) {
		__this_cpu_write(lock_boost_timer_owner, NULL);
		put_task_struct(owner);
	}
}
#else
static void lock_boost_timer_init(void) { }
static void hrtick_local_start(u64 delay_ns) { }
static void hrtick_local_cancel(void) { }
#endif

void lock_boost_cancel_all_timers(void)
{
#ifdef CONFIG_SCHED_HRTICK
	int cpu;

	if (!lock_boost_timers_ready)
		return;

	for_each_possible_cpu(cpu) {
		struct task_struct *owner;

		hrtimer_cancel(&per_cpu(lock_boost_timer, cpu));
		owner = xchg(&per_cpu(lock_boost_timer_owner, cpu), NULL);
		if (owner)
			put_task_struct(owner);
	}
#endif
}

static bool task_is_lock_owner(struct task_struct *prev)
{
	struct sched_boost_shm *shm = get_proc_shm();
	u32 pid;

	if (!shm)
		return false;

	pid = (u32)prev->pid;
	return (READ_ONCE(shm->flag1) && READ_ONCE(shm->tid1) == pid) ||
	       (READ_ONCE(shm->flag2) && READ_ONCE(shm->tid2) == pid) ||
	       (READ_ONCE(shm->flag3) && READ_ONCE(shm->tid3) == pid);
}

static bool lock_delay_resched_allowed(struct task_struct *prev)
{
	unsigned int delay_us = READ_ONCE(sysctl_sched_preempt_delay_us);

	if (!IS_ENABLED(CONFIG_SCHED_HRTICK) || !delay_us)
		return false;

	if (lk_task_flag_test(prev, LK_TASK_LOCK_BOOST_TICKOUT_BIT))
		return false;

	if (!hrtimer_is_queued(this_cpu_ptr(&lock_boost_timer)) &&
	    lk_task_flag_test(prev, LK_TASK_LOCK_BOOST_COUNT_BIT))
		return false;

	return true;
}

static void android_vh_lock_delay_schedule_handler(void *unused,
						   struct task_struct *prev,
						   int sched_mode,
						   bool *ext_slice)
{
	unsigned int delay_us;

	if (!static_branch_unlikely(&lk_lock_boost_key))
		return;

	if (!prev || !ext_slice)
		return;

	if (!(sched_mode & SM_PREEMPT)) {
		if (__this_cpu_read(lock_boost_timer_owner) == prev)
			hrtick_local_cancel();
		lk_task_flag_clear(prev, LK_TASK_LOCK_BOOST_TICKOUT_BIT);
		lk_task_flag_clear(prev, LK_TASK_LOCK_BOOST_COUNT_BIT);
		*ext_slice = false;
		return;
	}

	if (task_is_lock_owner(prev) && lock_delay_resched_allowed(prev)) {
		delay_us = READ_ONCE(sysctl_sched_preempt_delay_us);
		clear_tsk_need_resched(prev);
		clear_preempt_need_resched();
		*ext_slice = true;
		hrtick_local_start((u64)delay_us * NSEC_PER_USEC);
		if (READ_ONCE(sysctl_lock_boost_debug_enable))
			pr_debug("lock_boost extended slice for pid %d (%u us)\n",
				 prev->pid, delay_us);
		return;
	}

	if (__this_cpu_read(lock_boost_timer_owner) == prev)
		hrtick_local_cancel();
	lk_task_flag_clear(prev, LK_TASK_LOCK_BOOST_TICKOUT_BIT);
	lk_task_flag_clear(prev, LK_TASK_LOCK_BOOST_COUNT_BIT);
	*ext_slice = false;
}

static void android_vh_lock_task_fork_handler(void *unused,
					      struct task_struct *p)
{
	if (!p)
		return;

	lk_task_flag_clear(p, LK_TASK_LOCK_BOOST_TICKOUT_BIT);
	lk_task_flag_clear(p, LK_TASK_LOCK_BOOST_COUNT_BIT);
}

static void android_vh_lock_task_exit_handler(void *unused,
					      struct task_struct *tsk)
{
	if (!tsk)
		return;

	if (__this_cpu_read(lock_boost_timer_owner) == tsk)
		hrtick_local_cancel();

	lk_task_flag_clear(tsk, LK_TASK_LOCK_BOOST_TICKOUT_BIT);
	lk_task_flag_clear(tsk, LK_TASK_LOCK_BOOST_COUNT_BIT);
}

int register_lock_boost_vendor_hooks(void)
{
	int ret;

	lock_boost_timer_init();

	ret = register_trace_android_vh_lock_delay_schedule(
		android_vh_lock_delay_schedule_handler, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_lock_task_fork(
		android_vh_lock_task_fork_handler, NULL);
	if (ret)
		goto err_delay;

	ret = register_trace_android_vh_lock_task_exit(
		android_vh_lock_task_exit_handler, NULL);
	if (ret)
		goto err_fork;

	return 0;

err_fork:
	unregister_trace_android_vh_lock_task_fork(
		android_vh_lock_task_fork_handler, NULL);
err_delay:
	unregister_trace_android_vh_lock_delay_schedule(
		android_vh_lock_delay_schedule_handler, NULL);
	return ret;
}

void unregister_lock_boost_vendor_hooks(void)
{
	unregister_trace_android_vh_lock_task_exit(
		android_vh_lock_task_exit_handler, NULL);
	unregister_trace_android_vh_lock_task_fork(
		android_vh_lock_task_fork_handler, NULL);
	unregister_trace_android_vh_lock_delay_schedule(
		android_vh_lock_delay_schedule_handler, NULL);
	tracepoint_synchronize_unregister();
	lock_boost_cancel_all_timers();
	lock_boost_timers_ready = false;
}
