/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OPLUS_SA_EAS_H
#define _LINUX_OPLUS_SA_EAS_H

#include <linux/types.h>

struct task_struct;

u32 oplus_sa_system_ux(struct task_struct *p);
u32 oplus_sa_scene(void);

/* The caller has already excluded prev_cpu and checked CPU eligibility. */
static inline bool oplus_sa_eas_tie(int fits, int best_fits, long spare, long best_spare)
{
	return fits > 0 && fits == best_fits && spare == best_spare;
}

struct oplus_sa_eas {
	int alternate;
	unsigned int domains;
};

/* Only a winning non-prev domain can supply a usable alternate. */
static inline int oplus_sa_eas_alternate(const struct oplus_sa_eas *obs,
					 int target, int prev_cpu)
{
	return target == prev_cpu ? -1 : obs->alternate;
}

enum oplus_sa_eas_result {
	SA_EAS_NO_PD,
	SA_EAS_SYNC,
	SA_EAS_NO_SD,
	SA_EAS_NO_LOAD,
	SA_EAS_UNSTABLE,
	SA_EAS_COMPLETE,
	SA_EAS_NR,
};

#ifdef CONFIG_OPLUS_SCHED_ASSIST_EAS
#include <linux/jump_label.h>

DECLARE_STATIC_KEY_FALSE(oplus_sa_eas_key);

static inline bool oplus_sa_eas_enabled(void)
{
	return static_branch_unlikely(&oplus_sa_eas_key);
}

bool oplus_sa_eas_begin(struct task_struct *p, bool sensitive);
void oplus_sa_eas_end(struct task_struct *p, const struct oplus_sa_eas *obs,
		      enum oplus_sa_eas_result result, int target);
#else
static inline bool oplus_sa_eas_enabled(void)
{
	return false;
}

static inline bool oplus_sa_eas_begin(struct task_struct *p, bool sensitive)
{
	return false;
}

static inline void oplus_sa_eas_end(struct task_struct *p, const struct oplus_sa_eas *obs,
				    enum oplus_sa_eas_result result, int target)
{
}
#endif
#endif
