/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2020 Oplus. All rights reserved.
 */


#ifndef _OPLUS_SCHED_FORK_H_
#define _OPLUS_SCHED_FORK_H_

#include <linux/string.h>
#include <linux/sched_assist/sched_assist_common.h>

static inline void init_task_ux_info(struct task_struct *p)
{
	p->ux_state = 0;
	p->static_ux = 0;
	atomic64_set(&(p->inherit_ux), 0);
	INIT_LIST_HEAD(&p->ux_entry);
#if IS_ENABLED(CONFIG_OPLUS_FEATURE_SCHED_UX_PRIORITY)
	p->sum_exec_baseline = 0;
	p->total_exec = 0;
#endif
#ifdef CONFIG_LOCKING_PROTECT
	INIT_LIST_HEAD(&p->locking_entry);
	p->locking_time_start = 0;
	p->locking_depth = 0;
#endif
	p->ux_depth = 0;
	p->enqueue_time = 0;
	p->inherit_ux_start = 0;
	p->binder_async_ux_enable = 0;
#ifdef CONFIG_OPLUS_FEATURE_SCHED_DDL
	p->ddl = -1;
	p->ddl_rthres = 0;
	p->ddl_wait_start = 0;
	p->ddl_queued = false;
	p->ddl_active = false;
#endif
#ifdef CONFIG_OPLUS_UX_IM_FLAG
	/* a thread forked from RenderThread inherits IM_FLAG_RENDER_THREAD */
	p->ux_im_flag = (current->ux_im_flag == IM_FLAG_RENDER_THREAD &&
			!strcmp(current->comm, "RenderThread")) ? IM_FLAG_RENDER_THREAD : 0;
#endif
#ifdef CONFIG_MMAP_LOCK_OPT
	p->ux_once = 0;
	p->get_mmlock = 0;
	p->get_mmlock_ts = 0;
#endif
#ifdef CONFIG_OPLUS_FEATURE_SCHED_SPREAD
	p->lb_state = 0;
	p->ld_flag = 0;
#endif
#ifdef CONFIG_OPLUS_FEATURE_QOS_SCHED
	/* the child is not QoS-set; the copied parent mutex must be re-initialised */
	p->qos_level = -1;
	p->qos_recover_prio = -2;
	mutex_init(&p->qs_mutex);
#endif
#ifdef CONFIG_OPLUS_FEATURE_AUDIO_OPT
	memset(&p->oplus_task_info, 0, sizeof(struct task_info));
#endif
}
#endif /* _OPLUS_SCHED_FORK_H_ */
