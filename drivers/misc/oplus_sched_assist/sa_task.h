/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_SA_TASK_H
#define _OPLUS_SA_TASK_H

#include <linux/types.h>

struct proc_dir_entry;
struct task_struct;

/* dup_task_struct() clears the OEM words. Static masks share one exec ID. */
enum {
	SA_INHERIT_STATE = 2,
	SA_IM_STATE = 3,
	SA_UX_STATE = 4,
	SA_EXEC_ID = 5,
};

bool sa_system_caller(void);
bool sa_app_caller(void);
int sa_impt_proc_init(struct proc_dir_entry *parent);
int sa_im_proc_init(struct proc_dir_entry *parent);
int sa_task_im(struct task_struct *task, bool app, bool write, u32 flag, u64 *result);
long sa_task_ux(struct task_struct *task, bool app, bool write, u32 value);
int sa_ux_proc_init(struct proc_dir_entry *parent);
u32 sa_task_static_system_ux(struct task_struct *task);
bool sa_task_has_static_ux(struct task_struct *task);
bool sa_notify_hmbird_ux(struct task_struct *task, int ux_state);

#ifdef CONFIG_OPLUS_SCHED_ASSIST_BINDER
u32 sa_binder_task_ux(struct task_struct *task);
#else
static inline u32 sa_binder_task_ux(struct task_struct *task)
{
	return 0;
}
#endif

#endif /* _OPLUS_SA_TASK_H */
