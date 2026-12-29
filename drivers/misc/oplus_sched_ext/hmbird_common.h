/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2025 Oplus. All rights reserved.
 */
#ifndef _HMBIRD_COMMON_H_
#define _HMBIRD_COMMON_H_

#include "hmbird_sa_compat.h"

enum hb_scx_helper_type {
	HB_SCX_HELPER_NONE = -1,
	HB_SCX_HELPER_SCHED_EXT = 0,
	HB_SCX_HELPER_ENABLE,
	HB_SCX_HELPER_MAX,
};

extern struct task_struct *hb_scx_helper_tasks[HB_SCX_HELPER_MAX];

bool hb_is_scx_helper_task(struct task_struct *p);
int hb_scx_helper_slot_update(struct task_struct *p, u32 type);
void hb_scx_helper_slot_clear(u32 type);

#if IS_ENABLED(CONFIG_HMBIRD_SCHED_BPF)
static inline struct scx_entity *get_oplus_ext_entity(struct task_struct *p)
{
	struct oplus_task_struct *ots = get_oplus_task_struct(p);
	if (!ots) {
		WARN_ONCE(1, "scx_sched_ext:get_oplus_ext_entity NULL!");
		return NULL;
	}
	return &ots->scx;
}
#else
static inline struct scx_entity *get_oplus_ext_entity(struct task_struct *p)
{
	return NULL;
}
#endif /* CONFIG_HMBIRD_SCHED_BPF */

#endif /* _HMBIRD_COMMON_H_ */
