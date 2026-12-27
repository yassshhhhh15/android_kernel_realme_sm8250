/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_SA_TASK_H
#define _OPLUS_SA_TASK_H

#include <linux/types.h>

struct proc_dir_entry;
struct task_struct;

bool sa_system_caller(void);
bool sa_app_caller(void);
int sa_impt_proc_init(struct proc_dir_entry *parent);
int sa_im_proc_init(struct proc_dir_entry *parent);
int sa_task_im(struct task_struct *task, bool app, bool write, u32 flag, u64 *result);
long sa_task_ux(struct task_struct *task, bool app, bool write, u32 value);
int sa_ux_proc_init(struct proc_dir_entry *parent);

#endif /* _OPLUS_SA_TASK_H */
