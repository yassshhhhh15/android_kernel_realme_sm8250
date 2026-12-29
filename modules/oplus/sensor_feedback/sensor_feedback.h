/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */
#ifndef __SENSOR_FEEDBACK_H__
#define __SENSOR_FEEDBACK_H__

#include <linux/build_bug.h>
#include <linux/notifier.h>
#include <linux/proc_fs.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/wait.h>

#define THREAD_WAKEUP		0
#define THREAD_SLEEP		1

#define SUBSYS_COUNTS		3

#define SMEM_SENSOR_FEEDBACK	128

#define EVNET_DATA_LEN		3
#define EVNET_NUM_MAX		109

struct sensor_fb_conf {
	u16 event_id;
	const char *fb_field;
	const char *fb_event_id;
};

enum {
	REQ_SSR_HAL = 1,
	REQ_DEBUG_SLEEP_RATIO = 2,
	REQ_SSR_SLEEP_RATIO = 3,
	REQ_SSR_GLINK = 4,
};

/*
 * SM8250 SLPI sensor feedback event IDs (must match 4.19/T13.1 SLPI
 * firmware ABI; do not renumber to newer SoC layouts).
 */
enum sensor_fb_event_id {
	FD_HEAD_EVENT_ID = 0,
	/* 1~99 */
	PS_INIT_FAIL_ID = 1,
	PS_I2C_ERR_ID = 2,
	PS_ALLOC_FAIL_ID = 3,
	PS_ESD_REST_ID = 4,
	PS_NO_INTERRUPT_ID = 5,
	PS_FIRST_REPORT_DELAY_COUNT_ID = 6,
	PS_ORIGIN_DATA_TO_ZERO_ID = 7,
	PS_CALI_DATA_ID = 8,
	PS_OFFSET_DATA_ID = 9,
	PS_PD_DATA_ID = 10,
	PS_BOOT_PD_DATA_ID = 11,
	PS_DYNAMIC_CALI_ID = 12,
	PS_ZERO_CALI_ID = 13,

	/* 100~199 */
	ALS_INIT_FAIL_ID = 100,
	ALS_I2C_ERR_ID = 101,
	ALS_ALLOC_FAIL_ID = 102,
	ALS_ESD_REST_ID = 103,
	ALS_NO_INTERRUPT_ID = 104,
	ALS_FIRST_REPORT_DELAY_COUNT_ID = 105,
	ALS_ORIGIN_DATA_TO_ZERO_ID = 106,
	ALS_CALI_DATA_ID = 107,

	/* 200~299 */
	ACCEL_INIT_FAIL_ID = 200,
	ACCEL_I2C_ERR_ID = 201,
	ACCEL_ALLOC_FAIL_ID = 202,
	ACCEL_ESD_REST_ID = 203,
	ACCEL_NO_INTERRUPT_ID = 204,
	ACCEL_FIRST_REPORT_DELAY_COUNT_ID = 205,
	ACCEL_ORIGIN_DATA_TO_ZERO_ID = 206,
	ACCEL_CALI_DATA_ID = 207,
	ACCEL_DATA_BLOCK_ID = 208,
	ACCEL_SUB_DATA_BLOCK_ID = 209,
	ACCEL_DATA_FULL_RANGE_ID = 210,

	/* 300~399 */
	GYRO_INIT_FAIL_ID = 300,
	GYRO_I2C_ERR_ID = 301,
	GYRO_ALLOC_FAIL_ID = 302,
	GYRO_ESD_REST_ID = 303,
	GYRO_NO_INTERRUPT_ID = 304,
	GYRO_FIRST_REPORT_DELAY_COUNT_ID = 305,
	GYRO_ORIGIN_DATA_TO_ZERO_ID = 306,
	GYRO_CALI_DATA_ID = 307,
	GYRO_DATA_BLOCK_ID = 308,
	GYRO_SUB_DATA_BLOCK_ID = 358,

	/* 400~499 */
	MAG_INIT_FAIL_ID = 400,
	MAG_I2C_ERR_ID = 401,
	MAG_ALLOC_FAIL_ID = 402,
	MAG_ESD_REST_ID = 403,
	MAG_NO_INTERRUPT_ID = 404,
	MAG_FIRST_REPORT_DELAY_COUNT_ID = 405,
	MAG_ORIGIN_DATA_TO_ZERO_ID = 406,
	MAG_CALI_DATA_ID = 407,
	MAG_DATA_BLOCK_ID = 408,
	MAG_DATA_FULL_RANGE_ID = 409,

