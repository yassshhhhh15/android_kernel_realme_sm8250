// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "powerkey_monitor: " fmt

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sm8250_oplus_ofp.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "powerkey_monitor.h"
#include "theia_kevent_kernel.h"
#include "theia_trace.h"

#define PROC_PWK_MONITOR_PARAM	"pwkMonitorParam"
#define PROC_PWK_REPORT		"theiaPwkReport"
#define SUSPEND_TIMEOUT_KW1	"devname"
#define SUSPEND_TIMEOUT_KW2	"duration"

#define THEIA_MIN_TIMEOUT_MS	1000U
#define THEIA_MAX_TIMEOUT_MS	300000U

static char *flow_buf;
static char *flow_buf_curr;
static int flow_index;
static int stage_index;
static int stage_start;

static bool timer_started;
static bool irq_started;
static bool slow_flag;
static int systemserver_pid = -1;
static bool g_system_boot_completed;
static bool g_theia_lcdinfo_handler_debug;

static DEFINE_SPINLOCK(record_stage_spinlock);

static struct proc_dir_entry *pwk_param_entry;
static struct proc_dir_entry *pwk_report_entry;
static bool ofp_notif_registered;

static const char *const recovery_panic_stages[] = {
	"POWERKEY_START_BL",
	"POWERKEY_START_BR",
};

bool theia_lcdinfo_handler_debug_skip(void)
{
	return READ_ONCE(g_theia_lcdinfo_handler_debug);
}

int get_systemserver_pid(void)
{
	return READ_ONCE(systemserver_pid);
}

s64 get_timestamp_ms(void)
{
	struct timespec64 now;

	ktime_get_real_ts64(&now);
	return timespec64_to_ns(&now) / NSEC_PER_MSEC;
}

void set_timer_started(bool enable)
{
	unsigned long flags;

	spin_lock_irqsave(&record_stage_spinlock, flags);
	timer_started = enable;
	spin_unlock_irqrestore(&record_stage_spinlock, flags);
}

bool is_slowkernel_skip(void)
{
	unsigned long flags;
	bool skip;

	spin_lock_irqsave(&record_stage_spinlock, flags);
	skip = slow_flag;
	spin_unlock_irqrestore(&record_stage_spinlock, flags);
	return skip;
}

void set_pwk_flag(bool enable)
{
	unsigned long flags;

	spin_lock_irqsave(&record_stage_spinlock, flags);
	slow_flag = false;
	irq_started = enable;
	spin_unlock_irqrestore(&record_stage_spinlock, flags);
}
EXPORT_SYMBOL_GPL(set_pwk_flag);

bool is_system_boot_completed(void)
{
	return READ_ONCE(g_system_boot_completed);
}

