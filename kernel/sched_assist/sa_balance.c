// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023-2024 Oplus. All rights reserved.
 *
 * Balance UX tasks between CPUs. A UX task that waits for its CPU for too long
 * is moved to a CPU without UX and RT tasks, on the tick of either CPU or when
 * a CPU is about to go idle. A UX task that runs on a small CPU for too long is
 * moved to a bigger one.
 */

#include <linux/cpuidle.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#include "../sched/sched.h"
#include "../sched/walt.h"
#include "sched_assist_common.h"
#include "sa_balance.h"
#ifdef CONFIG_OPLUS_FEATURE_FRAME_BOOST
#include "../tuning/frame_group.h"
#endif

#define LB_UX_TYPES		(SA_TYPE_LIGHT | SA_TYPE_HEAVY | SA_TYPE_ANIMATOR)
#define LB_RUNNING_NS		(7 * NSEC_PER_MSEC)
#define LB_WAITING_NS		(2 * NSEC_PER_MSEC)
#define LB_NEWIDLE_NS		(500 * NSEC_PER_USEC)
#define LB_EXIT_LATENCY_US	2000
/* UX tasks with less util than this may move to the small CPUs */
#define LB_SMALL_UTIL		51

extern struct ux_sched_cputopo ux_sched_cputopo;

static unsigned int lb_enable __read_mostly = 1;

enum lb_event {
	LB_TICK_RUNNING,
	LB_TICK_PUSH,
	LB_TICK_PULL,
	LB_NEWIDLE,
	LB_NR_EVENTS,
};

static const char * const lb_event_names[LB_NR_EVENTS] = {
	"tick_running_ux",
	"tick_runnable_ux",
	"tick_pull_runnable_ux",
	"newidle_runnable_ux",
};

static atomic_long_t lb_stat[LB_NR_EVENTS];

static bool lb_enabled(void)
{
	return READ_ONCE(lb_enable) && sysctl_sched_assist_enabled &&
	       ux_sched_cputopo.cls_nr > 1;
}

/* Clusters are sorted by capacity */
static int lb_cluster(int cpu)
{
	int i;

	for (i = 0; i < ux_sched_cputopo.cls_nr; i++)
		if (cpumask_test_cpu(cpu, &ux_sched_cputopo.sched_cls[i].cpus))
			return i;

	return 0;
}

/* The n-th cluster to search: the own one, then bigger ones, then smaller ones */
static int lb_walk_cluster(int cls, int n)
{
	int cls_nr = ux_sched_cputopo.cls_nr;

	return n < cls_nr - cls ? cls + n : cls_nr - 1 - n;
}

static bool lb_cpu_usable(int cpu)
{
	return cpu_active(cpu) && !cpu_isolated(cpu);
}

/* No UX or RT task runs or waits on this CPU */
static bool lb_cpu_free(struct rq *rq)
{
	struct task_struct *curr = READ_ONCE(rq->curr);

	return curr->prio >= MAX_RT_PRIO &&
	       !(READ_ONCE(curr->ux_state) & POSSIBLE_UX_MASK) &&
	       list_empty(&rq->ux_thread_list) && !rq->rt.rt_nr_running;
}

/* Is it worth to take the lock of this rq to look for a waiting UX task? */
static bool lb_may_have_waiting(struct rq *rq)
{
	return READ_ONCE(rq->nr_running) > 1 && !list_empty(&rq->ux_thread_list);
}

static bool lb_small_task(struct task_struct *p)
{
	return p->ravg.demand_scaled < LB_SMALL_UTIL &&
	       scale_demand(p->ravg.sum) < LB_SMALL_UTIL;
}

static bool lb_can_use_cpu(struct task_struct *p, int src_cpu, int dst_cpu)
{
	int dst_cls = lb_cluster(dst_cpu);

	if (!cpumask_test_cpu(dst_cpu, &p->cpus_allowed))
		return false;

	if (!dst_cls && lb_cluster(src_cpu) && !lb_small_task(p))
		return false;

	/* Heavy tasks belong on the biggest CPUs while an app is launched */
	if (sched_assist_scene(SA_LAUNCH) && (p->ux_state & SA_TYPE_HEAVY) &&
	    dst_cls != ux_sched_cputopo.cls_nr - 1)
		return false;

#ifdef CONFIG_OPLUS_FEATURE_FRAME_BOOST
	if (fbg_skip_migration(p, src_cpu, dst_cpu))
		return false;
#endif
	return true;
}

/* Called with the lock and an updated clock of rq */
static bool lb_waits_too_long(struct rq *rq, struct task_struct *p)
{
	if (p->sched_class != &fair_sched_class || !task_on_rq_queued(p) ||
	    task_running(rq, p) || rq->push_task == p)
		return false;

	if (!(p->ux_state & LB_UX_TYPES) || p->nr_cpus_allowed == 1)
		return false;

#ifdef CONFIG_CFS_BANDWIDTH
	if (p->se.cfs_rq->throttle_count)
		return false;
#endif
	/* Set when the task was enqueued or stopped running */
	return p->enqueue_time &&
	       (s64)(rq_clock(rq) - p->enqueue_time) >= (s64)LB_WAITING_NS;
}

