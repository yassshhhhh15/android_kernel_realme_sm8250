// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025, Oplus. All rights reserved.
 *
 * Purely observational kprobe monitor for cgroup_procs_write targeting key
 * Android system processes. Disabled by default; enabled on demand via
 * /sys/kernel/kp_freeze_detect/kp_freeze_detect/cgroup_hook_enabled.
 * Does not modify cgroup_procs_write arguments or block cgroup transitions.
 */

#define pr_fmt(fmt) "kp_freeze_detect: " fmt

#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/stat.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#define CREATE_TRACE_POINTS
#include "kp_freeze_trace.h"

#define KP_FREEZE_DETECT_APPID		20120
#define FREEZE_DETECT_DCS_TAG		"CriticalLog"
#define FREEZE_DETECT_DCS_EVENTID	"key_process_frozen"
#define KP_MODULE_NAME			"kp_freeze_detect"
#define KP_PID_BUF_LEN			32

static DEFINE_MUTEX(kp_lock);
static atomic_t cgroup_hook_enabled = ATOMIC_INIT(0);
static bool is_kprobe_registered;

static struct kprobe kp_cgroup_write;
static struct kobject *kp_kobj;

static s64 get_timestamp_ms(void)
{
	struct timespec64 now;

	ktime_get_real_ts64(&now);
	return timespec64_to_ns(&now) / NSEC_PER_MSEC;
}

static bool is_key_process(struct task_struct *tsk)
{
	struct task_struct *t = tsk->group_leader;

	if (!t)
		return false;

	if (!strncmp(t->comm, "system_server", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "surfaceflinger", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "Binder:netd", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "Binder:vold", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "Binder:camerase", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "audioserver", TASK_COMM_LEN))
		return true;

	return false;
}

static int handler_pre_cgroup_procs_write(struct kprobe *p,
					  struct pt_regs *regs)
{
	const char *buf;
	size_t nbytes, copy_len;
	char kbuf[KP_PID_BUF_LEN];
	struct task_struct *task;
	pid_t pid;

	if (!atomic_read(&cgroup_hook_enabled))
		return 0;

	buf = (const char *)regs->regs[1];
	nbytes = (size_t)regs->regs[2];
	if (!buf || !nbytes)
		return 0;

	copy_len = min_t(size_t, nbytes, sizeof(kbuf) - 1);
	if (copy_from_kernel_nofault(kbuf, buf, copy_len))
		return 0;
	kbuf[copy_len] = '\0';

	if (kstrtoint(strim(kbuf), 0, &pid) || pid <= 0)
		return 0;

	rcu_read_lock();
	task = find_task_by_vpid(pid);
	if (task && is_key_process(task)) {
		pr_info_ratelimited("key process (pid:%d comm:%s) cgroup write observed\n",
				    task->pid, task->comm);
		trace_key_process_frozen(get_timestamp_ms(),
					 KP_FREEZE_DETECT_APPID,
					 FREEZE_DETECT_DCS_TAG,
					 FREEZE_DETECT_DCS_EVENTID,
					 task->comm);
	}
	rcu_read_unlock();

	return 0;
}

static int register_cgroup_kprobe_locked(void)
{
	int ret;

	if (is_kprobe_registered)
		return 0;

	memset(&kp_cgroup_write, 0, sizeof(kp_cgroup_write));
	kp_cgroup_write.pre_handler = handler_pre_cgroup_procs_write;
	kp_cgroup_write.symbol_name = "cgroup_procs_write";

	ret = register_kprobe(&kp_cgroup_write);
	if (ret < 0) {
		pr_err("register cgroup_kprobe failed: %d\n", ret);
		return ret;
	}

	is_kprobe_registered = true;
	pr_info("cgroup_kprobe registered (observational mode)\n");
	return 0;
}

static void unregister_cgroup_kprobe_locked(void)
{
	if (!is_kprobe_registered)
		return;

	unregister_kprobe(&kp_cgroup_write);
	is_kprobe_registered = false;
	pr_info("cgroup_kprobe unregistered\n");
}

static ssize_t cgroup_hook_enabled_show(struct kobject *kobj,
					struct kobj_attribute *attr,
					char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&cgroup_hook_enabled));
}

static ssize_t cgroup_hook_enabled_store(struct kobject *kobj,
					 struct kobj_attribute *attr,
					 const char *buf, size_t count)
{
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret < 0)
		return ret;

	mutex_lock(&kp_lock);
	if (val) {
		ret = register_cgroup_kprobe_locked();
		if (ret < 0) {
			atomic_set(&cgroup_hook_enabled, 0);
			mutex_unlock(&kp_lock);
			return ret;
		}
		atomic_set(&cgroup_hook_enabled, 1);
	} else {
		atomic_set(&cgroup_hook_enabled, 0);
		unregister_cgroup_kprobe_locked();
	}
	mutex_unlock(&kp_lock);

	return count;
}

static struct kobj_attribute cgroup_hook_attr =
	__ATTR(cgroup_hook_enabled, 0644,
	       cgroup_hook_enabled_show, cgroup_hook_enabled_store);

static struct attribute *kp_attrs[] = {
	&cgroup_hook_attr.attr,
	NULL,
};

static const struct attribute_group kp_attr_group = {
	.name	= KP_MODULE_NAME,
	.attrs	= kp_attrs,
};

static int __init kp_freeze_detect_init(void)
{
	int ret;

	kp_kobj = kobject_create_and_add(KP_MODULE_NAME, kernel_kobj);
	if (!kp_kobj)
		return -ENOMEM;

	ret = sysfs_create_group(kp_kobj, &kp_attr_group);
	if (ret) {
		kobject_put(kp_kobj);
		kp_kobj = NULL;
		return ret;
	}

	pr_info("loaded\n");
	return 0;
}

static void __exit kp_freeze_detect_exit(void)
{
	sysfs_remove_group(kp_kobj, &kp_attr_group);
	kobject_put(kp_kobj);
	kp_kobj = NULL;

	mutex_lock(&kp_lock);
	atomic_set(&cgroup_hook_enabled, 0);
	unregister_cgroup_kprobe_locked();
	mutex_unlock(&kp_lock);

	pr_info("exit\n");
}

module_init(kp_freeze_detect_init);
module_exit(kp_freeze_detect_exit);

MODULE_DESCRIPTION("OPLUS key process freeze observer");
MODULE_LICENSE("GPL");
