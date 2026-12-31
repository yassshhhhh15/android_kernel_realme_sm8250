/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OPLUS_SCHED_ASSIST_H
#define _LINUX_OPLUS_SCHED_ASSIST_H

#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/types.h>

struct task_struct;

#define SA_TYPE_LIGHT			BIT(0)
#define SA_TYPE_HEAVY			BIT(1)
#define SA_TYPE_ANIMATOR		BIT(2)
#define SA_TYPE_LISTPICK		BIT(3)
#define SA_TYPE_SWIFT			BIT(4)
#define SA_TYPE_LIGHT_APP		(SA_TYPE_LIGHT << 10)
#define SA_TYPE_HEAVY_APP		(SA_TYPE_HEAVY << 10)
#define SA_TYPE_ANIMATOR_APP		(SA_TYPE_ANIMATOR << 10)
#define SA_TYPE_LISTPICK_APP		(SA_TYPE_LISTPICK << 10)
#define SA_TYPE_INHERIT			BIT(16)

#define SCHED_ASSIST_UX_MASK \
	(SA_TYPE_LIGHT | SA_TYPE_HEAVY | SA_TYPE_ANIMATOR | SA_TYPE_LISTPICK | \
	 SA_TYPE_SWIFT | SA_TYPE_LIGHT_APP | SA_TYPE_HEAVY_APP | \
	 SA_TYPE_ANIMATOR_APP | SA_TYPE_LISTPICK_APP)

/* Matches ColorOS IDs 1..19 stored in drivers/misc/oplus_sched_assist/sa_im.h. */
enum oplus_im_flag_type {
	IM_FLAG_NONE = 0,
	IM_FLAG_SURFACEFLINGER = 1,
	IM_FLAG_RENDERENGINE = 3,
	IM_FLAG_CAMERA_HAL = 5,
	IM_FLAG_AUDIO = 6,
	IM_FLAG_HWBINDER = 7,
	IM_FLAG_LAUNCHER = 8,
	IM_FLAG_SYSTEMSERVER_PID = 12,
};

#define OPLUS_TASK_CS_FLAG_SHIFT		8
#define OPLUS_TASK_CS_FLAG_MASK			(0xFFFFFFU << OPLUS_TASK_CS_FLAG_SHIFT)
#define OPLUS_TASK_CS_FLAG_MMAP_LOCKED		BIT(OPLUS_TASK_CS_FLAG_SHIFT)
#define OPLUS_TASK_CS_FLAG_DIRECT_RECLAIM	BIT(OPLUS_TASK_CS_FLAG_SHIFT + 1)
#define OPLUS_TASK_CS_FLAG_WAKE_BOOST		BIT(OPLUS_TASK_CS_FLAG_SHIFT + 2)

#ifdef CONFIG_OPLUS_SCHED_ASSIST
extern int global_sched_assist_enabled;
int oplus_sa_get_ux_state(struct task_struct *task);
unsigned long oplus_sa_get_im_flag(struct task_struct *task);
void hmbird_update_ux_state_cb_init(
	int (*func)(struct task_struct *p, int ux_state));

static inline int oplus_get_ux_state(struct task_struct *task)
{
	return oplus_sa_get_ux_state(task);
}

static inline bool test_task_ux(struct task_struct *task)
{
	if (unlikely(!READ_ONCE(global_sched_assist_enabled)))
		return false;
	return !!(oplus_sa_get_ux_state(task) & SCHED_ASSIST_UX_MASK);
}

static inline unsigned long oplus_get_im_flag(struct task_struct *task)
{
	return oplus_sa_get_im_flag(task);
}
#else
static inline int oplus_sa_get_ux_state(struct task_struct *task)
{
	return 0;
}

static inline unsigned long oplus_sa_get_im_flag(struct task_struct *task)
{
	return 0;
}

static inline void hmbird_update_ux_state_cb_init(
	int (*func)(struct task_struct *p, int ux_state))
{
}

static inline int oplus_get_ux_state(struct task_struct *task)
{
	return 0;
}

static inline bool test_task_ux(struct task_struct *task)
{
	return false;
}

static inline unsigned long oplus_get_im_flag(struct task_struct *task)
{
	return 0;
}
#endif

#ifdef CONFIG_HMBIRD_SCHED_BPF
bool oplus_hmbird_scx_enabled(void);
bool oplus_hmbird_is_key_task(struct task_struct *task);
bool oplus_hmbird_task_cs_flag_test(struct task_struct *task, u32 flag);
void oplus_hmbird_set_reclaim_boost(struct task_struct *task, bool enable);
#else
static inline bool oplus_hmbird_scx_enabled(void)
{
	return false;
}

static inline bool oplus_hmbird_is_key_task(struct task_struct *task)
{
	return false;
}

static inline bool oplus_hmbird_task_cs_flag_test(struct task_struct *task,
						  u32 flag)
{
	return false;
}

static inline void oplus_hmbird_set_reclaim_boost(struct task_struct *task,
						  bool enable)
{
}
#endif

#endif /* _LINUX_OPLUS_SCHED_ASSIST_H */
