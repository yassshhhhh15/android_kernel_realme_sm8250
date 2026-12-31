// SPDX-License-Identifier: GPL-2.0-only
/*
 * Zero-allocation synchronous Binder UX inheritance for OPLUS sched assist.
 *
 * Uses single-word atomic bitfields in binder_transaction->android_oem_data1
 * and task_struct->android_oem_data1[SA_INHERIT_STATE], paired with a refcounted
 * target task pointer in binder_transaction->android_vendor_data1 so every
 * acquired transaction is guaranteed to release once across normal replies,
 * error replies, copy failures, and thread teardown without PID reuse hazards.
 */

#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/jump_label.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/tracepoint.h>
#include <trace/hooks/binder.h>

#include "binder_internal.h"
#include "sa_binder.h"
#include "sa_task.h"
#include "sa_trace.h"

static DEFINE_STATIC_KEY_FALSE(oplus_sa_binder_key);
static DEFINE_MUTEX(binder_control_lock);
static u32 sa_binder_budget_ticks = SA_BINDER_DEFAULT_BUDGET_TICKS;

struct sa_binder_stats {
	atomic64_t tagged;
	atomic64_t acquired;
	atomic64_t released;
	atomic64_t live;
	atomic64_t fallback_free_release;
	atomic64_t hmbird_notifies;
	atomic64_t rejected_async;
	atomic64_t rejected_self;
	atomic64_t rejected_depth;
	atomic64_t rejected_expired;
	atomic64_t rejected_exiting;
	atomic64_t rejected_overflow;
	atomic64_t underflow;
};

static struct sa_binder_stats binder_stats;
static DEFINE_PER_CPU(unsigned long, binder_next_trace);

static inline u32 sa_binder_now_ticks(void)
{
	return (u32)(ktime_get_mono_fast_ns() >> SA_BINDER_TICK_SHIFT);
}

static void sa_binder_trace_event(const char *op, int debug_id,
				  pid_t from_tid, pid_t to_tid,
				  u32 ux_type, u32 depth, u32 refs)
{
	unsigned long *next;
	unsigned long now;

	if (!trace_oplus_sa_binder_enabled())
		return;
	preempt_disable();
	next = this_cpu_ptr(&binder_next_trace);
	now = jiffies;
	if (!*next || time_after_eq(now, *next)) {
		*next = now + msecs_to_jiffies(10);
		trace_oplus_sa_binder(op, debug_id, from_tid, to_tid,
				      ux_type, depth, refs);
	}
	preempt_enable();
}

u32 sa_binder_task_ux(struct task_struct *task)
{
	u64 word;

	if (!task)
		return 0;
	word = READ_ONCE(task->android_oem_data1[SA_INHERIT_STATE]);
	if (likely(!word))
		return 0;
	return sa_binder_eval_task_ux(word, (u16)READ_ONCE(task->self_exec_id),
				      sa_binder_now_ticks());
}

static int sa_binder_task_inc(struct task_struct *task, u32 ux_type, u32 depth,
			      u32 deadline, u32 now, bool *became_active,
			      u32 *new_refs)
{
	u64 *slot = &task->android_oem_data1[SA_INHERIT_STATE];
	u16 exec_gen = (u16)READ_ONCE(task->self_exec_id);
	u64 old, next;
	int ret;

	old = READ_ONCE(*slot);
	do {
		ret = sa_binder_task_apply_inc(old, ux_type, depth, deadline,
					       exec_gen, now, &next,
					       became_active);
		if (ret)
			return ret;
	} while (!try_cmpxchg64(slot, &old, next));

	*new_refs = sa_binh_refs(next);
	return 0;
}

static int sa_binder_task_dec(struct task_struct *task, bool *became_inactive,
			      u32 *new_refs)
{
	u64 *slot = &task->android_oem_data1[SA_INHERIT_STATE];
	u64 old, next;
	int ret;

	old = READ_ONCE(*slot);
	do {
		ret = sa_binder_task_apply_dec(old, &next, became_inactive);
		if (ret)
			return ret;
	} while (!try_cmpxchg64(slot, &old, next));

	*new_refs = sa_binh_refs(next);
	return 0;
}

static void sa_binder_proc_transaction_cb(void *unused,
					  struct task_struct *caller_task,
					  struct task_struct *binder_proc_task,
					  struct task_struct *binder_th_task,
					  int node_debug_id,
					  struct binder_transaction *t,
					  bool pending_async)
{
	u64 inherit_word, tagged = 0;
	u32 static_ux, now, budget;
	u16 exec_gen;
	int ret;

	if (!static_branch_unlikely(&oplus_sa_binder_key))
		return;
	if (!t || !caller_task || t->is_reply)
		return;

	static_ux = sa_task_static_system_ux(caller_task);
	inherit_word = READ_ONCE(caller_task->android_oem_data1[SA_INHERIT_STATE]);
	if (!static_ux && !inherit_word)
		return;

	if ((t->flags & TF_ONE_WAY) || t->is_async) {
		atomic64_inc(&binder_stats.rejected_async);
		return;
	}

	exec_gen = (u16)READ_ONCE(caller_task->self_exec_id);
	now = sa_binder_now_ticks();
	budget = READ_ONCE(sa_binder_budget_ticks);

	ret = sa_binder_eval_sender(static_ux, inherit_word, exec_gen,
				    now, budget, &tagged);
	if (ret == -ETIMEDOUT) {
		atomic64_inc(&binder_stats.rejected_expired);
		return;
	}
	if (ret == -ELOOP) {
		atomic64_inc(&binder_stats.rejected_depth);
		return;
	}
	if (ret)
		return;

	WRITE_ONCE(t->android_oem_data1, tagged);
	atomic64_inc(&binder_stats.tagged);
}

