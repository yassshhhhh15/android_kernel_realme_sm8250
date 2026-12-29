/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2024, OPLUS Mobile Comm Corp., Ltd.
 *
 * Sensor error trace API defining the "sensor:sensor_err" tracepoint
 * reporting interface matching oplusSensorErrToStatsd expectations.
 */

#ifndef __OPLUS_TRACE_SENSOR_ERR_H__
#define __OPLUS_TRACE_SENSOR_ERR_H__

#include <linux/types.h>

#ifndef SENSOR_DEVICE_TYPE
#define SENSOR_DEVICE_TYPE	"10002"
#endif
#ifndef SENSOR_POWER_TYPE
#define SENSOR_POWER_TYPE	"10003"
#endif
#ifndef SENSOR_STABILITY_TYPE
#define SENSOR_STABILITY_TYPE	"10004"
#endif
#ifndef SENSOR_PFMC_TYPE
#define SENSOR_PFMC_TYPE	"10005"
#endif
#ifndef SENSOR_MEMORY_TYPE
#define SENSOR_MEMORY_TYPE	"10006"
#endif

#define SENSOR_ERR_APP_ID	20120
#define SENSOR_ERR_LOG_TAG	"PSW_BSP_SENSOR"

/**
 * oplus_trace_sensor_err_report - Report a sensor error via tracepoint
 * @event_id: SM8250 sensor feedback event ID for allow-list filtering
 * @fb_event_id: Feedback event type string (must be non-NULL)
 * @fb_field: Feedback field / log type string (must be non-NULL)
 * @payload: Optional payload string (empty string if NULL)
 *
 * Emits the "sensor:sensor_err" tracepoint when @event_id is present in
 * the allowed SM8250 sensor feedback event ID list.
 *
 * Return: 0 on success (including filtered events), -EINVAL if required
 * strings are NULL.
 */
int oplus_trace_sensor_err_report(u16 event_id, const char *fb_event_id,
				  const char *fb_field, const char *payload);

#endif /* __OPLUS_TRACE_SENSOR_ERR_H__ */
