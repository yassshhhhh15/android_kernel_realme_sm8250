// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2030 Oplus. All rights reserved.
 * Description: combination key monitor (volup + pwrkey) without raw block I/O.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/atomic.h>
#include <linux/input.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/printk.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <soc/oplus/dfr/keyevent_handler.h>
#include <soc/oplus/dfr/theia_bright_black_check.h>
#include <soc/oplus/dfr/theia_send_event.h>

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_FEEDBACK)
#include <soc/oplus/dft/kernel_fb.h>
#endif

#define CREATE_TRACE_POINTS
#include "combkey_trace.h"

#define KEY_DOWN_VALUE			1
#define KEY_UP_VALUE			0

#define CHECK_COMBKEY_LONG_PRESS_MS	6000
#define CHECK_PWRKEY_LONG_PRESS_MS	8000
#define CLEAR_COMBKEY_LONG_PRESS_FLAG_MS 1000

#define SYSTEM_ID			20120
#define COMBKEY_DCS_TAG			"CriticalLog"
#define COMBKEY_DCS_EVENTID		"Theia"
#define PWRKEY_LONG_PRESS		"TheiaPwkLongPress"
#define COMBKEY_LONG_PRESS		"TheiaCombkeyLongPress"
#define BUTTON_DEBOUNCE_TYPE		"10001"

struct key_press_time_data {
	u64 curr_down_time;
	u64 curr_up_time;
	u64 key_handle_interval;
};

static struct delayed_work g_check_combkey_long_press_work;
static struct delayed_work g_check_pwrkey_long_press_work;
static struct delayed_work g_clear_combkey_long_press_flag_work;

static DEFINE_SPINLOCK(g_key_state_lock);
static atomic_t g_combkey_long_press_flag = ATOMIC_INIT(0);
static bool is_pwrkey_down;
static bool is_volumup_down;
static bool is_volumup_pwrkey_down;
static struct key_press_time_data g_pwr_tm_data;
static struct key_press_time_data g_volup_tm_data;
static u64 pwrkey_press_count;
static u64 volup_press_count;

static const unsigned int combkey_monitor_events[] = {
	KEY_POWER,
	KEY_VOLUMEUP,
	KEY_VOLUMEDOWN,
	BTN_TRIGGER_HAPPY32,
};

static s64 get_timestamp_ms(void)
{
	struct timespec64 now;

	ktime_get_real_ts64(&now);
	return timespec64_to_ns(&now) / NSEC_PER_MSEC;
}

static void combkey_long_press_callback(struct work_struct *work)
{
	pr_info("volup+pwrkey long press detected (in-memory only)\n");
	atomic_set(&g_combkey_long_press_flag, 1);
	theia_send_event(THEIA_EVENT_KPDPWR_RESIN_BARK,
			 THEIA_LOGINFO_KERNEL_LOG | THEIA_LOGINFO_ANDROID_LOG,
			 0, "kpdpwr_resin_bark happen");
	trace_combkey_monitor(get_timestamp_ms(), SYSTEM_ID, COMBKEY_DCS_TAG,
			      COMBKEY_DCS_EVENTID, COMBKEY_LONG_PRESS);
}

static void clear_combkey_long_press_flag_callback(struct work_struct *work)
{
	if (atomic_xchg(&g_combkey_long_press_flag, 0))
		pr_debug("cleared in-memory combkey long press flag\n");
}

static void pwrkey_long_press_callback(struct work_struct *work)
{
	pr_info("pwrkey long press detected\n");
	trace_combkey_monitor(get_timestamp_ms(), SYSTEM_ID, COMBKEY_DCS_TAG,
			      COMBKEY_DCS_EVENTID, PWRKEY_LONG_PRESS);
}

static void report_key_feedback(const char *field, u64 count,
				const struct key_press_time_data *tm)
{
#if IS_ENABLED(CONFIG_OPLUS_FEATURE_FEEDBACK)
	char payload[256];

	scnprintf(payload, sizeof(payload),
		  "NULL$$EventField@@%s$$FieldData@@cnt%llu$$detailData@@up_%llu,down_%llu,interval_%llu",
		  field, count, tm->curr_up_time, tm->curr_down_time,
		  tm->key_handle_interval);
	oplus_kevent_fb(FB_TRI_STATE_KEY, BUTTON_DEBOUNCE_TYPE,
			(unsigned char *)payload);
#endif
}