static void sa_binder_set_priority_cb(void *unused,
				      struct binder_transaction *t,
				      struct task_struct *task)
{
	u64 old, acq;
	u32 ux_type, depth, deadline, now, refs = 0;
	bool became_active = false;
	bool dummy_inactive = false;
	int ret;

	if (!t || !task)
		return;

	old = READ_ONCE(t->android_oem_data1);
	if (sa_btxn_state(old) != SA_BTXN_TAGGED)
		return;
	if (!static_branch_unlikely(&oplus_sa_binder_key))
		return;

	if (!task->mm || (task->flags & (PF_KTHREAD | PF_EXITING))) {
		atomic64_inc(&binder_stats.rejected_exiting);
		return;
	}
	if (t->from_tid == task->pid) {
		atomic64_inc(&binder_stats.rejected_self);
		return;
	}

	ux_type = sa_btxn_ux(old);
	depth = sa_btxn_depth(old);
	deadline = sa_btxn_deadline(old);
	now = sa_binder_now_ticks();

	if (!sa_binder_time_before(now, deadline)) {
		atomic64_inc(&binder_stats.rejected_expired);
		return;
	}

	get_task_struct(task);
	ret = sa_binder_task_inc(task, ux_type, depth, deadline, now,
				 &became_active, &refs);
	if (ret) {
		put_task_struct(task);
		if (ret == -EOVERFLOW)
			atomic64_inc(&binder_stats.rejected_overflow);
		return;
	}

	WRITE_ONCE(t->android_vendor_data1, (u64)(uintptr_t)task);
	acq = sa_btxn_with_state(old, SA_BTXN_ACQUIRED);
	if (cmpxchg64_release(&t->android_oem_data1, old, acq) != old) {
		WRITE_ONCE(t->android_vendor_data1, 0);
		sa_binder_task_dec(task, &dummy_inactive, &refs);
		put_task_struct(task);
		return;
	}

	atomic64_inc(&binder_stats.acquired);
	atomic64_inc(&binder_stats.live);

	if (became_active && !sa_task_has_static_ux(task)) {
		if (sa_notify_hmbird_ux(task, (int)(ux_type | SA_TYPE_INHERIT)))
			atomic64_inc(&binder_stats.hmbird_notifies);
	}

	sa_binder_trace_event("acquire", t->debug_id, t->from_tid, task->pid,
			      ux_type, depth, refs);
}

/*
 * Unified idempotent release path. Runs even after runtime disable so every
 * in-flight acquired transaction balances cleanly back to live == 0.
 */
static void sa_binder_release_txn(struct binder_transaction *t, bool fallback)
{
	struct task_struct *target;
	u64 cur, rel;
	u32 refs = 0;
	bool became_inactive = false;
	int ret;

	if (!t)
		return;

	/* Pair with cmpxchg64_release() after storing target task pointer. */
	cur = smp_load_acquire(&t->android_oem_data1);
	if (sa_btxn_state(cur) != SA_BTXN_ACQUIRED)
		return;

	target = (struct task_struct *)(uintptr_t)READ_ONCE(t->android_vendor_data1);
	rel = sa_btxn_with_state(cur, SA_BTXN_RELEASED);
	if (cmpxchg64(&t->android_oem_data1, cur, rel) != cur)
		return;

	WRITE_ONCE(t->android_vendor_data1, 0);
	if (WARN_ON_ONCE(!target))
		return;

	ret = sa_binder_task_dec(target, &became_inactive, &refs);
	if (ret) {
		WARN_ON_ONCE(1);
		atomic64_inc(&binder_stats.underflow);
	} else {
		atomic64_inc(&binder_stats.released);
		atomic64_dec(&binder_stats.live);
		if (fallback)
			atomic64_inc(&binder_stats.fallback_free_release);
		if (became_inactive && !sa_task_has_static_ux(target)) {
			if (sa_notify_hmbird_ux(target, 0))
				atomic64_inc(&binder_stats.hmbird_notifies);
		}
		sa_binder_trace_event(fallback ? "free_release" : "release",
				      t->debug_id, t->from_tid, target->pid,
				      sa_btxn_ux(cur), sa_btxn_depth(cur), refs);
	}

	put_task_struct(target);
}

