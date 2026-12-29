/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#ifndef __POWERKEY_MONITOR_H_
#define __POWERKEY_MONITOR_H_

#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include <soc/oplus/dfr/theia_bright_black_check.h>
#include <soc/oplus/dfr/theia_send_event.h>

#define THEIA_PANEL_BLANK_VALUE		0
#define THEIA_PANEL_UNBLANK_VALUE	1

#define SYSTEM_ID			20120
#define PWKKEY_DCS_TAG			"CriticalLog"
#define PWKKEY_DCS_EVENTID		"Theia"
#define PWKKEY_BLACK_SCREEN_DCS_LOGTYPE	"black_screen_monitor"
#define PWKKEY_BRIGHT_SCREEN_DCS_LOGTYPE "bright_screen_monitor"

#define BRIGHT_STATUS_INIT		1
#define BRIGHT_STATUS_INIT_FAIL		2
#define BRIGHT_STATUS_INIT_SUCCESS	3
#define BRIGHT_STATUS_CHECK_ENABLE	4
#define BRIGHT_STATUS_CHECK_DISABLE	5
#define BRIGHT_STATUS_CHECK_DEBUG	6

#define BLACK_STATUS_INIT		1
#define BLACK_STATUS_INIT_FAIL		2
#define BLACK_STATUS_INIT_SUCCESS	3
#define BLACK_STATUS_CHECK_ENABLE	4
#define BLACK_STATUS_CHECK_DISABLE	5
#define BLACK_STATUS_CHECK_DEBUG	6

#define THEIA_STAGE_BRIEF_SIZE		64
#define THEIA_FLOW_SIZE			16
#define THEIA_STAGE_TOTAL_SIZE		(THEIA_STAGE_BRIEF_SIZE * THEIA_FLOW_SIZE)

struct pwrkey_monitor_data {
	int is_panic;
	int status;
	int blank;
	int get_log;
	unsigned int timeout_ms;
	unsigned int error_count;
	struct timer_list timer;
	struct work_struct error_happen_work;
	char error_id[64];
};

extern struct pwrkey_monitor_data g_bright_data;
extern struct pwrkey_monitor_data g_black_data;
extern struct pwrkey_monitor_data g_recovery_data;
extern bool error_flag;
extern u64 mLastPwkTime;
extern u64 FrequencyInterval;

int bright_screen_check_init(void);
void bright_screen_exit(void);
int black_screen_check_init(void);
void black_screen_exit(void);
void theia_pwk_stage_start(const char *reason);
void theia_pwk_stage_end(const char *reason);
void send_black_screen_dcs_msg(void);
ssize_t get_last_pwkey_stage(char *buf, size_t size);
ssize_t get_pwkey_stages(char *buf, size_t size);
void record_stage(const char *buf);
int get_systemserver_pid(void);
s64 get_timestamp_ms(void);
bool is_slowkernel_skip(void);
void set_timer_started(bool enable);
void recovery_timer_func(struct timer_list *t);
int theia_send_event_init(void);
void theia_send_event_exit(void);
bool is_system_boot_completed(void);
bool theia_lcdinfo_handler_debug_skip(void);
void theia_bright_lcdinfo_handler(int brightness);
void theia_black_lcdinfo_handler(int brightness);

#endif /* __POWERKEY_MONITOR_H_ */
