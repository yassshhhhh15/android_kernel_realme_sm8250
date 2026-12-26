/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2025 Oplus. All rights reserved.
 */

#ifndef _OPLUS_SA_DDL_H_
#define _OPLUS_SA_DDL_H_

#include <linux/types.h>

struct cftype;
struct cgroup_subsys_state;
struct proc_dir_entry;
struct rq;
struct sched_entity;
struct task_struct;

#ifdef CONFIG_OPLUS_FEATURE_SCHED_DDL
void oplus_ddl_enqueue(struct rq *rq, struct task_struct *p);
void oplus_ddl_dequeue(struct rq *rq, struct task_struct *p);
void oplus_ddl_set_next(struct rq *rq, struct task_struct *p);
void oplus_ddl_put_prev(struct rq *rq, struct task_struct *p);
void oplus_ddl_leave_fair(struct task_struct *p);
void oplus_ddl_tick(struct rq *rq, struct task_struct *curr);
bool oplus_ddl_protects(struct task_struct *curr);
bool oplus_ddl_pick(struct rq *rq, struct task_struct **p,
		    struct sched_entity **se, bool simple);

void oplus_ddl_move_group(struct task_struct *p);
void oplus_ddl_init_group(struct cgroup_subsys_state *css);
u64 oplus_ddl_read_u64(struct cgroup_subsys_state *css, struct cftype *cft);
int oplus_ddl_write_u64(struct cgroup_subsys_state *css, struct cftype *cft,
			u64 val);
u64 oplus_ddl_rthres_read_u64(struct cgroup_subsys_state *css,
			      struct cftype *cft);
int oplus_ddl_rthres_write_u64(struct cgroup_subsys_state *css,
			       struct cftype *cft, u64 val);

void oplus_ddl_proc_init(struct proc_dir_entry *dir);
#else
static inline void oplus_ddl_enqueue(struct rq *rq, struct task_struct *p) {}
static inline void oplus_ddl_dequeue(struct rq *rq, struct task_struct *p) {}
static inline void oplus_ddl_set_next(struct rq *rq, struct task_struct *p) {}
static inline void oplus_ddl_put_prev(struct rq *rq, struct task_struct *p) {}
static inline void oplus_ddl_leave_fair(struct task_struct *p) {}
static inline void oplus_ddl_tick(struct rq *rq, struct task_struct *curr) {}
static inline bool oplus_ddl_protects(struct task_struct *curr)
{
	return false;
}
static inline bool oplus_ddl_pick(struct rq *rq, struct task_struct **p,
				  struct sched_entity **se, bool simple)
{
	return false;
}
static inline void oplus_ddl_move_group(struct task_struct *p) {}
static inline void oplus_ddl_init_group(struct cgroup_subsys_state *css) {}
static inline void oplus_ddl_proc_init(struct proc_dir_entry *dir) {}
#endif

#endif /* _OPLUS_SA_DDL_H_ */
