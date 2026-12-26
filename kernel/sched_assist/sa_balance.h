/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2023-2024 Oplus. All rights reserved.
 */

#ifndef _OPLUS_SA_BALANCE_H_
#define _OPLUS_SA_BALANCE_H_

struct proc_dir_entry;
struct rq;
struct task_struct;

#ifdef CONFIG_OPLUS_FEATURE_LOADBALANCE
int oplus_lb_up_migration_cpu(struct rq *rq, struct task_struct *curr);
void oplus_lb_tick(struct rq *rq);
bool oplus_lb_newidle(struct rq *this_rq);
void oplus_lb_proc_init(struct proc_dir_entry *dir);
#else
static inline int oplus_lb_up_migration_cpu(struct rq *rq,
					    struct task_struct *curr)
{
	return -1;
}
static inline void oplus_lb_tick(struct rq *rq) {}
static inline bool oplus_lb_newidle(struct rq *this_rq)
{
	return false;
}
static inline void oplus_lb_proc_init(struct proc_dir_entry *dir) {}
#endif

#endif /* _OPLUS_SA_BALANCE_H_ */
