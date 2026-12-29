// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS Locking Strategy core for SM8250 Linux 6.18.
 *
 * All locking policies default to DISABLED (0) at module load and are gated
 * behind static keys so default runtime overhead and deadlock risk are zero.
 *
 * Copyright (C) 2020-2026 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_locking_strategy: " fmt

#include <linux/jump_label.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/sched.h>
#include <linux/sysfs.h>
#include <linux/tracepoint.h>

#include "locking_main.h"
#include "shared_mem_channel.h"

#define FEATURE_ENABLE_ALL	0xFFFFFFFFU

DEFINE_STATIC_KEY_FALSE(lk_mutex_key);
DEFINE_STATIC_KEY_FALSE(lk_rwsem_key);
DEFINE_STATIC_KEY_FALSE(lk_futex_key);
DEFINE_STATIC_KEY_FALSE(lk_osq_key);
DEFINE_STATIC_KEY_FALSE(lk_rwsem_prio_key);
DEFINE_STATIC_KEY_FALSE(lk_lock_boost_key);
DEFINE_STATIC_KEY_FALSE(lk_shm_channel_key);

static DEFINE_MUTEX(lk_enable_lock);

/* Safe default OFF: userspace must explicitly opt in per feature bit. */
unsigned int g_opt_enable;
EXPORT_SYMBOL_GPL(g_opt_enable);

unsigned int g_opt_debug;
unsigned int sysctl_sched_preempt_delay_us = SCHED_PREEMPT_DELAY_DEFAULT_US;
int sysctl_lock_boost_debug_enable;

static unsigned int dynamic_switch = FEATURE_ENABLE_ALL;

static void sync_static_key(struct static_key_false *key, bool enable)
{
	if (enable && !static_key_enabled(key))
		static_branch_enable(key);
	else if (!enable && static_key_enabled(key))
		static_branch_disable(key);
}

int locking_set_enable(unsigned int val)
{
	unsigned int prev, next;

	mutex_lock(&lk_enable_lock);
	prev = g_opt_enable;
	next = val & LK_FEATURE_MASK & dynamic_switch;

	sync_static_key(&lk_mutex_key, !!(next & LK_MUTEX_ENABLE));
	sync_static_key(&lk_rwsem_key, !!(next & LK_RWSEM_ENABLE));
	sync_static_key(&lk_futex_key, !!(next & LK_FUTEX_ENABLE));
	sync_static_key(&lk_osq_key, !!(next & LK_OSQ_ENABLE));
	sync_static_key(&lk_rwsem_prio_key, !!(next & LK_RWSEM_PRIORITY_ENABLE));
	sync_static_key(&lk_lock_boost_key, !!(next & LK_LOCK_BOOST_ENABLE));
	sync_static_key(&lk_shm_channel_key, !!(next & LK_SHM_CHANNEL_ENABLE));

	WRITE_ONCE(g_opt_enable, next);
	mutex_unlock(&lk_enable_lock);

	if ((prev & LK_LOCK_BOOST_ENABLE) && !(next & LK_LOCK_BOOST_ENABLE))
		lock_boost_cancel_all_timers();

	pr_info("locking_enable updated: 0x%x -> 0x%x\n", prev, next);
	return 0;
}

static void parse_dts_switch(void)
{
	struct device_node *np;
	u32 val;
	int ret;

	np = of_find_node_by_name(NULL, "oplus_sync_ipc");
	if (!np) {
		dynamic_switch = FEATURE_ENABLE_ALL;
		return;
	}

	ret = of_property_read_u32(np, "disable", &val);
	if (!ret) {
		dynamic_switch = val;
		pr_info("oplus_sync_ipc disable mask: 0x%x\n", dynamic_switch);
	} else {
		dynamic_switch = FEATURE_ENABLE_ALL;
	}
	of_node_put(np);
}

static int locking_enable_param_set(const char *val,
				    const struct kernel_param *kp)
{
	unsigned int v;
	int ret = kstrtouint(val, 0, &v);

	if (ret)
		return ret;

	return locking_set_enable(v);
}

static int locking_enable_param_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "0x%x\n", READ_ONCE(g_opt_enable));
}

static const struct kernel_param_ops locking_enable_param_ops = {
	.set = locking_enable_param_set,
	.get = locking_enable_param_get,
};

module_param_cb(locking_enable, &locking_enable_param_ops, NULL, 0644);
MODULE_PARM_DESC(locking_enable,
		 "Feature bitmask (default 0: all disabled)");

module_param_named(locking_debug, g_opt_debug, uint, 0644);
MODULE_PARM_DESC(locking_debug, "Debug logging bitmask (default 0)");

static int lock_boost_delay_us_set(const char *val,
				   const struct kernel_param *kp)
{
	unsigned int v;
	int ret = kstrtouint(val, 0, &v);

	if (ret)
		return ret;
	if (v > SCHED_PREEMPT_DELAY_MAX_US)
		v = SCHED_PREEMPT_DELAY_MAX_US;
	WRITE_ONCE(sysctl_sched_preempt_delay_us, v);
	return 0;
}

static int lock_boost_delay_us_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(sysctl_sched_preempt_delay_us));
}

static const struct kernel_param_ops lock_boost_delay_us_ops = {
	.set = lock_boost_delay_us_set,
	.get = lock_boost_delay_us_get,
};

module_param_cb(sched_preempt_delay_us, &lock_boost_delay_us_ops, NULL, 0644);
MODULE_PARM_DESC(sched_preempt_delay_us,
		 "Preemption delay in us (default 30, max 500)");

module_param_named(lock_boost_debug_enable, sysctl_lock_boost_debug_enable,
		   int, 0644);

static int __init locking_opt_init(void)
{
	int ret;

	parse_dts_switch();

	ret = lk_sysfs_init();
	if (ret)
		return ret;

	ret = register_rwsem_vendor_hooks();
	if (ret)
		goto err_sysfs;

	ret = register_mutex_vendor_hooks();
	if (ret)
		goto err_rwsem;

	ret = register_futex_vendor_hooks();
	if (ret)
		goto err_mutex;

	ret = sched_boost_init();
	if (ret)
		goto err_futex;

	ret = register_lock_boost_vendor_hooks();
	if (ret)
		goto err_shm;

	ret = krn_reliab_init();
	if (ret)
		goto err_lock_boost;

	pr_info("loaded (locking_enable=0x%x, allowed_mask=0x%lx)\n",
		READ_ONCE(g_opt_enable), dynamic_switch & LK_FEATURE_MASK);
	return 0;

err_lock_boost:
	unregister_lock_boost_vendor_hooks();
err_shm:
	sched_boost_exit();
err_futex:
	unregister_futex_vendor_hooks();
err_mutex:
	unregister_mutex_vendor_hooks();
err_rwsem:
	unregister_rwsem_vendor_hooks();
	tracepoint_synchronize_unregister();
err_sysfs:
	lk_sysfs_exit();
	return ret;
}

static void __exit locking_opt_exit(void)
{
	locking_set_enable(0);
	krn_reliab_exit();
	unregister_lock_boost_vendor_hooks();
	sched_boost_exit();
	unregister_futex_vendor_hooks();
	unregister_mutex_vendor_hooks();
	unregister_rwsem_vendor_hooks();
	tracepoint_synchronize_unregister();
	lk_sysfs_exit();
}

module_init(locking_opt_init);
module_exit(locking_opt_exit);

MODULE_DESCRIPTION("Oplus Locking Strategy Vendor Hooks Driver");
MODULE_LICENSE("GPL");
