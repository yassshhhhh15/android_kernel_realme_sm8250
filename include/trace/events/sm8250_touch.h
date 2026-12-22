/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM sm8250_touch

#if !defined(_TRACE_SM8250_TOUCH_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_SM8250_TOUCH_H

#include <linux/tracepoint.h>

TRACE_EVENT(s3908_probe_stage,
	TP_PROTO(const char *stage, int ret, int irq, u8 command, u8 status,
		 u8 firmware_mode, u16 payload_length),
	TP_ARGS(stage, ret, irq, command, status, firmware_mode, payload_length),
	TP_STRUCT__entry(
		__string(stage, stage)
		__field(int, ret)
		__field(int, irq)
		__field(u8, command)
		__field(u8, status)
		__field(u8, firmware_mode)
		__field(u16, payload_length)
	),
	TP_fast_assign(
		__assign_str(stage);
		__entry->ret = ret;
		__entry->irq = irq;
		__entry->command = command;
		__entry->status = status;
		__entry->firmware_mode = firmware_mode;
		__entry->payload_length = payload_length;
	),
	TP_printk("%s ret=%d irq=%d cmd=%#x status=%#x fw_mode=%#x len=%u",
		  __get_str(stage), __entry->ret, __entry->irq, __entry->command,
		  __entry->status, __entry->firmware_mode, __entry->payload_length)
);

#endif /* _TRACE_SM8250_TOUCH_H */

#include <trace/define_trace.h>