static int theia_ofp_notifier_cb(struct notifier_block *nb,
				 unsigned long event, void *data)
{
	switch (event) {
	case SM8250_OFP_SCR_OFF:
		WRITE_ONCE(g_black_data.blank, THEIA_PANEL_BLANK_VALUE);
		WRITE_ONCE(g_bright_data.blank, THEIA_PANEL_BLANK_VALUE);
		theia_bright_lcdinfo_handler(0);
		break;
	case SM8250_OFP_SCR_ON:
		WRITE_ONCE(g_black_data.blank, THEIA_PANEL_UNBLANK_VALUE);
		WRITE_ONCE(g_bright_data.blank, THEIA_PANEL_UNBLANK_VALUE);
		theia_black_lcdinfo_handler(1);
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block theia_ofp_nb = {
	.notifier_call = theia_ofp_notifier_cb,
};

static ssize_t powerkey_monitor_param_proc_read(struct file *file,
						char __user *buf,
						size_t count, loff_t *off)
{
	char page[256];
	int len;

	len = scnprintf(page, sizeof(page),
			"status=%d timeout_ms=%u is_panic=%d get_log=%d systemserver_pid=%d boot_completed=%d lcdinfo_debug=%d\n",
			READ_ONCE(g_black_data.status),
			READ_ONCE(g_black_data.timeout_ms),
			READ_ONCE(g_black_data.is_panic),
			READ_ONCE(g_black_data.get_log),
			READ_ONCE(systemserver_pid),
			READ_ONCE(g_system_boot_completed),
			READ_ONCE(g_theia_lcdinfo_handler_debug));

	return simple_read_from_buffer(buf, count, off, page, len);
}

typedef bool (*param_handler_t)(const char *value);

static bool handle_state_param(const char *value)
{
	int state;

	if (kstrtoint(value, 10, &state))
		return false;

	WRITE_ONCE(g_black_data.status, state);
	WRITE_ONCE(g_bright_data.status, state);
	return true;
}

static bool handle_timeout_param(const char *value)
{
	unsigned int timeout;

	if (kstrtouint(value, 10, &timeout))
		return false;

	if (timeout < THEIA_MIN_TIMEOUT_MS || timeout > THEIA_MAX_TIMEOUT_MS)
		return false;

	WRITE_ONCE(g_black_data.timeout_ms, timeout);
	WRITE_ONCE(g_bright_data.timeout_ms, timeout);
	return true;
}

static bool handle_log_param(const char *value)
{
	int get_log;

	if (kstrtoint(value, 10, &get_log))
		return false;

	WRITE_ONCE(g_black_data.get_log, get_log);
	WRITE_ONCE(g_bright_data.get_log, get_log);
	return true;
}

static bool handle_panic_param(const char *value)
{
	int is_panic;

	if (kstrtoint(value, 10, &is_panic))
		return false;

	WRITE_ONCE(g_black_data.is_panic, !!is_panic);
	WRITE_ONCE(g_bright_data.is_panic, !!is_panic);
	return true;
}

static bool handle_systemserver_pid_param(const char *value)
{
	int s_pid;

	if (kstrtoint(value, 10, &s_pid))
		return false;

	WRITE_ONCE(systemserver_pid, s_pid);
	return true;
}

static bool handle_boot_completed_param(const char *value)
{
	bool completed;

	if (kstrtobool(value, &completed))
		return false;

	timer_delete(&g_bright_data.timer);
	timer_delete(&g_black_data.timer);
	timer_delete(&g_recovery_data.timer);
	WRITE_ONCE(g_system_boot_completed, completed);
	return true;
}

static bool handle_lcdinfo_debug_param(const char *value)
{
	bool debug;

	if (kstrtobool(value, &debug))
		return false;

	WRITE_ONCE(g_theia_lcdinfo_handler_debug, debug);
	return true;
}

struct param_entry {
	const char *key;
	param_handler_t handler;
};

static const struct param_entry param_table[] = {
	{ "state", handle_state_param },
	{ "timeout", handle_timeout_param },
	{ "log", handle_log_param },
	{ "panic", handle_panic_param },
	{ "systemserver_pid", handle_systemserver_pid_param },
	{ "boot-completed", handle_boot_completed_param },
	{ "lcdinfo_debug", handle_lcdinfo_debug_param },
};

static bool handle_param_setup(const char *key, const char *value)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(param_table); i++) {
		if (!strcmp(key, param_table[i].key))
			return param_table[i].handler(value);
	}
	return false;
}

static ssize_t powerkey_monitor_param_proc_write(struct file *file,
						 const char __user *buf,
						 size_t count, loff_t *off)
{
	char buffer[256];
	char *cursor;
	char *param;
	size_t copy_len;

	copy_len = min_t(size_t, count, sizeof(buffer) - 1);
	if (copy_from_user(buffer, buf, copy_len))
		return -EFAULT;
	buffer[copy_len] = '\0';
	cursor = buffer;

	while ((param = strsep(&cursor, ";")) != NULL) {
		char key[64];
		char value[64];
		int ret;

		ret = sscanf(param, "%63s %63s", key, value);
		if (ret == 2) {
			if (!handle_param_setup(key, value))
				pr_debug("unsupported param %s=%s\n",
					 key, value);
		} else if (ret == 1) {
			if (strstr(key, SUSPEND_TIMEOUT_KW1) &&
			    strstr(key, SUSPEND_TIMEOUT_KW2)) {
				trace_black_screen_monitor(
					get_timestamp_ms(), SYSTEM_ID,
					PWKKEY_DCS_TAG, PWKKEY_DCS_EVENTID,
					PWKKEY_BLACK_SCREEN_DCS_LOGTYPE,
					g_black_data.error_id,
					g_black_data.error_count,
					get_systemserver_pid(), key);
			}
		}
	}

	return count;
}

static const struct proc_ops powerkey_monitor_param_proc_fops = {
	.proc_read	= powerkey_monitor_param_proc_read,
	.proc_write	= powerkey_monitor_param_proc_write,
	.proc_lseek	= default_llseek,
};

