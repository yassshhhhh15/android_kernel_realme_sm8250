// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "theia_black_screen: " fmt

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
#include "theia_trace.h"

#define BLACK_MAX_WRITE_NUMBER		50
#define BLACK_SLOW_STATUS_TIMEOUT_MS	20000
#define BLACK_ERROR_RECOVERY_MS		200000
#define PROC_BLACK_SWITCH		"blackSwitch"

static struct proc_dir_entry *black_switch_entry;

struct pwrkey_monitor_data g_black_data = {
	.is_panic = 0, /* report-only by default */
	.status = BLACK_STATUS_INIT,
	.blank = THEIA_PANEL_BLANK_VALUE,
	.timeout_ms = BLACK_SLOW_STATUS_TIMEOUT_MS,
	.get_log = 1,
	.error_count = 0,
};

static const char *const black_last_skip_block_stages[] = {
	"LIGHT_setScreenState_",
	"POWERKEY_interceptKeyBeforeQueueing",
};

static const char *const black_skip_stages[] = {
	"CANCELED_",
};

static int bl_start_check_systemid = -1;

int black_screen_timer_restart(void)
{
	int status = READ_ONCE(g_black_data.status);
	int blank = READ_ONCE(g_black_data.blank);

	if (status != BLACK_STATUS_CHECK_ENABLE &&
	    status != BLACK_STATUS_CHECK_DEBUG)
		return status;

	if (!is_system_boot_completed())
		return -1;

	if (blank == THEIA_PANEL_BLANK_VALUE && !READ_ONCE(error_flag)) {
		WRITE_ONCE(bl_start_check_systemid, get_systemserver_pid());
		mod_timer(&g_black_data.timer,
			  jiffies + msecs_to_jiffies(READ_ONCE(g_black_data.timeout_ms)));
		timer_delete(&g_bright_data.timer);
		pr_debug("BL check start timeout=%u\n",
			 READ_ONCE(g_black_data.timeout_ms));
		theia_pwk_stage_start("POWERKEY_START_BL");
		return 0;
	}

	return blank;
}
EXPORT_SYMBOL_GPL(black_screen_timer_restart);

void send_black_screen_dcs_msg(void)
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
	trace_black_screen_monitor(get_timestamp_ms(), SYSTEM_ID,
				   PWKKEY_DCS_TAG, PWKKEY_DCS_EVENTID,
				   PWKKEY_BLACK_SCREEN_DCS_LOGTYPE,
				   g_black_data.error_id,
				   g_black_data.error_count,
				   get_systemserver_pid(), stages);
}

static void delete_timer_black(const char *reason, bool cancel)
{
	timer_delete(&g_bright_data.timer);
	timer_delete(&g_black_data.timer);

	if (cancel && g_black_data.error_count != 0) {
		g_black_data.error_count = 0;
		strscpy(g_black_data.error_id, "null",
			sizeof(g_black_data.error_id));
	}

	theia_pwk_stage_end(reason);
}

static int black_screen_cancel_proc_show(struct seq_file *seq_file, void *data)
{
	seq_printf(seq_file, "status=%d blank=%d error_count=%u\n",
		   READ_ONCE(g_black_data.status),
		   READ_ONCE(g_black_data.blank),
		   g_black_data.error_count);
	return 0;
}

static int black_screen_cancel_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, black_screen_cancel_proc_show, NULL);
}

static ssize_t black_screen_cancel_proc_write(struct file *file,
					      const char __user *buf,
					      size_t count, loff_t *off)
{
	char buffer[40];
	char cancel_str[64];
	int status = READ_ONCE(g_black_data.status);
	size_t copy_len;

	if (status == BLACK_STATUS_INIT || status == BLACK_STATUS_INIT_FAIL)
		return count;

	copy_len = min_t(size_t, count, sizeof(buffer) - 1);
	if (copy_from_user(buffer, buf, copy_len))
		return -EFAULT;
	buffer[copy_len] = '\0';

	scnprintf(cancel_str, sizeof(cancel_str), "CANCELED_BL_%s", buffer);
	delete_timer_black(cancel_str, true);
	return count;
}

