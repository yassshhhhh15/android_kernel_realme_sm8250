// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "theia_bright_screen: " fmt

#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "powerkey_monitor.h"
#include "theia_kevent_kernel.h"

#define CREATE_TRACE_POINTS
#include "theia_trace.h"

#define BRIGHT_MAX_WRITE_NUMBER		50
#define BRIGHT_SLOW_TIMEOUT_MS		20000
#define BRIGHT_ERROR_RECOVERY_MS	200000
#define PROC_BRIGHT_SWITCH		"brightSwitch"

static struct proc_dir_entry *bright_switch_entry;

struct pwrkey_monitor_data g_bright_data = {
	.is_panic = 0, /* report-only by default */
	.status = BRIGHT_STATUS_INIT,
	.blank = THEIA_PANEL_UNBLANK_VALUE,
	.timeout_ms = BRIGHT_SLOW_TIMEOUT_MS,
	.get_log = 1,
	.error_count = 0,
};

struct pwrkey_monitor_data g_recovery_data;

static const char *const bright_last_skip_block_stages[] = {
	"POWERKEY_interceptKeyBeforeQueueing",
};

static const char *const bright_skip_stages[] = {
	"POWER_wakeUpInternal",
	"POWERKEY_wakeUpFromPowerKey",
	"LIGHT_setScreenState_2_ON",
	"CANCELED_",
	"LIGHT_setScreenState_3_OFF",
	"LIGHT_setScreenState_4_OFF",
};

static int br_start_check_systemid = -1;
u64 mLastPwkTime;
u64 FrequencyInterval = 300000;
bool error_flag;

int bright_screen_timer_restart(void)
{
	int status = READ_ONCE(g_bright_data.status);
	int blank = READ_ONCE(g_bright_data.blank);

	if (status != BRIGHT_STATUS_CHECK_ENABLE &&
	    status != BRIGHT_STATUS_CHECK_DEBUG)
		return status;

	if (!is_system_boot_completed())
		return -1;

	if (blank == THEIA_PANEL_UNBLANK_VALUE && !READ_ONCE(error_flag)) {
		WRITE_ONCE(br_start_check_systemid, get_systemserver_pid());
		mod_timer(&g_bright_data.timer,
			  jiffies + msecs_to_jiffies(READ_ONCE(g_bright_data.timeout_ms)));
		timer_delete(&g_black_data.timer);
		pr_debug("BR check start timeout=%u\n",
			 READ_ONCE(g_bright_data.timeout_ms));
		theia_pwk_stage_start("POWERKEY_START_BR");
		return 0;
	}

	return blank;
}
EXPORT_SYMBOL_GPL(bright_screen_timer_restart);

static void send_bright_screen_dcs_msg(void)
{
	char stages[THEIA_STAGE_TOTAL_SIZE] = {};
	u64 ts = ktime_to_ms(ktime_get());

	if (mLastPwkTime > 0 && (ts - mLastPwkTime) < FrequencyInterval) {
		pr_debug("rate-limited, wait %llu ms\n",
			 (FrequencyInterval + mLastPwkTime - ts));
		return;
	}

	mLastPwkTime = ts;
	get_pwkey_stages(stages, sizeof(stages));
	trace_bright_screen_monitor(get_timestamp_ms(), SYSTEM_ID,
				    PWKKEY_DCS_TAG, PWKKEY_DCS_EVENTID,
				    PWKKEY_BRIGHT_SCREEN_DCS_LOGTYPE,
				    g_bright_data.error_id,
				    g_bright_data.error_count,
				    get_systemserver_pid(), stages);
}

static void delete_timer_bright(const char *reason, bool cancel)
{
	timer_delete(&g_bright_data.timer);
	timer_delete(&g_black_data.timer);

	if (cancel && g_bright_data.error_count != 0) {
		g_bright_data.error_count = 0;
		strscpy(g_bright_data.error_id, "null",
			sizeof(g_bright_data.error_id));
	}

	theia_pwk_stage_end(reason);
}

static bool is_bright_last_stage_skip(void)
{
	char stage[THEIA_STAGE_BRIEF_SIZE] = {};
	size_t i;

	get_last_pwkey_stage(stage, sizeof(stage));
	for (i = 0; i < ARRAY_SIZE(bright_last_skip_block_stages); i++) {
		if (!strcmp(stage, bright_last_skip_block_stages[i]))
			return true;
	}
	return false;
}

static bool is_bright_contain_skip_stage(void)
{
	char stages[THEIA_STAGE_TOTAL_SIZE] = {};
	size_t i;

	get_pwkey_stages(stages, sizeof(stages));
	for (i = 0; i < ARRAY_SIZE(bright_skip_stages); i++) {
		if (strstr(stages, bright_skip_stages[i]))
			return true;
	}
	return false;
}

static bool is_need_skip(void)
{
	if (theia_lcdinfo_handler_debug_skip())
		return false;

	if (is_bright_last_stage_skip())
		return true;

	if (is_bright_contain_skip_stage())
		return true;

	if (is_slowkernel_skip())
		return true;

	return false;
}

