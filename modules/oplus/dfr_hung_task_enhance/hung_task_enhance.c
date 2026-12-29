// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2019-2020 Oplus. All rights reserved.
 *
 * Non-destructive hung task observer attaching to
 * android_vh_check_uninterruptible_tasks / _dn. Does not mutate
 * task->last_switch_count or task->last_switch_time (preserving core
 * khungtaskd and hung_task_panic=1 behavior), never forces BUG()/panic(),
 * and defaults to report-only (kill_enable=0).
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cred.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#include <linux/signal.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/tracepoint.h>
#include <linux/types.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>
#include <trace/hooks/hung_task.h>

#include <soc/oplus/dfr/oplus_bsp_dfr_ubt.h>
#include <soc/oplus/dfr/theia_send_event.h>

#define CREATE_TRACE_POINTS
#include "hungtask_trace.h"

#define HUNG_TASK_KILL_LEN		128
#define DISP_TASK_COMM_LEN_MASK		10
#define MAX_IO_WAIT_HUNG		5
#define HUNG_TASK_DEFAULT_WARNINGS	10
#define HUNG_BT_QUEUE_DEPTH		4

#define THEIA_KEY_PROCESS_HUNG_APPID	20120
#define THEIA_LOG_TAG			"CriticalLog"
#define THEIA_EVENT_ID			"Theia"
#define THEIA_LOG_TYPE_INIT_HUNG	"hung_task"

static bool enable = true;
module_param(enable, bool, 0644);
MODULE_PARM_DESC(enable, "Enable hung task enhanced reporting (default: true)");

static bool kill_enable;
module_param(kill_enable, bool, 0644);
MODULE_PARM_DESC(kill_enable,
		 "Opt-in SIGKILL for hung non-init key processes (default: false, report-only)");

static int max_iowait_count = MAX_IO_WAIT_HUNG;
module_param(max_iowait_count, int, 0644);
MODULE_PARM_DESC(max_iowait_count,
		 "IO-wait hung task warning threshold (default: 5, never panics)");

static int hung_task_warnings = HUNG_TASK_DEFAULT_WARNINGS;
static char last_hung_task_info[HUNG_TASK_KILL_LEN];
static int io_wait_count;
static bool ubt_initialized;

struct hung_bt_slot {
	struct task_struct *task;
	unsigned long timeout;
	unsigned int state;
};

static DEFINE_SPINLOCK(hung_bt_lock);
static struct hung_bt_slot hung_bt_queue[HUNG_BT_QUEUE_DEPTH];
static unsigned int hung_bt_head;
static unsigned int hung_bt_tail;
static struct work_struct hung_bt_work;

static s64 get_timestamp_ms(void)
{
	struct timespec64 now;

	ktime_get_real_ts64(&now);
	return timespec64_to_ns(&now) / NSEC_PER_MSEC;
}

static void hung_bt_work_func(struct work_struct *work)
{
	for (;;) {
		struct hung_bt_slot slot = {};
		unsigned long flags;

		spin_lock_irqsave(&hung_bt_lock, flags);
		if (hung_bt_head == hung_bt_tail) {
			spin_unlock_irqrestore(&hung_bt_lock, flags);
			break;
		}
		slot = hung_bt_queue[hung_bt_tail];
		hung_bt_queue[hung_bt_tail].task = NULL;
		hung_bt_tail = (hung_bt_tail + 1) % HUNG_BT_QUEUE_DEPTH;
		spin_unlock_irqrestore(&hung_bt_lock, flags);

		if (slot.task) {
			dump_userspace_bt(slot.task);
			put_task_struct(slot.task);
		}
	}
}

static void queue_hung_ubt(struct task_struct *t, unsigned long timeout,
			   unsigned int state)
{
	unsigned long flags;
	unsigned int next;

	spin_lock_irqsave(&hung_bt_lock, flags);
	next = (hung_bt_head + 1) % HUNG_BT_QUEUE_DEPTH;
	if (next == hung_bt_tail) {
		spin_unlock_irqrestore(&hung_bt_lock, flags);
		return;
	}
	get_task_struct(t);
	hung_bt_queue[hung_bt_head].task = t;
	hung_bt_queue[hung_bt_head].timeout = timeout;
	hung_bt_queue[hung_bt_head].state = state;
	hung_bt_head = next;
	spin_unlock_irqrestore(&hung_bt_lock, flags);

	schedule_work(&hung_bt_work);
}