ssize_t get_last_pwkey_stage(char *buf, size_t size)
{
	unsigned long flags;
	ssize_t len = 0;

	if (!buf || !size)
		return 0;

	buf[0] = '\0';
	spin_lock_irqsave(&record_stage_spinlock, flags);
	if (flow_buf && stage_start != flow_index) {
		int last_idx = (flow_index == 0) ?
			(THEIA_FLOW_SIZE - 1) : (flow_index - 1);
		const char *src = flow_buf + last_idx * THEIA_STAGE_BRIEF_SIZE;

		len = strscpy(buf, src, size);
		if (len < 0)
			len = size - 1;
	}
	spin_unlock_irqrestore(&record_stage_spinlock, flags);
	return len;
}

static ssize_t get_recovery_pwkey_stage(char *buf, size_t size)
{
	unsigned long flags;
	ssize_t len = 0;

	if (!buf || !size)
		return 0;

	buf[0] = '\0';
	spin_lock_irqsave(&record_stage_spinlock, flags);
	if (flow_buf && stage_start != flow_index) {
		int idx = (flow_index < 2) ?
			(THEIA_FLOW_SIZE + flow_index - 2) : (flow_index - 2);
		const char *src = flow_buf + idx * THEIA_STAGE_BRIEF_SIZE;

		len = strscpy(buf, src, size);
		if (len < 0)
			len = size - 1;
	}
	spin_unlock_irqrestore(&record_stage_spinlock, flags);
	return len;
}

ssize_t get_pwkey_stages(char *buf, size_t size)
{
	unsigned long flags;
	int start_idx, end_idx;
	ssize_t pos = 0;

	if (!buf || !size)
		return 0;

	buf[0] = '\0';
	spin_lock_irqsave(&record_stage_spinlock, flags);
	if (!flow_buf) {
		spin_unlock_irqrestore(&record_stage_spinlock, flags);
		return 0;
	}

	start_idx = stage_start;
	end_idx = flow_index;
	while (start_idx != end_idx && pos < (ssize_t)size - 1) {
		const char *src = flow_buf + start_idx * THEIA_STAGE_BRIEF_SIZE;

		pos += scnprintf(buf + pos, size - pos, "%s,", src);
		start_idx++;
		if (start_idx >= THEIA_FLOW_SIZE)
			start_idx = 0;
	}
	spin_unlock_irqrestore(&record_stage_spinlock, flags);

	return pos;
}

static ssize_t theia_powerkey_report_proc_read(struct file *file,
					       char __user *buf,
					       size_t count, loff_t *off)
{
	char stages[THEIA_STAGE_TOTAL_SIZE];
	ssize_t len;

	len = get_pwkey_stages(stages, sizeof(stages));
	return simple_read_from_buffer(buf, count, off, stages, len);
}

void record_stage(const char *buf)
{
	unsigned long flags;

	if (!buf)
		return;

	spin_lock_irqsave(&record_stage_spinlock, flags);
	if (!flow_buf) {
		spin_unlock_irqrestore(&record_stage_spinlock, flags);
		return;
	}

	if (!timer_started) {
		if (irq_started &&
		    (!strcmp(buf, "POWERKEY_InputReaderProcessKey") ||
		     !strcmp(buf, "POWERKEY_interceptKeyBeforeQueueing"))) {
			irq_started = false;
			slow_flag = true;
		}
		spin_unlock_irqrestore(&record_stage_spinlock, flags);
		return;
	}

	if (stage_index >= (THEIA_FLOW_SIZE - 1)) {
		spin_unlock_irqrestore(&record_stage_spinlock, flags);
		return;
	}

	strscpy(flow_buf_curr, buf, THEIA_STAGE_BRIEF_SIZE);
	flow_index++;
	stage_index++;
	if (flow_index >= THEIA_FLOW_SIZE)
		flow_index = 0;
	flow_buf_curr = flow_buf + flow_index * THEIA_STAGE_BRIEF_SIZE;
	spin_unlock_irqrestore(&record_stage_spinlock, flags);
}

static ssize_t theia_powerkey_report_proc_write(struct file *file,
						const char __user *buf,
						size_t count, loff_t *off)
{
	char buffer[THEIA_STAGE_BRIEF_SIZE];
	int status = READ_ONCE(g_black_data.status);
	size_t copy_len;

	if (status == BLACK_STATUS_INIT || status == BLACK_STATUS_INIT_FAIL)
		return count;

	copy_len = min_t(size_t, count, sizeof(buffer) - 1);
	if (copy_from_user(buffer, buf, copy_len))
		return -EFAULT;
	buffer[copy_len] = '\0';

	record_stage(buffer);
	return count;
}

