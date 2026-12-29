/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _HMBIRD_SA_COMPAT_H_
#define _HMBIRD_SA_COMPAT_H_

#include <linux/build_bug.h>
#include <linux/cpumask.h>
#include <linux/oplus_sched_assist.h>
#include <linux/sched.h>
#include <linux/sched/rt.h>
#include <linux/types.h>

#define SA_TYPE_LIGHT			(1U << 0)
#define SA_TYPE_HEAVY			(1U << 1)
#define SA_TYPE_ANIMATOR		(1U << 2)
#define SA_TYPE_LISTPICK		(1U << 3)
#define SA_TYPE_SWIFT			(1U << 4)
#define SA_TYPE_LIGHT_APP		(SA_TYPE_LIGHT << 10)
#define SA_TYPE_HEAVY_APP		(SA_TYPE_HEAVY << 10)
#define SA_TYPE_ANIMATOR_APP		(SA_TYPE_ANIMATOR << 10)
#define SA_TYPE_LISTPICK_APP		(SA_TYPE_LISTPICK << 10)

#define SCHED_ASSIST_UX_MASK \
	(SA_TYPE_LIGHT | SA_TYPE_HEAVY | SA_TYPE_ANIMATOR | SA_TYPE_LISTPICK | \
	 SA_TYPE_SWIFT | SA_TYPE_LIGHT_APP | SA_TYPE_HEAVY_APP | \
	 SA_TYPE_ANIMATOR_APP | SA_TYPE_LISTPICK_APP)

#define OPLUS_TASK_CS_FLAG_SHIFT	(8)
#define OPLUS_TASK_CS_FLAG_MASK		(0xFFFFFFU << OPLUS_TASK_CS_FLAG_SHIFT)
#define OPLUS_TASK_CS_FLAG_MMAP_LOCKED	(1U << OPLUS_TASK_CS_FLAG_SHIFT)
#define OPLUS_TASK_CS_FLAG_DIRECT_RECLAIM (1U << (OPLUS_TASK_CS_FLAG_SHIFT + 1))
#define OPLUS_TASK_CS_FLAG_WAKE_BOOST	(1U << (OPLUS_TASK_CS_FLAG_SHIFT + 2))

struct scx_entity {
	unsigned long sched_prop;
	unsigned long scx_hmbird_user_affinity;
	unsigned long scx_mask_flag;
	cpumask_t cpus_mask_back;
};

struct oplus_task_struct {
	struct scx_entity scx;
	u32 cs_state_val;
	u32 reserved;
	unsigned long locking_start_time;
};

static_assert(sizeof(struct oplus_task_struct) <=
	      sizeof(((struct task_struct *)0)->android_vendor_data1));

static inline struct oplus_task_struct *get_oplus_task_struct(struct task_struct *t)
{
	if (unlikely(!t))
		return NULL;
	return (struct oplus_task_struct *)t->android_vendor_data1;
}

static inline bool test_task_is_fair(struct task_struct *task)
{
	if (unlikely(!task))
		return false;
	return task->prio >= MAX_RT_PRIO && task->prio <= MAX_PRIO - 1;
}

static inline int oplus_get_ux_state(struct task_struct *t)
{
	return oplus_sa_get_ux_state(t);
}

static inline bool test_task_ux(struct task_struct *task)
{
	if (unlikely(!global_sched_assist_enabled))
		return false;
	return !!(oplus_get_ux_state(task) & SCHED_ASSIST_UX_MASK);
}

static inline void oplus_task_cs_flag_update(struct task_struct *t, u32 flag, bool set)
{
	struct oplus_task_struct *ots = get_oplus_task_struct(t);
	u32 old_state, new_state;

	if (unlikely(!ots))
		return;

	do {
		old_state = READ_ONCE(ots->cs_state_val);
		if (set)
			new_state = old_state | (flag & OPLUS_TASK_CS_FLAG_MASK);
		else
			new_state = old_state & ~(flag & OPLUS_TASK_CS_FLAG_MASK);
	} while (cmpxchg(&ots->cs_state_val, old_state, new_state) != old_state);
}

static inline bool oplus_task_cs_flag_test(struct task_struct *t, u32 flag)
{
	struct oplus_task_struct *ots = get_oplus_task_struct(t);

	if (unlikely(!ots))
		return false;

	return !!(READ_ONCE(ots->cs_state_val) & (flag & OPLUS_TASK_CS_FLAG_MASK));
}

static inline int set_ttwu_callback(void (*entry_func)(struct task_struct *task))
{
	return 0;
}

static inline void ux_state_systrace_c(unsigned int cpu, struct task_struct *p)
{
}

static inline void locking_state_systrace_c(unsigned int cpu, struct task_struct *p)
{
}

#endif /* _HMBIRD_SA_COMPAT_H_ */