static const struct proc_ops black_screen_cancel_proc_fops = {
	.proc_open	= black_screen_cancel_proc_open,
	.proc_read	= seq_read,
	.proc_write	= black_screen_cancel_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static bool is_black_last_stage_skip(void)
{
	char stage[THEIA_STAGE_BRIEF_SIZE] = {};
	size_t i;

	get_last_pwkey_stage(stage, sizeof(stage));
	for (i = 0; i < ARRAY_SIZE(black_last_skip_block_stages); i++) {
		if (strstr(stage, black_last_skip_block_stages[i]))
			return true;
	}
	return false;
}

static bool is_black_contain_skip_stage(void)
{
	char stages[THEIA_STAGE_TOTAL_SIZE] = {};
	size_t i;

	get_pwkey_stages(stages, sizeof(stages));
	for (i = 0; i < ARRAY_SIZE(black_skip_stages); i++) {
		if (strstr(stages, black_skip_stages[i]))
			return true;
	}
	return false;
}

static bool is_need_skip(void)
{
	if (theia_lcdinfo_handler_debug_skip())
		return false;

	if (is_black_last_stage_skip())
		return true;

	if (is_black_contain_skip_stage())
		return true;

	if (is_slowkernel_skip())
		return true;

	return false;
}

static void black_error_happen_work(struct work_struct *work)
{
	struct pwrkey_monitor_data *bla_data =
		container_of(work, struct pwrkey_monitor_data, error_happen_work);
	struct timespec64 ts;

	if (is_need_skip()) {
		WRITE_ONCE(error_flag, false);
		return;
	}

	if (bla_data->error_count == 0) {
		ktime_get_real_ts64(&ts);
		scnprintf(g_black_data.error_id, sizeof(g_black_data.error_id),
			  "%d.%lld.%ld", get_systemserver_pid(),
			  (long long)ts.tv_sec, ts.tv_nsec);
	}

	if (bla_data->error_count < BLACK_MAX_WRITE_NUMBER) {
		bla_data->error_count++;
		send_black_screen_dcs_msg();
	}

	if (READ_ONCE(bla_data->is_panic)) {
		mod_timer(&g_recovery_data.timer,
			  jiffies + msecs_to_jiffies(BLACK_ERROR_RECOVERY_MS));
		pr_info("armed recovery notification timer (report-only)\n");
	}

	pr_info("black screen timeout error_id=%s error_count=%u\n",
		bla_data->error_id, bla_data->error_count);

	set_timer_started(true);
	WRITE_ONCE(error_flag, false);
	delete_timer_black("BL_SCREEN_ERROR_HAPPEN", false);
}

static void black_timer_func(struct timer_list *t)
{
	struct pwrkey_monitor_data *p =
		timer_container_of(p, t, timer);

	set_timer_started(false);
	WRITE_ONCE(error_flag, true);

	if (READ_ONCE(bl_start_check_systemid) == get_systemserver_pid())
		schedule_work(&p->error_happen_work);
	else
		WRITE_ONCE(error_flag, false);
}

void theia_black_lcdinfo_handler(int brightness)
{
	if (brightness == 0 || theia_lcdinfo_handler_debug_skip())
		return;

	if (READ_ONCE(g_black_data.status) != BLACK_STATUS_CHECK_DEBUG) {
		delete_timer_black("FINISH_FB", true);
		timer_delete(&g_recovery_data.timer);
	}
}

int black_screen_check_init(void)
{
	WRITE_ONCE(g_black_data.status, BLACK_STATUS_INIT);
	strscpy(g_black_data.error_id, "null", sizeof(g_black_data.error_id));

	black_switch_entry = proc_create(PROC_BLACK_SWITCH, 0660, NULL,
					 &black_screen_cancel_proc_fops);
	if (!black_switch_entry) {
		pr_err("failed to create /proc/%s\n", PROC_BLACK_SWITCH);
		WRITE_ONCE(g_black_data.status, BLACK_STATUS_INIT_FAIL);
		return -ENOMEM;
	}

	INIT_WORK(&g_black_data.error_happen_work, black_error_happen_work);
	timer_setup(&g_black_data.timer, black_timer_func, TIMER_DEFERRABLE);
	WRITE_ONCE(g_black_data.status, BLACK_STATUS_CHECK_ENABLE);
	return 0;
}

void black_screen_exit(void)
{
	proc_remove(black_switch_entry);
	black_switch_entry = NULL;

	timer_delete_sync(&g_black_data.timer);
	cancel_work_sync(&g_black_data.error_happen_work);
	theia_pwk_stage_end("FINISH_DRIVER_EXIT");
}
