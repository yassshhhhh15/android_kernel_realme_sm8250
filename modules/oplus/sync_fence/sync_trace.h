/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_INCLUDE_PATH .
#define TRACE_INCLUDE_FILE sync_trace
#define TRACE_SYSTEM oplus_sync_trace

#if !defined(_TRACE_OPLUS_SYNC_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_OPLUS_SYNC_H

#include "sync_debug.h"
#include <linux/tracepoint.h>

TRACE_EVENT(oplus_sync_timeline,
	TP_PROTO(struct sync_timeline *timeline),

	TP_ARGS(timeline),

	TP_STRUCT__entry(
		__string(name, timeline->name)
		__field(u32, value)
	),

	TP_fast_assign(
		__assign_str(name);
		__entry->value = timeline->value;
	),

	TP_printk("name=%s value=%u", __get_str(name), __entry->value)
);

#endif /* !defined(_TRACE_OPLUS_SYNC_H) || defined(TRACE_HEADER_MULTI_READ) */

/* This part must be outside protection */
#include <trace/define_trace.h>