static int combkey_monitor_notifier_call(struct notifier_block *nb,
					 unsigned long type, void *data)
{
	struct keyevent_notifier_param *param = data;
	struct key_press_time_data tm_snap = {};
	bool pwr_pressed_event = false;
	bool report_pwr = false;
	bool report_volup = false;
	bool sched_comb = false;
	bool cancel_comb = false;
	bool sched_pwr = false;
	bool cancel_pwr = false;
	u64 count_snap = 0;
	unsigned long flags;
	u64 now_ms;

	if (!param)
		return NOTIFY_DONE;

	now_ms = ktime_to_ms(ktime_get());
	pr_debug("event_code=%u value=%d\n", param->keycode, param->down);

	spin_lock_irqsave(&g_key_state_lock, flags);
	if (param->keycode == KEY_POWER) {
		if (param->down == KEY_DOWN_VALUE) {
			is_pwrkey_down = true;
			g_pwr_tm_data.curr_down_time = now_ms;
			pwr_pressed_event = true;
		} else if (param->down == KEY_UP_VALUE) {
			is_pwrkey_down = false;
			g_pwr_tm_data.curr_up_time = now_ms;
			g_pwr_tm_data.key_handle_interval =
				g_pwr_tm_data.curr_down_time ?
				(now_ms - g_pwr_tm_data.curr_down_time) : 0;
			pwrkey_press_count++;
			tm_snap = g_pwr_tm_data;
			count_snap = pwrkey_press_count;
			report_pwr = true;
		}
	} else if (param->keycode == KEY_VOLUMEUP) {
		if (param->down == KEY_DOWN_VALUE) {
			is_volumup_down = true;
			g_volup_tm_data.curr_down_time = now_ms;
		} else if (param->down == KEY_UP_VALUE) {
			is_volumup_down = false;
			g_volup_tm_data.curr_up_time = now_ms;
			g_volup_tm_data.key_handle_interval =
				g_volup_tm_data.curr_down_time ?
				(now_ms - g_volup_tm_data.curr_down_time) : 0;
			volup_press_count++;
			tm_snap = g_volup_tm_data;
			count_snap = volup_press_count;
			report_volup = true;
		}
	}

	if (is_pwrkey_down && is_volumup_down) {
		if (!is_volumup_pwrkey_down) {
			is_volumup_pwrkey_down = true;
			sched_comb = true;
		}
	} else if (is_volumup_pwrkey_down) {
		is_volumup_pwrkey_down = false;
		cancel_comb = true;
	}

	if (is_pwrkey_down && !is_volumup_down)
		sched_pwr = true;
	else
		cancel_pwr = true;
	spin_unlock_irqrestore(&g_key_state_lock, flags);

	if (pwr_pressed_event) {
		set_pwk_flag(true);
		black_screen_timer_restart();
		bright_screen_timer_restart();
	}

	if (report_pwr) {
		pr_debug("pwrkey released up=%llu down=%llu interval=%llu\n",
			 tm_snap.curr_up_time, tm_snap.curr_down_time,
			 tm_snap.key_handle_interval);
		report_key_feedback("pwrkey", count_snap, &tm_snap);
	} else if (report_volup) {
		pr_debug("volup released up=%llu down=%llu interval=%llu\n",
			 tm_snap.curr_up_time, tm_snap.curr_down_time,
			 tm_snap.key_handle_interval);
		report_key_feedback("volumeupkey", count_snap, &tm_snap);
	}

	if (sched_comb)
		schedule_delayed_work(&g_check_combkey_long_press_work,
				      msecs_to_jiffies(CHECK_COMBKEY_LONG_PRESS_MS));
	else if (cancel_comb)
		cancel_delayed_work(&g_check_combkey_long_press_work);

	if (sched_pwr) {
		schedule_delayed_work(&g_check_pwrkey_long_press_work,
				      msecs_to_jiffies(CHECK_PWRKEY_LONG_PRESS_MS));
	} else if (cancel_pwr) {
		if (atomic_read(&g_combkey_long_press_flag))
			schedule_delayed_work(&g_clear_combkey_long_press_flag_work,
					      msecs_to_jiffies(CLEAR_COMBKEY_LONG_PRESS_FLAG_MS));
		cancel_delayed_work(&g_check_pwrkey_long_press_work);
	}

	return NOTIFY_DONE;
}

static struct notifier_block combkey_monitor_notifier = {
	.notifier_call = combkey_monitor_notifier_call,
	.priority = 128,
};

static int __init combkey_monitor_init(void)
{
	int ret;

	INIT_DELAYED_WORK(&g_check_combkey_long_press_work,
			  combkey_long_press_callback);
	INIT_DELAYED_WORK(&g_check_pwrkey_long_press_work,
			  pwrkey_long_press_callback);
	INIT_DELAYED_WORK(&g_clear_combkey_long_press_flag_work,
			  clear_combkey_long_press_flag_callback);

	ret = keyevent_register_notifier(&combkey_monitor_notifier,
					 combkey_monitor_events,
					 ARRAY_SIZE(combkey_monitor_events));
	if (ret) {
		pr_err("keyevent_register_notifier failed: %d\n", ret);
		return ret;
	}

	pr_info("initialized (in-memory flag only, no raw partition writes)\n");
	return 0;
}

static void __exit combkey_monitor_exit(void)
{
	keyevent_unregister_notifier(&combkey_monitor_notifier,
				     combkey_monitor_events,
				     ARRAY_SIZE(combkey_monitor_events));
	cancel_delayed_work_sync(&g_check_combkey_long_press_work);
	cancel_delayed_work_sync(&g_check_pwrkey_long_press_work);
	cancel_delayed_work_sync(&g_clear_combkey_long_press_flag_work);
	pr_info("exit\n");
}

module_init(combkey_monitor_init);
module_exit(combkey_monitor_exit);

MODULE_DESCRIPTION("OPLUS combination key monitor");
MODULE_VERSION("1.0");
MODULE_LICENSE("GPL");
