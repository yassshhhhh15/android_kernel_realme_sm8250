// SPDX-License-Identifier: GPL-2.0-only
/*
 * Futex UX/RT waiter priority insertion.
 *
 * Omitted sub-features on SM8250 Linux 6.18:
 *   - android_vh_do_futex userspace futex_uinfo copy_from_user/copy_to_user:
 *     DECLARE_HOOK dispatches in non-sleepable tracepoint context.
 *   - FUTEX_WAIT_NOTIFY_WAITER and holder UX inheritance (INHERIT_UX_FUTEX):
 *     oplus_sched_assist does not export generic lock UX-inheritance APIs.
 *   - sleep_start/rq_clock starvation guard: kernel/sched/sched.h and
 *     kernel/futex/futex.h are private internal headers and rq_clock() is
 *     not exported.
 *
 * Copyright (C) 2022-2026 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_locking_strategy: " fmt

#include <linux/atomic.h>
#include <linux/futex.h>
#include <linux/module.h>
#include <linux/oplus_sched_assist.h>
#include <linux/plist.h>
#include <linux/sched/rt.h>
#include <trace/hooks/futex.h>

#include "../locking_main.h"

static atomic64_t futex_ux_boost_cnt = ATOMIC64_INIT(0);

static void android_vh_alter_futex_plist_add_handler(void *unused,
						     struct plist_node *node,
						     struct plist_head *head,
						     bool *already_on_hb)
{
	int prio;

	if (!static_branch_unlikely(&lk_futex_key))
		return;

	if (!node || !head || *already_on_hb)
		return;

	if (!test_task_ux(current) && !rt_prio(current->prio))
		return;

	/*
	 * Place UX waiters ahead of normal waiters (MAX_RT_PRIO) while
	 * preserving strict RT ordering for real-time tasks.
	 */
	prio = min(current->normal_prio, MAX_RT_PRIO - 1);
	plist_node_init(node, prio);
	atomic64_inc(&futex_ux_boost_cnt);
}

int register_futex_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_alter_futex_plist_add(
		android_vh_alter_futex_plist_add_handler, NULL);
	if (ret)
		pr_err("register alter_futex_plist_add failed: %d\n", ret);

	return ret;
}

void unregister_futex_vendor_hooks(void)
{
	unregister_trace_android_vh_alter_futex_plist_add(
		android_vh_alter_futex_plist_add_handler, NULL);
}
