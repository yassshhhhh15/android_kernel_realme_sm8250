/** Copyright (C), 2019-2024, OPLUS Mobile Comm Corp., Ltd.
* Description: Hmbird camera freq boost
* Author: Gao ZhiFeng 80407967
* Create: 2025-11-17
* Notes: Hmbird camera freq boost
*/
#undef TRACE_SYSTEM
#define TRACE_SYSTEM hmbird_CameraScene

#if !defined(_TRACE_HMBIRD_CAMERASCENE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_HMBIRD_CAMERASCENE_H

#include <linux/sched.h>
#include <linux/types.h>
#include <linux/tracepoint.h>

#endif /*_TRACE_HMBIRD_CAMERASCENE_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH hmbird_CameraScene

#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE trace_hmbird_CameraScene
/* This part must be outside protection */

TRACE_EVENT(hmbird_update_camera_sub_scene,
	TP_PROTO(unsigned long sub_scene_bit),
	TP_ARGS(sub_scene_bit),
	TP_STRUCT__entry(
		__field(unsigned long, sub_scene_bit)
	),
	TP_fast_assign(
		__entry->sub_scene_bit = sub_scene_bit;
	),
	TP_printk("hmbird_update_camera_sub_scene : sub_scene_bit %lu",
		  __entry->sub_scene_bit)
);


TRACE_EVENT(hmbird_config_cam_task_effect,
	TP_PROTO(struct task_struct *p, unsigned int effect_type),
	TP_ARGS(p, effect_type),
	TP_STRUCT__entry(
		__array(char, comm, TASK_COMM_LEN)
		__field(int, pid)
		__field(unsigned int, effect_type)
	),
	TP_fast_assign(
		memcpy(__entry->comm, p->comm, TASK_COMM_LEN);
		__entry->pid = p->pid;
		__entry->effect_type = effect_type;
	),
	TP_printk("hmbird_config_cam_task_effect : task[%s][%d], effect_type=%d",
		  __entry->comm, __entry->pid, __entry->effect_type)
);

#include <trace/define_trace.h>