static void sa_binder_restore_priority_cb(void *unused,
					  struct binder_transaction *t)
{
	sa_binder_release_txn(t, false);
}

static void sa_binder_free_oem_cb(void *unused, struct binder_transaction *t)
{
	sa_binder_release_txn(t, true);
}

static int binder_enable_get(void *data, u64 *val)
{
	*val = static_branch_unlikely(&oplus_sa_binder_key) ? 1 : 0;
	return 0;
}

static int binder_enable_set(void *data, u64 val)
{
	if (val > 1)
		return -EINVAL;
	mutex_lock(&binder_control_lock);
	if (val)
		static_branch_enable(&oplus_sa_binder_key);
	else
		static_branch_disable(&oplus_sa_binder_key);
	mutex_unlock(&binder_control_lock);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(binder_enable_fops, binder_enable_get,
			 binder_enable_set, "%llu\n");

static int binder_budget_get(void *data, u64 *val)
{
	*val = READ_ONCE(sa_binder_budget_ticks);
	return 0;
}

static int binder_budget_set(void *data, u64 val)
{
	if (val < SA_BINDER_MIN_BUDGET_TICKS ||
	    val > SA_BINDER_MAX_BUDGET_TICKS)
		return -EINVAL;
	WRITE_ONCE(sa_binder_budget_ticks, (u32)val);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(binder_budget_fops, binder_budget_get,
			 binder_budget_set, "%llu\n");

static int binder_stats_show(struct seq_file *m, void *unused)
{
	s64 acquired = atomic64_read(&binder_stats.acquired);
	s64 released = atomic64_read(&binder_stats.released);
	s64 live = atomic64_read(&binder_stats.live);

	seq_printf(m, "enabled=%u\n",
		   static_branch_unlikely(&oplus_sa_binder_key) ? 1U : 0U);
	seq_printf(m, "budget_ticks=%u\n", READ_ONCE(sa_binder_budget_ticks));
	seq_printf(m, "max_depth=%u\n", SA_BINDER_MAX_DEPTH);
	seq_printf(m, "tagged=%lld\n", atomic64_read(&binder_stats.tagged));
	seq_printf(m, "acquired=%lld\n", acquired);
	seq_printf(m, "released=%lld\n", released);
	seq_printf(m, "live=%lld\n", live);
	seq_printf(m, "balance_delta=%lld\n", (acquired - released) - live);
	seq_printf(m, "fallback_free_release=%lld\n",
		   atomic64_read(&binder_stats.fallback_free_release));
	seq_printf(m, "hmbird_notifies=%lld\n",
		   atomic64_read(&binder_stats.hmbird_notifies));
	seq_printf(m, "rejected_async=%lld\n",
		   atomic64_read(&binder_stats.rejected_async));
	seq_printf(m, "rejected_self=%lld\n",
		   atomic64_read(&binder_stats.rejected_self));
	seq_printf(m, "rejected_depth=%lld\n",
		   atomic64_read(&binder_stats.rejected_depth));
	seq_printf(m, "rejected_expired=%lld\n",
		   atomic64_read(&binder_stats.rejected_expired));
	seq_printf(m, "rejected_exiting=%lld\n",
		   atomic64_read(&binder_stats.rejected_exiting));
	seq_printf(m, "rejected_overflow=%lld\n",
		   atomic64_read(&binder_stats.rejected_overflow));
	seq_printf(m, "underflow=%lld\n",
		   atomic64_read(&binder_stats.underflow));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(binder_stats);

static int __init sa_binder_init(void)
{
	struct dentry *dir;
	int ret;

	ret = register_trace_android_vh_binder_proc_transaction(
		sa_binder_proc_transaction_cb, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_binder_set_priority(
		sa_binder_set_priority_cb, NULL);
	if (ret)
		goto err_unreg_proc_txn;

	ret = register_trace_android_vh_binder_restore_priority(
		sa_binder_restore_priority_cb, NULL);
	if (ret)
		goto err_unreg_set_prio;

	ret = register_trace_android_vh_free_oem_binder_struct(
		sa_binder_free_oem_cb, NULL);
	if (ret)
		goto err_unreg_restore_prio;

	dir = debugfs_create_dir("oplus_sa_binder", NULL);
	if (!IS_ERR(dir)) {
		debugfs_create_file("enable", 0600, dir, NULL,
				    &binder_enable_fops);
		debugfs_create_file("budget_ticks", 0600, dir, NULL,
				    &binder_budget_fops);
		debugfs_create_file("stats", 0400, dir, NULL,
				    &binder_stats_fops);
	}
	return 0;

err_unreg_restore_prio:
	unregister_trace_android_vh_binder_restore_priority(
		sa_binder_restore_priority_cb, NULL);
err_unreg_set_prio:
	unregister_trace_android_vh_binder_set_priority(
		sa_binder_set_priority_cb, NULL);
err_unreg_proc_txn:
	unregister_trace_android_vh_binder_proc_transaction(
		sa_binder_proc_transaction_cb, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}
late_initcall(sa_binder_init);
