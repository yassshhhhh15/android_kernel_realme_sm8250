/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * OPLUS Locking Strategy for SM8250 Linux 6.18.
 *
 * task_struct slot ownership audit:
 *   android_vendor_data1[0..5] : owned by oplus_sched_ext (HMBird II)
 *   android_oem_data1[0]       : owned by oplus_locking_strategy (packed u64)
 *   android_oem_data1[1]       : unused (reserved free)
 *   android_oem_data1[2]       : owned by oplus_sched_assist (SA_INHERIT_STATE)
 *   android_oem_data1[3]       : owned by oplus_sched_assist (SA_IM_STATE)
 *   android_oem_data1[4]       : owned by oplus_sched_assist (SA_UX_STATE)
 *   android_oem_data1[5]       : owned by oplus_sched_assist (SA_EXEC_ID)
 *
 * Copyright (C) 2020-2026 Oplus. All rights reserved.
 */

#ifndef _OPLUS_LOCKING_MAIN_H_
#define _OPLUS_LOCKING_MAIN_H_

#include <linux/atomic.h>
#include <linux/build_bug.h>
#include <linux/jump_label.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/types.h>

#include "locks/futex.h"
#include "locks/mutex.h"
#include "locks/rwsem.h"

/*
 * task_struct->android_oem_data1[0] packed layout:
 *   [55:0]  opt_spin_start_ns (sched_clock() ns, wrap-safe delta)
 *   [56]    LK_TASK_RWSEM_BLOCK_UX_BIT
 *   [57]    LK_TASK_LOCK_BOOST_COUNT_BIT
 *   [58]    LK_TASK_LOCK_BOOST_TICKOUT_BIT
 *   [63:59] reserved
 */
#define LK_OEM_SLOT_IDX			0
#define LK_OPT_SPIN_NS_BITS		56
#define LK_OPT_SPIN_NS_MASK		((1ULL << LK_OPT_SPIN_NS_BITS) - 1ULL)

#define LK_TASK_RWSEM_BLOCK_UX_BIT	56
#define LK_TASK_LOCK_BOOST_COUNT_BIT	57
#define LK_TASK_LOCK_BOOST_TICKOUT_BIT	58

static_assert(ARRAY_SIZE(((struct task_struct *)0)->android_oem_data1) >
	      LK_OEM_SLOT_IDX);
static_assert(LK_OEM_SLOT_IDX < 2); /* Must stay below SA_INHERIT_STATE (2). */
static_assert(LK_TASK_LOCK_BOOST_TICKOUT_BIT < 64);

static inline u64 lk_task_opt_spin_read(const struct task_struct *t)
{
	return READ_ONCE(t->android_oem_data1[LK_OEM_SLOT_IDX]) &
	       LK_OPT_SPIN_NS_MASK;
}

static inline void lk_task_opt_spin_write(struct task_struct *t, u64 ns)
{
	u64 *slot = &t->android_oem_data1[LK_OEM_SLOT_IDX];
	u64 old, new;

	old = READ_ONCE(*slot);
	do {
		new = (old & ~LK_OPT_SPIN_NS_MASK) | (ns & LK_OPT_SPIN_NS_MASK);
	} while (!try_cmpxchg64(slot, &old, new));
}

static inline bool lk_task_flag_test(const struct task_struct *t,
				     unsigned int bit)
{
	return !!(READ_ONCE(t->android_oem_data1[LK_OEM_SLOT_IDX]) &
		  BIT_ULL(bit));
}

static inline void lk_task_flag_set(struct task_struct *t, unsigned int bit)
{
	u64 *slot = &t->android_oem_data1[LK_OEM_SLOT_IDX];
	u64 mask = BIT_ULL(bit);
	u64 old, new;

	old = READ_ONCE(*slot);
	do {
		if (old & mask)
			return;
		new = old | mask;
	} while (!try_cmpxchg64(slot, &old, new));
}

static inline void lk_task_flag_clear(struct task_struct *t, unsigned int bit)
{
	u64 *slot = &t->android_oem_data1[LK_OEM_SLOT_IDX];
	u64 mask = BIT_ULL(bit);
	u64 old, new;

	old = READ_ONCE(*slot);
	do {
		if (!(old & mask))
			return;
		new = old & ~mask;
	} while (!try_cmpxchg64(slot, &old, new));
}

static inline bool lk_task_flag_test_and_clear(struct task_struct *t,
					       unsigned int bit)
{
	u64 *slot = &t->android_oem_data1[LK_OEM_SLOT_IDX];
	u64 mask = BIT_ULL(bit);
	u64 old, new;

	old = READ_ONCE(*slot);
	do {
		if (!(old & mask))
			return false;
		new = old & ~mask;
	} while (!try_cmpxchg64(slot, &old, new));

	return true;
}

/* Feature enable bitmask (defaults to 0 / all disabled at module load). */
#define LK_MUTEX_ENABLE			BIT(0)
#define LK_RWSEM_ENABLE			BIT(1)
#define LK_FUTEX_ENABLE			BIT(2)
#define LK_OSQ_ENABLE			BIT(3)
#define LK_RWSEM_PRIORITY_ENABLE	BIT(8)
#define LK_LOCK_BOOST_ENABLE		BIT(10)
#define LK_SHM_CHANNEL_ENABLE		BIT(11)

#define LK_FEATURE_MASK (LK_MUTEX_ENABLE | LK_RWSEM_ENABLE | \
			 LK_FUTEX_ENABLE | LK_OSQ_ENABLE | \
			 LK_RWSEM_PRIORITY_ENABLE | LK_LOCK_BOOST_ENABLE | \
			 LK_SHM_CHANNEL_ENABLE)

enum {
	LK_DEBUG_PRINTK = BIT(0),
	LK_DEBUG_FTRACE = BIT(1),
};

#define SCHED_PREEMPT_DELAY_DEFAULT_US	30
#define SCHED_PREEMPT_DELAY_MAX_US	500

/* Static keys for zero-overhead default-off fast paths. */
DECLARE_STATIC_KEY_FALSE(lk_mutex_key);
DECLARE_STATIC_KEY_FALSE(lk_rwsem_key);
DECLARE_STATIC_KEY_FALSE(lk_futex_key);
DECLARE_STATIC_KEY_FALSE(lk_osq_key);
DECLARE_STATIC_KEY_FALSE(lk_rwsem_prio_key);
DECLARE_STATIC_KEY_FALSE(lk_lock_boost_key);
DECLARE_STATIC_KEY_FALSE(lk_shm_channel_key);

extern unsigned int g_opt_enable;
extern unsigned int g_opt_debug;
extern unsigned int sysctl_sched_preempt_delay_us;
extern int sysctl_lock_boost_debug_enable;
extern int thread_info_ctrl;
extern struct proc_dir_entry *d_oplus_locking;

static inline bool locking_opt_debug(unsigned int debug)
{
	return !!(READ_ONCE(g_opt_debug) & debug);
}

int locking_set_enable(unsigned int val);
int lk_sysfs_init(void);
void lk_sysfs_exit(void);

int register_lock_boost_vendor_hooks(void);
void unregister_lock_boost_vendor_hooks(void);
void lock_boost_cancel_all_timers(void);

int krn_reliab_init(void);
void krn_reliab_exit(void);

#endif /* _OPLUS_LOCKING_MAIN_H_ */
