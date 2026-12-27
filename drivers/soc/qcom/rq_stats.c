// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2010-2015, 2017, 2019-2021, The Linux Foundation. All rights reserved.
 *
 * Deferred timer sysfs interface (/sys/devices/system/cpu/cpu0/rq-stats/def_timer_ms)
 * used by QTI msm_irqbalance to wake via poll(2) on sysfs_notify().
 */

#include <linux/cpu.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <trace/hooks/sched.h>

#define MAX_LONG_SIZE			24
#define DEFAULT_DEF_TIMER_JIFFIES	5UL
#define MAX_DEF_TIMER_MS		(3600U * MSEC_PER_SEC)

struct rq_data {
	raw_spinlock_t lock;
	unsigned long def_timer_jiffies;
	unsigned long def_timer_last_jiffy;
	u64 def_start_time_ns;
	struct kobject *kobj;
	struct work_struct def_timer_work;
};

static struct rq_data rq_info;
static struct workqueue_struct *rq_wq;
static bool trace_registered;

static void wakeup_user(void *ignore, void *extra)
{
	unsigned long flags;
	unsigned long now = jiffies;
	bool notify = false;

	raw_spin_lock_irqsave(&rq_info.lock, flags);
	if (rq_info.def_timer_jiffies &&
	    time_after_eq(now, rq_info.def_timer_last_jiffy +
			       rq_info.def_timer_jiffies)) {
		rq_info.def_timer_last_jiffy = now;
		notify = true;
	}
	raw_spin_unlock_irqrestore(&rq_info.lock, flags);

	if (notify)
		queue_work(rq_wq, &rq_info.def_timer_work);
}

static void def_work_fn(struct work_struct *work)
{
	sysfs_notify(rq_info.kobj, NULL, "def_timer_ms");
}

static ssize_t def_timer_ms_show(struct kobject *kobj,
				 struct kobj_attribute *attr, char *buf)
{
	unsigned long flags;
	u64 start_ns, now_ns, diff_ms = 0;

	raw_spin_lock_irqsave(&rq_info.lock, flags);
	start_ns = rq_info.def_start_time_ns;
	raw_spin_unlock_irqrestore(&rq_info.lock, flags);

	now_ns = ktime_get_ns();
	if (now_ns > start_ns)
		diff_ms = div_u64(now_ns - start_ns, NSEC_PER_MSEC);

	return scnprintf(buf, MAX_LONG_SIZE, "%u\n", (unsigned int)diff_ms);
}

static ssize_t def_timer_ms_store(struct kobject *kobj,
				  struct kobj_attribute *attr,
				  const char *buf, size_t count)
{
	unsigned long flags;
	unsigned int val = 0;

	if (kstrtouint(buf, 0, &val) || val > MAX_DEF_TIMER_MS)
		return -EINVAL;

	raw_spin_lock_irqsave(&rq_info.lock, flags);
	rq_info.def_timer_jiffies = val ? max(1UL, msecs_to_jiffies(val)) : 0;
	rq_info.def_timer_last_jiffy = jiffies;
	rq_info.def_start_time_ns = ktime_get_ns();
	raw_spin_unlock_irqrestore(&rq_info.lock, flags);

	return count;
}

static struct kobj_attribute def_timer_ms_attr =
	__ATTR(def_timer_ms, 0600, def_timer_ms_show, def_timer_ms_store);

static struct attribute *rq_attrs[] = {
	&def_timer_ms_attr.attr,
	NULL,
};

static const struct attribute_group rq_attr_group = {
	.attrs = rq_attrs,
};

static int __init init_rq_attribs(void)
{
	struct device *cpu0_dev;
	int err;

	cpu0_dev = get_cpu_device(0);
	if (!cpu0_dev)
		return -ENODEV;

	rq_info.kobj = kobject_create_and_add("rq-stats", &cpu0_dev->kobj);
	if (!rq_info.kobj)
		return -ENOMEM;

	err = sysfs_create_group(rq_info.kobj, &rq_attr_group);
	if (err) {
		kobject_put(rq_info.kobj);
		rq_info.kobj = NULL;
		return err;
	}

	kobject_uevent(rq_info.kobj, KOBJ_ADD);
	return 0;
}

static int __init msm_rq_stats_init(void)
{
	int ret;

	if (!IS_ENABLED(CONFIG_SMP))
		return -EPERM;

	rq_wq = alloc_ordered_workqueue("rq_stats", WQ_FREEZABLE);
	if (!rq_wq)
		return -ENOMEM;

	raw_spin_lock_init(&rq_info.lock);
	INIT_WORK(&rq_info.def_timer_work, def_work_fn);
	rq_info.def_timer_jiffies = DEFAULT_DEF_TIMER_JIFFIES;
	rq_info.def_timer_last_jiffy = jiffies;
	rq_info.def_start_time_ns = ktime_get_ns();

	ret = init_rq_attribs();
	if (ret)
		goto err_destroy_wq;

	ret = register_trace_android_vh_jiffies_update(wakeup_user, NULL);
	if (ret)
		goto err_remove_sysfs;

	trace_registered = true;
	pr_info("rq_stats: registered deferred timer sysfs for msm_irqbalance\n");
	return 0;

err_remove_sysfs:
	sysfs_remove_group(rq_info.kobj, &rq_attr_group);
	kobject_put(rq_info.kobj);
	rq_info.kobj = NULL;
err_destroy_wq:
	destroy_workqueue(rq_wq);
	rq_wq = NULL;
	return ret;
}

static void __exit msm_rq_stats_exit(void)
{
	if (trace_registered) {
		unregister_trace_android_vh_jiffies_update(wakeup_user, NULL);
		trace_registered = false;
	}
	cancel_work_sync(&rq_info.def_timer_work);
	if (rq_wq) {
		destroy_workqueue(rq_wq);
		rq_wq = NULL;
	}
	if (rq_info.kobj) {
		sysfs_remove_group(rq_info.kobj, &rq_attr_group);
		kobject_put(rq_info.kobj);
		rq_info.kobj = NULL;
	}
}

late_initcall(msm_rq_stats_init);
module_exit(msm_rq_stats_exit);

MODULE_DESCRIPTION("Qualcomm Run Queue Stats deferred timer notifier");
MODULE_LICENSE("GPL");
