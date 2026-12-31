/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_SA_BINDER_H
#define _OPLUS_SA_BINDER_H

#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/errno.h>
#include <linux/oplus_sched_assist.h>
#include <linux/types.h>

#include "sa_ux.h"

#define SA_BINDER_MAX_DEPTH		4U
#define SA_BINDER_MAX_REFS		255U
#define SA_BINDER_TICK_SHIFT		20U
#define SA_BINDER_DEFAULT_BUDGET_TICKS	200U
#define SA_BINDER_MIN_BUDGET_TICKS	10U
#define SA_BINDER_MAX_BUDGET_TICKS	2000U

enum sa_btxn_state {
	SA_BTXN_NONE = 0,
	SA_BTXN_TAGGED = 1,
	SA_BTXN_ACQUIRED = 2,
	SA_BTXN_RELEASED = 3,
};

enum sa_btxn_source {
	SA_BSRC_NONE = 0,
	SA_BSRC_SYSTEM_STATIC = 1,
	SA_BSRC_INHERITED = 2,
};

/*
 * Transaction OEM slot (binder_transaction->android_oem_data1):
 *   [1:0]   state    (sa_btxn_state)
 *   [5:2]   ux_type  (SA_UX_TYPE_MASK)
 *   [7:6]   source   (sa_btxn_source)
 *   [10:8]  depth    (1..SA_BINDER_MAX_DEPTH)
 *   [63:32] deadline (monotonic ns >> 20, ~1.048 ms ticks)
 */
#define SA_BTXN_STATE_SHIFT		0U
#define SA_BTXN_STATE_MASK		0x3ULL
#define SA_BTXN_UX_SHIFT		2U
#define SA_BTXN_UX_MASK			0xFULL
#define SA_BTXN_SRC_SHIFT		6U
#define SA_BTXN_SRC_MASK		0x3ULL
#define SA_BTXN_DEPTH_SHIFT		8U
#define SA_BTXN_DEPTH_MASK		0x7ULL
#define SA_BTXN_DEADLINE_SHIFT		32U
#define SA_BTXN_DEADLINE_MASK		0xFFFFFFFFULL

/*
 * Task inherit OEM slot (task_struct->android_oem_data1[SA_INHERIT_STATE]):
 *   [7:0]   refs     (0..255 active inherited sync transactions)
 *   [11:8]  ux_type  (SA_UX_TYPE_MASK)
 *   [14:12] depth    (1..SA_BINDER_MAX_DEPTH)
 *   [31:16] exec_gen (low 16 bits of task->self_exec_id)
 *   [63:32] deadline (monotonic ns >> 20)
 */
#define SA_BINH_REF_SHIFT		0U
#define SA_BINH_REF_MASK		0xFFULL
#define SA_BINH_UX_SHIFT		8U
#define SA_BINH_UX_MASK			0xFULL
#define SA_BINH_DEPTH_SHIFT		12U
#define SA_BINH_DEPTH_MASK		0x7ULL
#define SA_BINH_EXEC_SHIFT		16U
#define SA_BINH_EXEC_MASK		0xFFFFULL
#define SA_BINH_DEADLINE_SHIFT		32U
#define SA_BINH_DEADLINE_MASK		0xFFFFFFFFULL

static_assert(SA_UX_TYPE_MASK == 0xFU);
static_assert(SA_BINDER_MAX_DEPTH <= SA_BTXN_DEPTH_MASK);
static_assert(SA_BINDER_MAX_DEPTH <= SA_BINH_DEPTH_MASK);
static_assert(SA_BINDER_MAX_REFS <= SA_BINH_REF_MASK);

static inline bool sa_binder_time_before(u32 now, u32 deadline)
{
	return (s32)(now - deadline) < 0;
}

static inline u32 sa_binder_deadline_max(u32 a, u32 b)
{
	return sa_binder_time_before(a, b) ? b : a;
}

static inline u64 sa_btxn_pack(enum sa_btxn_state state,
			       enum sa_btxn_source src,
			       u32 ux_type, u32 depth, u32 deadline)
{
	return (((u64)state & SA_BTXN_STATE_MASK) << SA_BTXN_STATE_SHIFT) |
	       (((u64)ux_type & SA_BTXN_UX_MASK) << SA_BTXN_UX_SHIFT) |
	       (((u64)src & SA_BTXN_SRC_MASK) << SA_BTXN_SRC_SHIFT) |
	       (((u64)depth & SA_BTXN_DEPTH_MASK) << SA_BTXN_DEPTH_SHIFT) |
	       (((u64)deadline & SA_BTXN_DEADLINE_MASK) << SA_BTXN_DEADLINE_SHIFT);
}

static inline u64 sa_btxn_with_state(u64 word, enum sa_btxn_state state)
{
	return (word & ~(SA_BTXN_STATE_MASK << SA_BTXN_STATE_SHIFT)) |
	       (((u64)state & SA_BTXN_STATE_MASK) << SA_BTXN_STATE_SHIFT);
}

static inline enum sa_btxn_state sa_btxn_state(u64 word)
{
	return (enum sa_btxn_state)((word >> SA_BTXN_STATE_SHIFT) & SA_BTXN_STATE_MASK);
}

static inline u32 sa_btxn_ux(u64 word)
{
	return (u32)((word >> SA_BTXN_UX_SHIFT) & SA_BTXN_UX_MASK);
}

static inline enum sa_btxn_source sa_btxn_src(u64 word)
{
	return (enum sa_btxn_source)((word >> SA_BTXN_SRC_SHIFT) & SA_BTXN_SRC_MASK);
}

static inline u32 sa_btxn_depth(u64 word)
{
	return (u32)((word >> SA_BTXN_DEPTH_SHIFT) & SA_BTXN_DEPTH_MASK);
}