	/* 500~599 */
	SAR_INIT_FAIL_ID = 500,
	SAR_I2C_ERR_ID = 501,
	SAR_ALLOC_FAIL_ID = 502,
	SAR_ESD_REST_ID = 503,
	SAR_NO_INTERRUPT_ID = 504,
	SAR_FIRST_REPORT_DELAY_COUNT_ID = 505,
	SAR_ORIGIN_DATA_TO_ZERO_ID = 506,
	SAR_CALI_DATA_ID = 507,

	/* 600~699 */
	POWER_SENSOR_INFO_ID = 600,
	POWER_ACCEL_INFO_ID = 601,
	POWER_GYRO_INFO_ID = 602,
	POWER_MAG_INFO_ID = 603,
	POWER_PROXIMITY_INFO_ID = 604,
	POWER_LIGHT_INFO_ID = 605,
	POWER_WISE_LIGHT_INFO_ID = 606,
	POWER_WAKE_UP_RATE_ID = 607,
	POWER_ADSP_SLEEP_RATIO_ID = 608,

	/* 700~800 */
	DOUBLE_TAP_REPORTED_ID = 701,
	DOUBLE_TAP_PREVENTED_BY_NEAR_ID = 702,
	DOUBLE_TAP_PREVENTED_BY_ATTITUDE_ID = 703,
	DOUBLE_TAP_PREVENTED_BY_FREEFALL_Z_ID = 704,
	DOUBLE_TAP_PREVENTED_BY_FREEFALL_SLOPE_ID = 705,

	/* 900 */
	BAROMETER_I2C_ERR_ID = 900,

	/* 1000 */
	ALAILABLE_SENSOR_LIST_ID = 1000,

	/* 1100~1200 */
	HALL_STATUS_ID = 1100,
	HALL_TRIGGER_COUNT = 1101,

	/* 10000, sensor-hal */
	HAL_SENSOR_NOT_FOUND = 10000,
	HAL_QMI_ERROR = 10001,
	HAL_SENSOR_TIMESTAMP_ERROR = 10002,
};

struct subsystem_desc {
	u64 subsys_sleep_time_s;
	u64 subsys_sleep_time_p;
	u64 ap_sleep_time_s;
	u64 ap_sleep_time_p;
	u64 subsys_sleep_ratio;
	const char *subsys_name;
	int is_err;
};

struct fd_data {
	int data_x;
	int data_y;
	int data_z;
};

struct sns_fb_event {
	unsigned short event_id;
	unsigned int count;
	unsigned int name;
	union {
		int buff[EVNET_DATA_LEN];
		struct fd_data data;
	};
};

struct fb_event_smem {
	struct sns_fb_event event[EVNET_NUM_MAX];
};

static_assert(sizeof(struct fd_data) == 12);
static_assert(offsetof(struct sns_fb_event, count) == 4);
static_assert(offsetof(struct sns_fb_event, name) == 8);
static_assert(offsetof(struct sns_fb_event, buff) == 12);
static_assert(sizeof(struct sns_fb_event) == 24);
static_assert(sizeof(struct fb_event_smem) == 2616);

enum {
	WAKE_UP,
	NO_WAKEUP,
};

enum {
	SSC,
	APSS,
	ADSP,
	MDSP,
	CDSP,
};

struct delivery_type {
	const char *name;
	int type;
};

struct proc_type {
	const char *name;
	int type;
};

enum sensor_fb_req_bit {
	FB_REQ_SMEM_READ = 0,
	FB_REQ_SLEEP_RESUME = 1,
	FB_REQ_SLEEP_SUSPEND = 2,
	FB_REQ_TEST_NODE = 3,
};

struct sensor_fb_cxt {
	struct platform_device *sensor_fb_dev;
	spinlock_t rw_lock;
	wait_queue_head_t wq;
	struct notifier_block fb_notif;
	bool ofp_registered;
	struct subsystem_desc subsystem_desc[SUBSYS_COUNTS];
	struct task_struct *report_task;
	u16 adsp_event_counts;
	u16 test_event_counts;
	struct fb_event_smem fb_smem;
	u16 node_type;
	unsigned long pending_reqs;
	unsigned long wakeup_flag;
	u32 sensor_list[2];
	struct proc_dir_entry *proc_sns;
};

void send_uevent_to_fb(int monitor_info);

#endif /* __SENSOR_FEEDBACK_H__ */