static bool is_userspace_key_process(struct task_struct *t)
{
	const struct cred *tcred = __task_cred(t);
	struct task_struct *parent = rcu_dereference(t->real_parent);
	kuid_t uid = tcred->uid;
	bool root_uid = uid_eq(uid, GLOBAL_ROOT_UID);
	bool system_uid = uid_eq(uid, make_kuid(&init_user_ns, 1000));

	if (!strcmp(t->comm, "main") && root_uid &&
	    parent && !strcmp(parent->comm, "init"))
		return true;
	if (!strncmp(t->comm, "system_server", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "surfaceflinger", TASK_COMM_LEN))
		return true;
	if (!strncmp(t->comm, "Binder:", 7) &&
	    t->group_leader && t->group_leader->pid == t->pid &&
	    system_uid && parent && !strcmp(parent->comm, "main"))
		return true;
	if (!strcmp(t->comm, "init") && root_uid && t->pid == 1)
		return true;
	if (!strcmp(t->comm, "init") && root_uid &&
	    parent && !strcmp(parent->comm, "init") && parent->pid == 1)
		return true;
	if (!strcmp(t->comm, "watchdog") &&
	    t->group_leader && !strcmp(t->group_leader->comm, "system_server"))
		return true;

	return false;
}

static bool is_ignore_process(struct task_struct *t)
{
	if (!strncmp(t->comm, "mdss_dsi_event", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "msm-core:sampli", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "mdss_fb0", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "mdss_fb_ffl0", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "hdcp_2x", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "dp_hdcp2p2", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "opmonitor_boot", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "panic_flush", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "fb_flush", TASK_COMM_LEN) ||
	    !strncmp(t->comm, "crtc_commit", DISP_TASK_COMM_LEN_MASK) ||
	    !strncmp(t->comm, "crtc_event", DISP_TASK_COMM_LEN_MASK))
		return true;

	return false;
}

static void oplus_check_hung_task(struct task_struct *t, unsigned long timeout)
{
	unsigned int state = READ_ONCE(t->__state);
	unsigned long switch_count = t->nvcsw + t->nivcsw;
	unsigned int local_iowait = 0;
	char extra_info[128];

	if (!READ_ONCE(enable) || is_ignore_process(t))
		return;

	if (!(state & TASK_UNINTERRUPTIBLE) ||
	    (state & (TASK_WAKEKILL | TASK_NOLOAD | TASK_FROZEN)))
		return;

	if (unlikely(!switch_count))
		return;

	/*
	 * Read-only check: NEVER mutate t->last_switch_count or
	 * t->last_switch_time here so core khungtaskd and hung_task_panic=1
	 * continue to operate identically.
	 */
	if (switch_count != t->last_switch_count)
		return;

	if (time_is_after_jiffies(t->last_switch_time + timeout * HZ))
		return;

	if (t->in_iowait) {
		pr_err("task %s:%d io wait too long\n", t->comm, t->pid);
		if (t->mm && t == t->group_leader) {
			io_wait_count++;
			local_iowait = 1;
			scnprintf(extra_info, sizeof(extra_info),
				  "task %s:%d io wait too long",
				  t->comm, t->pid);
			theia_send_event_atomic(
				THEIA_EVENT_HUNGTASK,
				THEIA_LOGINFO_ANDROID_LOG |
				THEIA_LOGINFO_KERNEL_LOG,
				extra_info);
		}
	}

	if (is_userspace_key_process(t)) {
		scnprintf(last_hung_task_info, sizeof(last_hung_task_info),
			  "%s,uninterruptible for %lu seconds",
			  t->comm, timeout);
		pr_err("key task %s:%d blocked for >%lu s in state 0x%x\n",
		       t->comm, t->pid, timeout, state);

		scnprintf(extra_info, sizeof(extra_info),
			  "task %s:%d blocked for >%lu s in state 0x%x",
			  t->comm, t->pid, timeout, state);
		trace_init_hung(get_timestamp_ms(),
				THEIA_KEY_PROCESS_HUNG_APPID,
				THEIA_LOG_TAG, THEIA_EVENT_ID,
				THEIA_LOG_TYPE_INIT_HUNG, extra_info);
		trace_hungtask_monitor(get_timestamp_ms(),
				       THEIA_KEY_PROCESS_HUNG_APPID,
				       THEIA_LOG_TAG, THEIA_EVENT_ID,
				       THEIA_LOG_TYPE_INIT_HUNG,
				       (int)timeout, t->comm, t->pid);

		queue_hung_ubt(t, timeout, state);
		sched_show_task(t);

		if (READ_ONCE(kill_enable) && !is_global_init(t)) {
			pr_warn("kill_enable=1: sending SIGKILL to %s:%d\n",
				t->comm, t->pid);
			send_sig_info(SIGKILL, SEND_SIG_PRIV, t);
			wake_up_process(t);
		}
	}

	if (hung_task_warnings > 0 || local_iowait) {
		if (hung_task_warnings > 0)
			hung_task_warnings--;
		pr_err("INFO: task %s:%d blocked for >%lu seconds\n",
		       t->comm, t->pid, timeout);
	}
}