static inline u32 sa_btxn_deadline(u64 word)
{
	return (u32)((word >> SA_BTXN_DEADLINE_SHIFT) & SA_BTXN_DEADLINE_MASK);
}

static inline u64 sa_binh_pack(u32 refs, u32 ux_type, u32 depth,
			       u16 exec_gen, u32 deadline)
{
	return (((u64)refs & SA_BINH_REF_MASK) << SA_BINH_REF_SHIFT) |
	       (((u64)ux_type & SA_BINH_UX_MASK) << SA_BINH_UX_SHIFT) |
	       (((u64)depth & SA_BINH_DEPTH_MASK) << SA_BINH_DEPTH_SHIFT) |
	       (((u64)exec_gen & SA_BINH_EXEC_MASK) << SA_BINH_EXEC_SHIFT) |
	       (((u64)deadline & SA_BINH_DEADLINE_MASK) << SA_BINH_DEADLINE_SHIFT);
}

static inline u32 sa_binh_refs(u64 word)
{
	return (u32)((word >> SA_BINH_REF_SHIFT) & SA_BINH_REF_MASK);
}

static inline u32 sa_binh_ux(u64 word)
{
	return (u32)((word >> SA_BINH_UX_SHIFT) & SA_BINH_UX_MASK);
}

static inline u32 sa_binh_depth(u64 word)
{
	return (u32)((word >> SA_BINH_DEPTH_SHIFT) & SA_BINH_DEPTH_MASK);
}

static inline u16 sa_binh_exec_gen(u64 word)
{
	return (u16)((word >> SA_BINH_EXEC_SHIFT) & SA_BINH_EXEC_MASK);
}

static inline u32 sa_binh_deadline(u64 word)
{
	return (u32)((word >> SA_BINH_DEADLINE_SHIFT) & SA_BINH_DEADLINE_MASK);
}

static inline u32 sa_binder_eval_task_ux(u64 inherit_word, u16 exec_gen, u32 now)
{
	u32 ux;

	if (!inherit_word)
		return 0;
	if (!sa_binh_refs(inherit_word))
		return 0;
	if (sa_binh_exec_gen(inherit_word) != exec_gen)
		return 0;
	if (!sa_binder_time_before(now, sa_binh_deadline(inherit_word)))
		return 0;
	ux = sa_binh_ux(inherit_word);
	return ux ? (ux | SA_TYPE_INHERIT) : 0;
}

/*
 * Evaluate sender eligibility and build a TAGGED transaction descriptor.
 * Trusted system static UX starts a fresh depth-1 budget; chained inherited
 * UX preserves the original deadline without extending it and stops at
 * SA_BINDER_MAX_DEPTH.
 */
static inline int sa_binder_eval_sender(u32 static_sys_ux, u64 inherit_word,
					u16 exec_gen, u32 now, u32 budget,
					u64 *tagged_out)
{
	u32 ux = static_sys_ux & SA_UX_TYPE_MASK;
	u32 depth, deadline;

	if (ux) {
		*tagged_out = sa_btxn_pack(SA_BTXN_TAGGED,
					   SA_BSRC_SYSTEM_STATIC,
					   ux, 1, now + budget);
		return 0;
	}

	if (!inherit_word || !sa_binh_refs(inherit_word))
		return -ENOENT;
	if (sa_binh_exec_gen(inherit_word) != exec_gen)
		return -ENOENT;

	deadline = sa_binh_deadline(inherit_word);
	if (!sa_binder_time_before(now, deadline))
		return -ETIMEDOUT;

	depth = sa_binh_depth(inherit_word);
	if (depth >= SA_BINDER_MAX_DEPTH)
		return -ELOOP;

	ux = sa_binh_ux(inherit_word);
	if (!ux)
		return -ENOENT;

	*tagged_out = sa_btxn_pack(SA_BTXN_TAGGED, SA_BSRC_INHERITED,
				   ux, depth + 1, deadline);
	return 0;
}

static inline int sa_binder_task_apply_inc(u64 old, u32 ux_type, u32 depth,
					   u32 deadline, u16 exec_gen, u32 now,
					   u64 *next_out, bool *became_active)
{
	u32 refs = sa_binh_refs(old);
	u32 new_ux = ux_type & SA_UX_TYPE_MASK;
	u32 new_depth = depth;
	u32 new_deadline = deadline;
	bool old_active;

	if (!new_ux || !depth || depth > SA_BINDER_MAX_DEPTH)
		return -EINVAL;
	if (refs >= SA_BINDER_MAX_REFS)
		return -EOVERFLOW;

	old_active = refs > 0 && sa_binh_exec_gen(old) == exec_gen &&
		     sa_binder_time_before(now, sa_binh_deadline(old));

	if (old_active) {
		new_ux |= sa_binh_ux(old);
		if (sa_binh_depth(old) > new_depth)
			new_depth = sa_binh_depth(old);
		new_deadline = sa_binder_deadline_max(sa_binh_deadline(old),
						      deadline);
	}

	*next_out = sa_binh_pack(refs + 1, new_ux, new_depth, exec_gen,
				 new_deadline);
	*became_active = !old_active;
	return 0;
}

static inline int sa_binder_task_apply_dec(u64 old, u64 *next_out,
					   bool *became_inactive)
{
	u32 refs = sa_binh_refs(old);

	if (!refs)
		return -EINVAL;

	if (refs == 1) {
		*next_out = 0;
		*became_inactive = true;
		return 0;
	}

	*next_out = sa_binh_pack(refs - 1, sa_binh_ux(old), sa_binh_depth(old),
				 sa_binh_exec_gen(old), sa_binh_deadline(old));
	*became_inactive = false;
	return 0;
}

#endif /* _OPLUS_SA_BINDER_H */
