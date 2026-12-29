// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2024, OPLUS Mobile Comm Corp., Ltd.
 *
 * Sensor error trace support module exposing the "sensor:sensor_err"
 * tracepoint and oplus_trace_sensor_err_report() helper using the
 * SM8250 SLPI sensor feedback event ID ABI from sensor_feedback.h.
 */

#define pr_fmt(fmt) "<sensor_err_trace> " fmt

#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/timekeeping.h>
#include <linux/types.h>

#include "sensor_feedback.h"
#include "oplus_trace_sensor_err.h"

#define CREATE_TRACE_POINTS
#include "trace_sensor_err.h"

EXPORT_TRACEPOINT_SYMBOL_GPL(sensor_err);

static const u16 error_list[] = {
	FD_HEAD_EVENT_ID,
	PS_INIT_FAIL_ID,
	PS_I2C_ERR_ID,
	PS_ALLOC_FAIL_ID,
	PS_ESD_REST_ID,
	PS_NO_INTERRUPT_ID,
	PS_FIRST_REPORT_DELAY_COUNT_ID,
	PS_ORIGIN_DATA_TO_ZERO_ID,
	PS_CALI_DATA_ID,
	PS_OFFSET_DATA_ID,
	PS_PD_DATA_ID,
	PS_BOOT_PD_DATA_ID,
	PS_DYNAMIC_CALI_ID,
	PS_ZERO_CALI_ID,
	ALS_INIT_FAIL_ID,
	ALS_I2C_ERR_ID,
	ALS_ALLOC_FAIL_ID,
	ALS_ESD_REST_ID,
	ALS_NO_INTERRUPT_ID,
	ALS_FIRST_REPORT_DELAY_COUNT_ID,
	ALS_ORIGIN_DATA_TO_ZERO_ID,
	ALS_CALI_DATA_ID,
	ACCEL_INIT_FAIL_ID,
	ACCEL_I2C_ERR_ID,
	ACCEL_ALLOC_FAIL_ID,
	ACCEL_ESD_REST_ID,
	ACCEL_NO_INTERRUPT_ID,
	ACCEL_FIRST_REPORT_DELAY_COUNT_ID,
	ACCEL_ORIGIN_DATA_TO_ZERO_ID,
	ACCEL_CALI_DATA_ID,
	ACCEL_DATA_BLOCK_ID,
	ACCEL_SUB_DATA_BLOCK_ID,
	ACCEL_DATA_FULL_RANGE_ID,
	GYRO_INIT_FAIL_ID,
	GYRO_I2C_ERR_ID,
	GYRO_ALLOC_FAIL_ID,
	GYRO_ESD_REST_ID,
	GYRO_NO_INTERRUPT_ID,
	GYRO_FIRST_REPORT_DELAY_COUNT_ID,
	GYRO_ORIGIN_DATA_TO_ZERO_ID,
	GYRO_CALI_DATA_ID,
	GYRO_DATA_BLOCK_ID,
	GYRO_SUB_DATA_BLOCK_ID,
	MAG_INIT_FAIL_ID,
	MAG_I2C_ERR_ID,
	MAG_ALLOC_FAIL_ID,
	MAG_ESD_REST_ID,
	MAG_NO_INTERRUPT_ID,
	MAG_FIRST_REPORT_DELAY_COUNT_ID,
	MAG_ORIGIN_DATA_TO_ZERO_ID,
	MAG_CALI_DATA_ID,
	MAG_DATA_BLOCK_ID,
	MAG_DATA_FULL_RANGE_ID,
	SAR_INIT_FAIL_ID,
	SAR_I2C_ERR_ID,
	SAR_ALLOC_FAIL_ID,
	SAR_ESD_REST_ID,
	SAR_NO_INTERRUPT_ID,
	SAR_FIRST_REPORT_DELAY_COUNT_ID,
	SAR_ORIGIN_DATA_TO_ZERO_ID,
	SAR_CALI_DATA_ID,
	POWER_SENSOR_INFO_ID,
	POWER_ACCEL_INFO_ID,
	POWER_GYRO_INFO_ID,
	POWER_MAG_INFO_ID,
	POWER_PROXIMITY_INFO_ID,
	POWER_LIGHT_INFO_ID,
	POWER_WISE_LIGHT_INFO_ID,
	POWER_WAKE_UP_RATE_ID,
	POWER_ADSP_SLEEP_RATIO_ID,
	DOUBLE_TAP_REPORTED_ID,
	DOUBLE_TAP_PREVENTED_BY_NEAR_ID,
	DOUBLE_TAP_PREVENTED_BY_ATTITUDE_ID,
	DOUBLE_TAP_PREVENTED_BY_FREEFALL_Z_ID,
	DOUBLE_TAP_PREVENTED_BY_FREEFALL_SLOPE_ID,
	BAROMETER_I2C_ERR_ID,
	ALAILABLE_SENSOR_LIST_ID,
	HALL_STATUS_ID,
	HALL_TRIGGER_COUNT,
	HAL_SENSOR_NOT_FOUND,
	HAL_QMI_ERROR,
	HAL_SENSOR_TIMESTAMP_ERROR,
};

static long get_timestamp_ms(void)
{
	return (long)(ktime_get_real_ns() / NSEC_PER_MSEC);
}

int oplus_trace_sensor_err_report(u16 event_id, const char *fb_event_id,
				  const char *fb_field, const char *payload)
{
	size_t i;

	if (!fb_event_id || !fb_field)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(error_list); i++) {
		if (error_list[i] == event_id) {
			pr_debug("trace event_id=%u\n", event_id);
			trace_sensor_err("com.oplus.kernel", get_timestamp_ms(),
					 SENSOR_ERR_APP_ID, SENSOR_ERR_LOG_TAG,
					 fb_event_id, fb_field,
					 payload ? payload : "");
			break;
		}
	}

	return 0;
}
EXPORT_SYMBOL_GPL(oplus_trace_sensor_err_report);

static int __init oplus_trace_sensor_err_init(void)
{
	pr_info("sensor error trace initialized\n");
	return 0;
}

static void __exit oplus_trace_sensor_err_exit(void)
{
	pr_info("sensor error trace unloaded\n");
}

module_init(oplus_trace_sensor_err_init);
module_exit(oplus_trace_sensor_err_exit);

MODULE_AUTHOR("Tao.Wei");
MODULE_DESCRIPTION("Oplus sensor error trace support");
MODULE_LICENSE("GPL");
