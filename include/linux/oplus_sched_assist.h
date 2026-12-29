/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OPLUS_SCHED_ASSIST_H
#define _LINUX_OPLUS_SCHED_ASSIST_H

#include <linux/types.h>

struct task_struct;

#ifdef CONFIG_OPLUS_SCHED_ASSIST
extern int global_sched_assist_enabled;
int oplus_sa_get_ux_state(struct task_struct *task);
void hmbird_update_ux_state_cb_init(
	int (*func)(struct task_struct *p, int ux_state));
#else
static inline int oplus_sa_get_ux_state(struct task_struct *task)
{
	return 0;
}

static inline void hmbird_update_ux_state_cb_init(
	int (*func)(struct task_struct *p, int ux_state))
{
}
#endif

#endif /* _LINUX_OPLUS_SCHED_ASSIST_H */