static void bright_error_happen_work(struct work_struct *work)
{
	struct pwrkey_monitor_data *bri_data =
		container_of(work, struct pwrkey_monitor_data, error_happen_work);
	struct timespec64 ts;

	if (is_need_skip()) {
		WRITE_ONCE(error_flag, false);
		return;
	}

	if (bri_data->error_count == 0) {
		ktime_get_real_ts64(&ts);
		scnprintf(g_bright_data.error_id, sizeof(g_bright_data.error_id),
			  "%d.%lld.%ld", get_systemserver_pid(),
			  (long long)ts.tv_sec, ts.tv_nsec);
	}

	if (bri_data->error_count < BRIGHT_MAX_WRITE_NUMBER) {
		bri_data->error_count++;
		send_bright_screen_dcs_msg();
	}

	if (READ_ONCE(bri_data->is_panic)) {
		mod_timer(&g_recovery_data.timer,
			  jiffies + msecs_to_jiffies(BRIGHT_ERROR_RECOVERY_MS));
		pr_info("armed recovery notification timer (report-only)\n");
	}

	pr_info("bright screen timeout error_id=%s error_count=%u\n",
		bri_data->error_id, bri_data->error_count);

	set_timer_started(true);
	WRITE_ONCE(error_flag, false);
	delete_timer_bright("BR_SCREEN_ERROR_HAPPEN", false);
}

static void bright_timer_func(struct timer_list *t)
{
	struct pwrkey_monitor_data *p =
		timer_container_of(p, t, timer);

	set_timer_started(false);
	WRITE_ONCE(error_flag, true);

	if (READ_ONCE(br_start_check_systemid) == get_systemserver_pid())
		schedule_work(&p->error_happen_work);
	else
		WRITE_ONCE(error_flag, false);
}

void theia_bright_lcdinfo_handler(int brightness)
{
	if (brightness > 0 || theia_lcdinfo_handler_debug_skip())
		return;

	if (READ_ONCE(g_bright_data.status) != BRIGHT_STATUS_CHECK_DEBUG) {
		delete_timer_bright("FINISH_FB", true);
		timer_delete(&g_recovery_data.timer);
	}
}

static int bright_screen_cancel_proc_show(struct seq_file *seq_file, void *data)
{
	seq_printf(seq_file, "status=%d blank=%d error_count=%u\n",
		   READ_ONCE(g_bright_data.status),
		   READ_ONCE(g_bright_data.blank),
		   g_bright_data.error_count);
	return 0;
}

static int bright_screen_cancel_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, bright_screen_cancel_proc_show, NULL);
}

static ssize_t bright_screen_cancel_proc_write(struct file *file,
					       const char __user *buf,
					       size_t count, loff_t *off)
{
	char buffer[40];
	char cancel_str[64];
	int status = READ_ONCE(g_bright_data.status);
	size_t copy_len;

	if (status == BRIGHT_STATUS_INIT || status == BRIGHT_STATUS_INIT_FAIL)
		return count;

	copy_len = min_t(size_t, count, sizeof(buffer) - 1);
	if (copy_from_user(buffer, buf, copy_len))
		return -EFAULT;
	buffer[copy_len] = '\0';

	scnprintf(cancel_str, sizeof(cancel_str), "CANCELED_BR_%s", buffer);
	delete_timer_bright(cancel_str, true);
	return count;
}

static const struct proc_ops bright_screen_cancel_proc_fops = {
	.proc_open	= bright_screen_cancel_proc_open,
	.proc_read	= seq_read,
	.proc_write	= bright_screen_cancel_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int bright_screen_check_init(void)
{
	WRITE_ONCE(g_bright_data.status, BRIGHT_STATUS_INIT);
	strscpy(g_bright_data.error_id, "null", sizeof(g_bright_data.error_id));

	bright_switch_entry = proc_create(PROC_BRIGHT_SWITCH, 0660, NULL,
					  &bright_screen_cancel_proc_fops);
	if (!bright_switch_entry) {
		pr_err("failed to create /proc/%s\n", PROC_BRIGHT_SWITCH);
		WRITE_ONCE(g_bright_data.status, BRIGHT_STATUS_INIT_FAIL);
		return -ENOMEM;
	}

	INIT_WORK(&g_bright_data.error_happen_work, bright_error_happen_work);
	timer_setup(&g_bright_data.timer, bright_timer_func, TIMER_DEFERRABLE);
	timer_setup(&g_recovery_data.timer, recovery_timer_func,
		    TIMER_DEFERRABLE);
	WRITE_ONCE(g_bright_data.status, BRIGHT_STATUS_CHECK_ENABLE);
	return 0;
}

void bright_screen_exit(void)
{
	proc_remove(bright_switch_entry);
	bright_switch_entry = NULL;

	timer_delete_sync(&g_bright_data.timer);
	timer_delete_sync(&g_recovery_data.timer);
	cancel_work_sync(&g_bright_data.error_happen_work);
	theia_pwk_stage_end("FINISH_DRIVER_EXIT");
}
