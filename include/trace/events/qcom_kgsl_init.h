/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM qcom_kgsl_init

#if !defined(_TRACE_QCOM_KGSL_INIT_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_QCOM_KGSL_INIT_H

#include <linux/tracepoint.h>

TRACE_EVENT(kgsl_init_stage,
	TP_PROTO(const char *stage, int ret),
	TP_ARGS(stage, ret),
	TP_STRUCT__entry(
		__string(stage, stage)
		__field(int, ret)
	),
	TP_fast_assign(
		__assign_str(stage);
		__entry->ret = ret;
	),
	TP_printk("%s ret=%d", __get_str(stage), __entry->ret)
);

#endif

#include <trace/define_trace.h>