/* dst_cpu is negative if any CPU will do */
static struct task_struct *lb_pick_waiting(struct rq *rq, int dst_cpu)
{
	struct task_struct *p, *found = NULL;
	unsigned long flags;

	lockdep_assert_held(&rq->lock);

	raw_spin_lock_irqsave(&rq->ux_list_lock, flags);
	list_for_each_entry(p, &rq->ux_thread_list, ux_entry) {
		if (task_cpu(p) != cpu_of(rq) || !lb_waits_too_long(rq, p))
			continue;

		if (dst_cpu >= 0 && !lb_can_use_cpu(p, cpu_of(rq), dst_cpu))
			continue;

		found = p;
		break;
	}
	raw_spin_unlock_irqrestore(&rq->ux_list_lock, flags);

	return found;
}

/* Called with both rq locks */
static void lb_move(struct task_struct *p, struct rq *src_rq, struct rq *dst_rq)
{
	p->on_rq = TASK_ON_RQ_MIGRATING;
	deactivate_task(src_rq, p, DEQUEUE_NOCLOCK);
	set_task_cpu(p, cpu_of(dst_rq));
	activate_task(dst_rq, p, ENQUEUE_NOCLOCK);
	p->on_rq = TASK_ON_RQ_QUEUED;
	check_preempt_curr(dst_rq, p, 0);
}

static int lb_find_cpu(struct task_struct *p, int src_cpu)
{
	int cls = lb_cluster(src_cpu);
	int n, cpu;

	for (n = 0; n < ux_sched_cputopo.cls_nr; n++) {
		int i = lb_walk_cluster(cls, n);

		for_each_cpu(cpu, &ux_sched_cputopo.sched_cls[i].cpus) {
			if (cpu != src_cpu && lb_cpu_usable(cpu) &&
			    !is_reserved(cpu) && lb_cpu_free(cpu_rq(cpu)) &&
			    lb_can_use_cpu(p, src_cpu, cpu))
				return cpu;
		}
	}

	return -1;
}

/* Move a UX task that waits on this CPU to another one */
static bool lb_push_waiting(struct rq *rq)
{
	struct task_struct *p;
	struct rq *dst_rq;
	struct rq_flags rf;
	bool moved = false;
	int cpu = -1;

	if (!lb_may_have_waiting(rq))
		return false;

	rq_lock(rq, &rf);
	update_rq_clock(rq);
	p = lb_pick_waiting(rq, -1);
	if (p) {
		cpu = lb_find_cpu(p, cpu_of(rq));
		if (cpu >= 0)
			get_task_struct(p);
	}
	rq_unlock(rq, &rf);

	if (cpu < 0)
		return false;

	dst_rq = cpu_rq(cpu);
	double_rq_lock(rq, dst_rq);
	update_rq_clock(rq);
	update_rq_clock(dst_rq);
	/* Both CPUs could change while the lock was not held */
	if (task_rq(p) == rq && lb_waits_too_long(rq, p) &&
	    lb_cpu_usable(cpu) && lb_cpu_free(dst_rq) &&
	    lb_can_use_cpu(p, cpu_of(rq), cpu)) {
		lb_move(p, rq, dst_rq);
		moved = true;
	}
	double_rq_unlock(rq, dst_rq);
	put_task_struct(p);

	return moved;
}

/* Move a UX task that waits on another CPU to this one */
static bool lb_pull_waiting(struct rq *rq)
{
	int this_cpu = cpu_of(rq);
	int cls = lb_cluster(this_cpu);
	int nr = ux_sched_cputopo.cls_nr;
	int n, cpu;

	if (!lb_cpu_usable(this_cpu) || is_reserved(this_cpu) || !lb_cpu_free(rq))
		return false;

	/* The biggest CPUs only pull from each other */
	if (cls == nr - 1)
		nr = 1;

	for (n = 0; n < nr; n++) {
		int i = lb_walk_cluster(cls, n);

		for_each_cpu(cpu, &ux_sched_cputopo.sched_cls[i].cpus) {
			struct rq *src_rq = cpu_rq(cpu);
			struct task_struct *p = NULL;

			if (cpu == this_cpu || !lb_cpu_usable(cpu) ||
			    !lb_may_have_waiting(src_rq))
				continue;

			double_rq_lock(rq, src_rq);
			update_rq_clock(rq);
			update_rq_clock(src_rq);
			if (lb_cpu_free(rq))
				p = lb_pick_waiting(src_rq, this_cpu);
			if (p)
				lb_move(p, src_rq, rq);
			double_rq_unlock(rq, src_rq);

			if (p)
				return true;
		}
	}

	return false;
}

/* Called from scheduler_tick() with interrupts off, without the rq lock */
void oplus_lb_tick(struct rq *rq)
{
	if (!lb_enabled())
		return;

	rcu_read_lock();
	if (lb_push_waiting(rq))
		atomic_long_inc(&lb_stat[LB_TICK_PUSH]);
	else if (lb_pull_waiting(rq))
		atomic_long_inc(&lb_stat[LB_TICK_PULL]);
	rcu_read_unlock();
}

