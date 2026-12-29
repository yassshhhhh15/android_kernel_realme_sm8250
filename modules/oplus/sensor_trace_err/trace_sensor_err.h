/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2024, OPLUS Mobile Comm Corp., Ltd.
 *
 * Trace event "sensor:sensor_err" matching oplusSensorErrToStatsd format.
 */

#if !defined(_TRACE_SENSOR_ERR_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_SENSOR_ERR_H

#include <linux/tracepoint.h>

#undef TRACE_SYSTEM
#define TRACE_SYSTEM sensor

TRACE_EVENT(sensor_err,
	TP_PROTO(const char *reverse_domain_name, long time_s, int app_id,
		 const char *log_tag, const char *event_id,
		 const char *log_type, const char *payload),

	TP_ARGS(reverse_domain_name, time_s, app_id, log_tag, event_id,
		log_type, payload),

	TP_STRUCT__entry(
		__string(reverse_domain_name, reverse_domain_name)
		__field(long, time_s)
		__field(int, app_id)
		__string(log_tag, log_tag)
		__string(event_id, event_id)
		__string(log_type, log_type)
		__string(payload, payload)
	),

	TP_fast_assign(
		__assign_str(reverse_domain_name);
		__entry->time_s = time_s;
		__entry->app_id = app_id;
		__assign_str(log_tag);
		__assign_str(event_id);
		__assign_str(log_type);
		__assign_str(payload);
	),

	TP_printk("reverse_domain_name:%s time_s:%ld app_id:%d log_tag:%s event_id:%s log_type:%s payload:%s",
		  __get_str(reverse_domain_name), __entry->time_s,
		  __entry->app_id, __get_str(log_tag), __get_str(event_id),
		  __get_str(log_type), __get_str(payload))
);

#endif /* _TRACE_SENSOR_ERR_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .

#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE trace_sensor_err

/* This part must be outside protection */
#include <trace/define_trace.h>
