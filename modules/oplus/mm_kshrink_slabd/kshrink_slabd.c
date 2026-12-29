// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS asynchronous slab shrinker offload module for SM8250 Linux 6.18.
 *
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "shrink_async: " fmt

#include <linux/freezer.h>
#include <linux/gfp.h>
#include <linux/kthread.h>
#include <linux/memcontrol.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/swap.h>
#include <linux/tracepoint.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <trace/hooks/vmscan.h>

#include "kshrink_slabd.h"

#define SHRINK_SLABD_NAME "kshrink_slabd"
#define FILE_CACHE_LOW_LIMIT ((SZ_256M) / PAGE_SIZE)

static int kshrink_slabd_pid;
static struct task_struct *shrink_slabd_tsk;
static bool async_shrink_slabd_setup;

static DECLARE_WAIT_QUEUE_HEAD(shrink_slabd_wait);
static DEFINE_MUTEX(async_shrink_slab_mutex);

struct async_slabd_parameter {
	struct mem_cgroup *shrink_slabd_memcg;
	gfp_t shrink_slabd_gfp_mask;
	int shrink_slabd_runnable;
	int shrink_slabd_nid;
	int priority;
	struct reclaim_state *reclaim_state;
};

static struct async_slabd_parameter asp;
static struct reclaim_state async_reclaim_state;

static void set_task_reclaim_state(struct task_struct *task,
				   struct reclaim_state *rs)
{
	WARN_ON_ONCE(rs && task->reclaim_state);
	WARN_ON_ONCE(!rs && !task->reclaim_state);
	task->reclaim_state = rs;
}

static bool is_shrink_slabd_task(struct task_struct *tsk)
{
	return tsk->pid == READ_ONCE(kshrink_slabd_pid);
}

static bool file_and_cache_is_low(void)
{
	long nr_file = global_node_page_state(NR_ACTIVE_FILE) +
		       global_node_page_state(NR_INACTIVE_FILE);

	return nr_file < FILE_CACHE_LOW_LIMIT;
}

static bool wakeup_shrink_slabd(gfp_t gfp_mask, int nid,
				struct mem_cgroup *memcg,
				int priority)
{
	if (unlikely(!READ_ONCE(async_shrink_slabd_setup)))
		return false;

	if (!mutex_trylock(&async_shrink_slab_mutex))
		return true;

	if (asp.shrink_slabd_runnable == 1) {
		mutex_unlock(&async_shrink_slab_mutex);
		return true;
	}

	if (memcg && !css_tryget(&memcg->css)) {
		mutex_unlock(&async_shrink_slab_mutex);
		return false;
	}

	async_reclaim_state.reclaimed = 0;
	asp.reclaim_state = &async_reclaim_state;
	asp.shrink_slabd_gfp_mask = gfp_mask;
	asp.shrink_slabd_nid = nid;
	asp.shrink_slabd_memcg = memcg;
	asp.priority = priority;
	WRITE_ONCE(asp.shrink_slabd_runnable, 1);
	mutex_unlock(&async_shrink_slab_mutex);

	wake_up_interruptible(&shrink_slabd_wait);
	return true;
}

static int kshrink_slabd_func(void *p)
{
	struct mem_cgroup *memcg;
	gfp_t gfp_mask;
	int nid, priority;

	current->flags |= PF_MEMALLOC | PF_KSWAPD;
	set_freezable();

	while (!kthread_should_stop()) {
		wait_event_freezable(shrink_slabd_wait,
				     READ_ONCE(asp.shrink_slabd_runnable) == 1 ||
				     kthread_should_stop());

		mutex_lock(&async_shrink_slab_mutex);
		if (!asp.shrink_slabd_runnable) {
			mutex_unlock(&async_shrink_slab_mutex);
			continue;
		}
		set_task_reclaim_state(current, asp.reclaim_state);
		nid = asp.shrink_slabd_nid;
		gfp_mask = asp.shrink_slabd_gfp_mask;
		priority = asp.priority;
		memcg = asp.shrink_slabd_memcg;
		asp.shrink_slabd_memcg = NULL;
		WRITE_ONCE(asp.shrink_slabd_runnable, 0);
		mutex_unlock(&async_shrink_slab_mutex);

		shrink_slab(gfp_mask, nid, memcg, priority);
		if (memcg)
			css_put(&memcg->css);
		set_task_reclaim_state(current, NULL);
	}

	/* Drop any queued memcg reference if stopped before servicing it. */
	mutex_lock(&async_shrink_slab_mutex);
	memcg = asp.shrink_slabd_memcg;
	asp.shrink_slabd_memcg = NULL;
	WRITE_ONCE(asp.shrink_slabd_runnable, 0);
	mutex_unlock(&async_shrink_slab_mutex);
	if (memcg)
		css_put(&memcg->css);

	current->flags &= ~(PF_MEMALLOC | PF_KSWAPD);
	current->reclaim_state = NULL;
	return 0;
}

static void should_shrink_async(void *data, gfp_t gfp_mask, int nid,
				struct mem_cgroup *memcg, int priority,
				bool *bypass)
{
	if (unlikely(!READ_ONCE(async_shrink_slabd_setup))) {
		*bypass = false;
		return;
	}

	/* Non-root memcg-aware shrinkers remain synchronous. */
	if (memcg && !mem_cgroup_disabled() && !mem_cgroup_is_root(memcg)) {
		*bypass = false;
		return;
	}

	if (is_shrink_slabd_task(current) || file_and_cache_is_low()) {
		*bypass = false;
		return;
	}

	*bypass = wakeup_shrink_slabd(gfp_mask, nid, memcg, priority);
}

static int __init shrink_async_init(void)
{
	int ret;

	memset(&asp, 0, sizeof(asp));
	shrink_slabd_tsk = kthread_run(kshrink_slabd_func, NULL,
				       SHRINK_SLABD_NAME);
	if (IS_ERR(shrink_slabd_tsk)) {
		ret = PTR_ERR(shrink_slabd_tsk);
		shrink_slabd_tsk = NULL;
		pr_err("failed to start %s: %d\n", SHRINK_SLABD_NAME, ret);
		return ret;
	}

	WRITE_ONCE(kshrink_slabd_pid, shrink_slabd_tsk->pid);
	WRITE_ONCE(async_shrink_slabd_setup, true);

	ret = register_trace_android_vh_shrink_slab_bypass(should_shrink_async,
							   NULL);
	if (ret) {
		pr_err("register_trace_android_vh_shrink_slab_bypass failed: %d\n",
		       ret);
		WRITE_ONCE(async_shrink_slabd_setup, false);
		kthread_stop(shrink_slabd_tsk);
		shrink_slabd_tsk = NULL;
		return ret;
	}

	pr_info("init succeed\n");
	return 0;
}

static void __exit shrink_async_exit(void)
{
	WRITE_ONCE(async_shrink_slabd_setup, false);
	unregister_trace_android_vh_shrink_slab_bypass(should_shrink_async,
						       NULL);
	tracepoint_synchronize_unregister();
	if (shrink_slabd_tsk) {
		kthread_stop(shrink_slabd_tsk);
		shrink_slabd_tsk = NULL;
	}
	pr_info("exit succeed\n");
}

module_init(shrink_async_init);
module_exit(shrink_async_exit);

MODULE_DESCRIPTION("OPLUS asynchronous slab shrinker offload");
MODULE_LICENSE("GPL");