static void io_check_hung_detection(void *ignore, struct task_struct *t,
				    unsigned long timeout, bool *need_check)
{
	if (!t)
		return;

	oplus_check_hung_task(t, timeout);
}

static void io_block_done(void *ignore, void *extra)
{
	int limit = READ_ONCE(max_iowait_count);

	if (limit > 0 && io_wait_count >= limit)
		pr_err("IO-wait hung task threshold reached: %d >= %d (report-only)\n",
		       io_wait_count, limit);
	io_wait_count = 0;
}

static int __init hung_task_enhance_init(void)
{
	int ret;

	INIT_WORK(&hung_bt_work, hung_bt_work_func);

	ret = register_trace_android_vh_check_uninterruptible_tasks(
		io_check_hung_detection, NULL);
	if (ret) {
		pr_err("register check_uninterruptible_tasks hook failed: %d\n",
		       ret);
		return ret;
	}

	ret = register_trace_android_vh_check_uninterruptible_tasks_dn(
		io_block_done, NULL);
	if (ret) {
		pr_err("register check_uninterruptible_tasks_dn hook failed: %d\n",
		       ret);
		unregister_trace_android_vh_check_uninterruptible_tasks(
			io_check_hung_detection, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}

	ret = dump_userspace_init("ubt,hung_task");
	if (ret)
		pr_warn("ubt platform device register failed: %d\n", ret);
	else
		ubt_initialized = true;

	pr_info("initialized (report-only default, kill_enable=%d)\n",
		READ_ONCE(kill_enable));
	return 0;
}

static void __exit hung_task_enhance_exit(void)
{
	unsigned long flags;

	unregister_trace_android_vh_check_uninterruptible_tasks(
		io_check_hung_detection, NULL);
	unregister_trace_android_vh_check_uninterruptible_tasks_dn(
		io_block_done, NULL);
	tracepoint_synchronize_unregister();

	cancel_work_sync(&hung_bt_work);

	spin_lock_irqsave(&hung_bt_lock, flags);
	while (hung_bt_tail != hung_bt_head) {
		struct task_struct *t = hung_bt_queue[hung_bt_tail].task;

		hung_bt_queue[hung_bt_tail].task = NULL;
		hung_bt_tail = (hung_bt_tail + 1) % HUNG_BT_QUEUE_DEPTH;
		if (t)
			put_task_struct(t);
	}
	spin_unlock_irqrestore(&hung_bt_lock, flags);

	if (ubt_initialized) {
		dump_userspace_exit();
		ubt_initialized = false;
	}

	pr_info("exit\n");
}

module_init(hung_task_enhance_init);
module_exit(hung_task_enhance_exit);

MODULE_DESCRIPTION("OPLUS hung task enhanced observer (non-destructive)");
MODULE_VERSION("1.0");
MODULE_LICENSE("GPL");
