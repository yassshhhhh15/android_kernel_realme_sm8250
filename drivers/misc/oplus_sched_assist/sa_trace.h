/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM oplus_sched_assist

#if !defined(_TRACE_OPLUS_SCHED_ASSIST_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_OPLUS_SCHED_ASSIST_H

#include <linux/sched.h>
#include <linux/tracepoint.h>
#include <linux/types.h>

TRACE_EVENT(oplus_sa_scene,
	TP_PROTO(u32 input, u32 old_scene, u32 new_scene, int result),
	TP_ARGS(input, old_scene, new_scene, result),

	TP_STRUCT__entry(
		__field(pid_t, pid)
		__field(pid_t, tgid)
		__field(u32, input)
		__field(u32, old_scene)
		__field(u32, new_scene)
		__field(int, result)
		__array(char, comm, TASK_COMM_LEN)
	),

	TP_fast_assign(
		__entry->pid = task_pid_nr(current);
		__entry->tgid = task_tgid_nr(current);
		__entry->input = input;
		__entry->old_scene = old_scene;
		__entry->new_scene = new_scene;
		__entry->result = result;
		memcpy(__entry->comm, current->comm, TASK_COMM_LEN);
	),

	TP_printk("comm=%s pid=%d tgid=%d input=0x%x old=0x%x new=0x%x result=%d",
		  __entry->comm, __entry->pid, __entry->tgid,
		  __entry->input, __entry->old_scene, __entry->new_scene,
		  __entry->result)
);

TRACE_EVENT(oplus_sa_ux,
	TP_PROTO(bool app, bool write, pid_t tgid, pid_t tid, u32 value, long result),
	TP_ARGS(app, write, tgid, tid, value, result),

	TP_STRUCT__entry(
		__field(bool, app)
		__field(bool, write)
		__field(pid_t, tgid)
		__field(pid_t, tid)
		__field(u32, value)
		__field(long, result)
	),

	TP_fast_assign(
		__entry->app = app;
		__entry->write = write;
		__entry->tgid = tgid;
		__entry->tid = tid;
		__entry->value = value;
		__entry->result = result;
	),

	TP_printk("app=%d write=%d tgid=%d tid=%d value=0x%x result=%ld",
		  __entry->app, __entry->write, __entry->tgid, __entry->tid,
		  __entry->value, __entry->result)
);

TRACE_EVENT(oplus_sa_marker,
	TP_PROTO(const char *op, pid_t target, u32 value, int result),
	TP_ARGS(op, target, value, result),

	TP_STRUCT__entry(
		__string(op, op)
		__field(pid_t, target)
		__field(u32, value)
		__field(int, result)
	),

	TP_fast_assign(
		__assign_str(op);
		__entry->target = target;
		__entry->value = value;
		__entry->result = result;
	),

	TP_printk("op=%s target=%d value=%u result=%d", __get_str(op),
		  __entry->target, __entry->value, __entry->result)
);

#ifdef CONFIG_OPLUS_SCHED_ASSIST_EAS
TRACE_EVENT(oplus_sa_eas,
	TP_PROTO(pid_t tid, int target, int alternate, unsigned int domains),
	TP_ARGS(tid, target, alternate, domains),

	TP_STRUCT__entry(
		__field(pid_t, tid)
		__field(int, target)
		__field(int, alternate)
		__field(unsigned int, domains)
	),

	TP_fast_assign(
		__entry->tid = tid;
		__entry->target = target;
		__entry->alternate = alternate;
		__entry->domains = domains;
	),

	TP_printk("tid=%d target=%d alternate=%d domains=%u", __entry->tid,
		  __entry->target, __entry->alternate, __entry->domains)
);
#endif

#ifdef CONFIG_OPLUS_SCHED_ASSIST_BINDER
TRACE_EVENT(oplus_sa_binder,
	TP_PROTO(const char *op, int debug_id, pid_t from_tid, pid_t to_tid,
		 u32 ux_type, u32 depth, u32 refs),
	TP_ARGS(op, debug_id, from_tid, to_tid, ux_type, depth, refs),

	TP_STRUCT__entry(
		__string(op, op)
		__field(int, debug_id)
		__field(pid_t, from_tid)
		__field(pid_t, to_tid)
		__field(u32, ux_type)
		__field(u32, depth)
		__field(u32, refs)
	),

	TP_fast_assign(
		__assign_str(op);
		__entry->debug_id = debug_id;
		__entry->from_tid = from_tid;
		__entry->to_tid = to_tid;
		__entry->ux_type = ux_type;
		__entry->depth = depth;
		__entry->refs = refs;
	),

	TP_printk("op=%s txn=%d from=%d to=%d ux=0x%x depth=%u refs=%u",
		  __get_str(op), __entry->debug_id, __entry->from_tid,
		  __entry->to_tid, __entry->ux_type, __entry->depth,
		  __entry->refs)
);
#endif

#endif /* _TRACE_OPLUS_SCHED_ASSIST_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE sa_trace
#include <trace/define_trace.h>