/*
 * Called on the tick. Returns the CPU to move the running task to if it is a UX
 * task that runs on a small CPU for too long, or -1.
 */
int oplus_lb_up_migration_cpu(struct rq *rq, struct task_struct *curr)
{
	int src_cpu = cpu_of(rq);
	int i, cpu, found = -1;

	if (!lb_enabled() || lb_cluster(src_cpu) || rq->active_balance)
		return -1;

	if (!(curr->ux_state & LB_UX_TYPES) || curr->state != TASK_RUNNING ||
	    curr->nr_cpus_allowed == 1)
		return -1;

	if (curr->se.sum_exec_runtime - curr->se.prev_sum_exec_runtime <
	    LB_RUNNING_NS)
		return -1;

	rcu_read_lock();
	for (i = 1; i < ux_sched_cputopo.cls_nr && found < 0; i++) {
		for_each_cpu(cpu, &ux_sched_cputopo.sched_cls[i].cpus) {
			struct cpuidle_state *idle;

			if (!lb_cpu_usable(cpu) || is_reserved(cpu) ||
			    !lb_cpu_free(cpu_rq(cpu)) ||
			    !lb_can_use_cpu(curr, src_cpu, cpu))
				continue;

			idle = idle_get_state(cpu_rq(cpu));
			if (idle && idle->exit_latency > LB_EXIT_LATENCY_US)
				continue;

			found = cpu;
			break;
		}
	}
	rcu_read_unlock();

	if (found >= 0)
		atomic_long_inc(&lb_stat[LB_TICK_RUNNING]);

	return found;
}

/*
 * Called from idle_balance() with the rq lock, which can be dropped here.
 * Returns true if a UX task was moved to this CPU.
 */
bool oplus_lb_newidle(struct rq *this_rq)
{
	int this_cpu = cpu_of(this_rq);
	int cls = lb_cluster(this_cpu);
	int nr = ux_sched_cputopo.cls_nr;
	struct task_struct *p = NULL;
	int n, cpu;

	if (!lb_enabled() || this_rq->nr_running ||
	    this_rq->avg_idle < LB_NEWIDLE_NS ||
	    !READ_ONCE(this_rq->rd->overload))
		return false;

	/* The small CPUs only pull from each other */
	if (!cls)
		nr = 1;

	for (n = 0; n < nr; n++) {
		int i = lb_walk_cluster(cls, n);

		/* Leave the biggest CPUs alone while an app is launched */
		if (i > cls && i == ux_sched_cputopo.cls_nr - 1 &&
		    sched_assist_scene(SA_LAUNCH))
			continue;

		for_each_cpu(cpu, &ux_sched_cputopo.sched_cls[i].cpus) {
			struct rq *src_rq = cpu_rq(cpu);

			if (cpu == this_cpu || !lb_cpu_usable(cpu) ||
			    !lb_may_have_waiting(src_rq))
				continue;

			double_lock_balance(this_rq, src_rq);
			if (!this_rq->nr_running && lb_cpu_usable(this_cpu)) {
				update_rq_clock(this_rq);
				update_rq_clock(src_rq);
				p = lb_pick_waiting(src_rq, this_cpu);
				if (p)
					lb_move(p, src_rq, this_rq);
			}
			double_unlock_balance(this_rq, src_rq);

			if (p) {
				atomic_long_inc(&lb_stat[LB_NEWIDLE]);
				return true;
			}

			/* Another CPU can have added a task meanwhile */
			if (this_rq->nr_running)
				return false;
		}
	}

	return false;
}

static int lb_enable_show(struct seq_file *m, void *v)
{
	seq_printf(m, "lb_enable: %u\n", READ_ONCE(lb_enable));
	return 0;
}

static int lb_enable_open(struct inode *inode, struct file *file)
{
	return single_open(file, lb_enable_show, NULL);
}

static ssize_t lb_enable_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	unsigned int val;
	int ret;

	ret = kstrtouint_from_user(buf, count, 0, &val);
	if (ret)
		return ret;

	WRITE_ONCE(lb_enable, !!val);
	return count;
}

static const struct file_operations lb_enable_fops = {
	.open		= lb_enable_open,
	.read		= seq_read,
	.write		= lb_enable_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static int lb_stat_show(struct seq_file *m, void *v)
{
	int i;

	for (i = 0; i < LB_NR_EVENTS; i++)
		seq_printf(m, "%s: %ld\n", lb_event_names[i],
			   atomic_long_read(&lb_stat[i]));

	return 0;
}

void oplus_lb_proc_init(struct proc_dir_entry *dir)
{
	if (!proc_create("lb_enable", 0666, dir, &lb_enable_fops) ||
	    !proc_create_single("lb_stat", 0444, dir, lb_stat_show))
		ux_err("failed to create the load balance proc nodes\n");
}