static const struct proc_ops theia_powerkey_report_proc_fops = {
	.proc_read	= theia_powerkey_report_proc_read,
	.proc_write	= theia_powerkey_report_proc_write,
	.proc_lseek	= default_llseek,
};

void theia_pwk_stage_start(const char *reason)
{
	unsigned long flags;

	spin_lock_irqsave(&record_stage_spinlock, flags);
	stage_start = flow_index;
	stage_index = 0;
	timer_started = true;
	spin_unlock_irqrestore(&record_stage_spinlock, flags);

	record_stage(reason);
}

void theia_pwk_stage_end(const char *reason)
{
	unsigned long flags;
	bool was_started;

	spin_lock_irqsave(&record_stage_spinlock, flags);
	was_started = timer_started;
	if (irq_started)
		irq_started = false;
	spin_unlock_irqrestore(&record_stage_spinlock, flags);

	if (was_started) {
		record_stage(reason);
		set_timer_started(false);
	}
}

void recovery_timer_func(struct timer_list *t)
{
	char stage[THEIA_STAGE_BRIEF_SIZE] = {};
	size_t i;

	get_recovery_pwkey_stage(stage, sizeof(stage));
	for (i = 0; i < ARRAY_SIZE(recovery_panic_stages); i++) {
		if (!strcmp(stage, recovery_panic_stages[i])) {
			pr_info("recovery notification: kernel stage=%s (report-only)\n",
				stage);
			theia_send_event_atomic(
				THEIA_RECOVER_EVENT_PWK_KERNEL_MONITOR, 0,
				stage);
			return;
		}
	}

	pr_info("recovery notification: system stage=%s (report-only)\n",
		stage);
	theia_send_event_atomic(THEIA_RECOVER_EVENT_PWK_SYSTEM_MONITOR, 0,
				stage);
}

static int __init powerkey_monitor_init(void)
{
	int ret;

	flow_buf = vzalloc(THEIA_STAGE_TOTAL_SIZE);
	if (!flow_buf)
		return -ENOMEM;
	flow_buf_curr = flow_buf;

	ret = theia_kevent_module_init();
	if (ret)
		goto err_free_buf;

	ret = theia_send_event_init();
	if (ret)
		goto err_exit_kevent;

	ret = black_screen_check_init();
	if (ret)
		goto err_exit_send;

	ret = bright_screen_check_init();
	if (ret)
		goto err_exit_black;

	pwk_param_entry = proc_create(PROC_PWK_MONITOR_PARAM, 0660, NULL,
				      &powerkey_monitor_param_proc_fops);
	if (!pwk_param_entry) {
		ret = -ENOMEM;
		goto err_exit_bright;
	}

	pwk_report_entry = proc_create(PROC_PWK_REPORT, 0660, NULL,
				       &theia_powerkey_report_proc_fops);
	if (!pwk_report_entry) {
		ret = -ENOMEM;
		goto err_rm_param;
	}

	ret = sm8250_ofp_register_client(&theia_ofp_nb);
	if (ret)
		pr_warn("sm8250_ofp_register_client failed: %d (continuing without OFP events)\n",
			ret);
	else
		ofp_notif_registered = true;

	pr_info("initialized (report-only default, OFP notifier=%d)\n",
		ofp_notif_registered);
	return 0;

err_rm_param:
	proc_remove(pwk_param_entry);
	pwk_param_entry = NULL;
err_exit_bright:
	bright_screen_exit();
err_exit_black:
	black_screen_exit();
err_exit_send:
	theia_send_event_exit();
err_exit_kevent:
	theia_kevent_module_exit();
err_free_buf:
	vfree(flow_buf);
	flow_buf = NULL;
	flow_buf_curr = NULL;
	return ret;
}

static void __exit powerkey_monitor_exit(void)
{
	if (ofp_notif_registered) {
		sm8250_ofp_unregister_client(&theia_ofp_nb);
		ofp_notif_registered = false;
	}

	proc_remove(pwk_report_entry);
	pwk_report_entry = NULL;
	proc_remove(pwk_param_entry);
	pwk_param_entry = NULL;

	bright_screen_exit();
	black_screen_exit();
	theia_send_event_exit();
	theia_kevent_module_exit();

	if (flow_buf) {
		vfree(flow_buf);
		flow_buf = NULL;
		flow_buf_curr = NULL;
	}
	pr_info("exit\n");
}

module_init(powerkey_monitor_init);
module_exit(powerkey_monitor_exit);

MODULE_DESCRIPTION("OPLUS Theia powerkey and screen monitor");
MODULE_VERSION("2.0");
MODULE_LICENSE("GPL");
