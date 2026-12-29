/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2025 Oplus. All rights reserved.
 */
#ifndef _HMBIRD_II_H_
#define _HMBIRD_II_H_
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/kernel.h>
#include <linux/spinlock.h>
#include <linux/percpu.h>
#include "hmbird_II_bpf.h"
#include "hmbird_II_sysctl.h"
#include "hmbird_common.h"
#define HMBIRD_DEBUG_FTRACE		(1 << 0)
#define HMBIRD_DEBUG_SYSTRACE		(1 << 1)
#define HMBIRD_DEBUG_PRINTK		(1 << 2)
#define HMBIRD_DEBUG_PANIC		(1 << 3)
#define HMBIRD_II_SCENE 	2
#define MULTIMEDIA_SCENE	HMBIRD_II_SCENE
#define HMBIRD_III_SCENE	3
extern unsigned int hmbird_debug;
extern unsigned long camera_sub_scene_bit;
extern unsigned int hmbird_enable;
extern unsigned int hmbird_feat;
extern atomic_t __hb_ops_enabled;
DECLARE_PER_CPU(u64, hb_lpm_disallow_jiffies);
extern unsigned int cfg_lpm_disallow_window_get(void);

/*
 * SCX_NO_AFFINITY: task no set affinity
 * SCX_USER_AFFINITY: task set affiniity
 * SCX_HMBIRD_AFFINITY: task set hmbird affiniity
 */
enum task_affinity_type {
	SCX_NO_AFFINITY = 0,
	SCX_USER_AFFINITY,
	SCX_HMBIRD_AFFINITY,
	SCX_DISALLOW_RUN_RQ,
	SCX_NEED_BACK,
};

#define SCX_AFFINITY_FLAG_MASK	(BIT(SCX_USER_AFFINITY) | BIT(SCX_HMBIRD_AFFINITY))

#define HMBIRD_ERR(fmt, ...)	\
{				\
	pr_err("hmbird_II_err[%s][%d]: "fmt, __func__, __LINE__, ##__VA_ARGS__);	\
}

#define HMBIRD_SYSCTL_WARN(fmt, ...)	\
{				\
	pr_warn("hmbird_II_sysctl get bad args: [%s][%d]: "fmt, __func__, __LINE__, ##__VA_ARGS__);	\
}

#define scx_trace_printk(fmt, ...)				\
{								\
	if (unlikely(hmbird_debug & HMBIRD_DEBUG_FTRACE))			\
		trace_printk("hmbird_II:"fmt, ##__VA_ARGS__);	\
}

#define scx_trace_printk_kfunc(fmt, ...)			\
{								\
	if (unlikely(hmbird_debug & HMBIRD_DEBUG_FTRACE))			\
		trace_printk("hmbird_II_kfunc:"fmt, ##__VA_ARGS__);\
}

#define hmbird_II_output_systrace(fmt, ...)	\
do {					\
	char buf[256];		\
	snprintf(buf, sizeof(buf), fmt, ##__VA_ARGS__);	\
	tracing_mark_write(buf);			\
} while (0)


#define hmbird_II_jank_systrace(fmt, ...)			\
do {								\
	if (unlikely(hmbird_debug & HMBIRD_DEBUG_SYSTRACE)) {	\
		hmbird_II_output_systrace(fmt, ##__VA_ARGS__);	\
	}							\
} while (0)

struct hmbird_sched_cluster {
	struct cpumask		cpus;
	int 			id;
};
#define INVAILD_CLUSTER_ID 	-1
#define MAX_NR_CLUSTER		6
#define MAX_NR_CPUS			8
extern int nr_cluster;
extern struct hmbird_sched_cluster hmbird_cluster[];
int hmbird_cpu_cluster_id(unsigned int cpu);
/* export from oplus_bsp_sched_assit. */
extern void hmbird_update_ux_state_cb_init(
		int (*func)(struct task_struct *p, int ux_state));

enum prefer_pri_type {
	PREFER_PRI1,
	PREFER_PRI0,
	MAX_NR_PRI,
};

#define for_each_sched_cluster(cluster)	\
	for(cluster = &hmbird_cluster[0];	\
		cluster->id < nr_cluster; cluster = &hmbird_cluster[cluster->id + 1])

noinline int tracing_mark_write(const char *buf);

#define LOOKUP_KERNEL_SYMBOL(name) \
static int lookup_##name(void) \
{ \
	int ret; \
	struct kprobe kp_##name = { \
		.symbol_name = #name, \
	}; \
	\
	ret = register_kprobe(&kp_##name); \
	if (ret < 0) { \
	pr_err("lookup " #name " fail!\n"); \
	return -1; \
	} \
	addr_##name = (__typeof__(addr_##name))kp_##name.addr; \
	unregister_kprobe(&kp_##name); \
	return 0; \
}

#define TASK_UNKNOWN_CLASS      0
#define TASK_STOP_CLASS         1
#define TASK_DL_CLASS           2
#define TASK_RT_CLASS           3
#define TASK_FAIR_CLASS         4
#define TASK_FAIR_CLASS_UX      5
/* VM - vip or mvp */
#define TASK_FAIR_CLASS_VM      6
#define TASK_EXT_CLASS          7
#define TASK_EXT_CLASS_RT       8
#define TASK_EXT_CLASS_UX       9
#define TASK_EXT_CLASS_VM       10
#define TASK_IDLE_CLASS         11

#define NORMAL_PRIO	(120)
#define RT_VTIME	(p->prio)
#define UX_VTIME	(MAX_RT_PRIO)
#define VIP_MVP_VTIME	(MAX_RT_PRIO + 1)
#define PCP_CFS_VTIME	(MAX_RT_PRIO + 2)
#define HIGH_CFS_VTIME	(MAX_RT_PRIO + 3)
#define NORM_CFS_VTIME	(MAX_RT_PRIO + 4)
#define LOW_CFS_VTIME	(MAX_RT_PRIO + 5)
#define SCX_SWITCH_MAX_REPEAT 2

#define LK_PROTECT_ENABLE       (1 << 5)
static inline bool locking_protect_enable(void)
{
	return false;
}

int task_prio_type(struct task_struct *p);

int hmbird_sysctl_init(void);
void hmbird_sysctl_deinit(void);


static inline unsigned long hmbird_get_sched_prop(struct task_struct *p)
{
	struct scx_entity *scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return 0;
	return scx->sched_prop;
}

/* task sched prop define */

/*
 * Type: [prefer_cluster][prefer_cpu][dsq_idx]
 * Bits:  0-7             8-23        24-31
 * Type: [prefer_preempt][prefer_idle][set_uclamp][uclamp_keep_freq][uclamp_val][throttle_exec_extra][prefer_pri][throttle_exec_refresh][reclaim_boost][strict_affinity]
 * Bits:  32              33           34          35                36-46       47-49                50-51       52                     53             54
 */
static inline unsigned long *hmbird_sched_prop_word(struct scx_entity *scx)
{
	return (unsigned long *)&scx->sched_prop;
}


static inline void hmbird_sched_prop_update_masked_scx(struct scx_entity *scx, u64 mask, u64 value)
{
	unsigned long old_sched_prop;
	unsigned long new_sched_prop;

	do {
		old_sched_prop = READ_ONCE(scx->sched_prop);
		new_sched_prop = (old_sched_prop & ~(unsigned long)mask) |
			((unsigned long)value & (unsigned long)mask);
	} while (cmpxchg(hmbird_sched_prop_word(scx),
			 old_sched_prop, new_sched_prop) != old_sched_prop);
}

static inline void hmbird_sched_prop_update_masked(struct task_struct *p, u64 mask, u64 value)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;
	hmbird_sched_prop_update_masked_scx(scx, mask, value);
}

static inline void hmbird_sched_prop_set_uclamp(struct task_struct *p, unsigned int val)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	if (val) {
		hmbird_sched_prop_update_masked_scx(scx,
				HMBIRD_SCHED_PROP_UCLAMP_VAL_MASK | HMBIRD_SCHED_PROP_SET_UCLAMP,
				(((unsigned long)val << HMBIRD_SCHED_PROP_UCLAMP_VAL_SHIFT) &
				HMBIRD_SCHED_PROP_UCLAMP_VAL_MASK) | HMBIRD_SCHED_PROP_SET_UCLAMP);
	} else {
		hmbird_sched_prop_update_masked_scx(scx, HMBIRD_SCHED_PROP_SET_UCLAMP, 0);
	}
}

static inline void hmbird_sched_prop_uclamp_keep_freq(struct task_struct *p, bool set)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	hmbird_sched_prop_update_masked_scx(scx, HMBIRD_SCHED_PROP_UCLAMP_KEEP_FREQ,
			set ? HMBIRD_SCHED_PROP_UCLAMP_KEEP_FREQ : 0);
}

static inline void hmbird_sched_prop_set_prefer_idle(struct task_struct *p, bool set)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	hmbird_sched_prop_update_masked_scx(scx, HMBIRD_SCHED_PROP_PREFER_IDLE,
			set ? HMBIRD_SCHED_PROP_PREFER_IDLE : 0);
}

static inline void hmbird_sched_prop_set_prefer_pri(struct task_struct *p,
					unsigned int perfer_pri_type, bool set)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	if (set) {
		if (unlikely(perfer_pri_type >= MAX_NR_PRI))
			return;
		hmbird_sched_prop_update_masked_scx(scx,
				HMBIRD_SCHED_PROP_PREFER_PRI_MASK,
				BIT(HMBIRD_SCHED_PROP_PREFER_PRI_SHIFT + perfer_pri_type));
	} else {
		hmbird_sched_prop_update_masked_scx(scx, HMBIRD_SCHED_PROP_PREFER_PRI_MASK, 0);
	}
}

static inline void hmbird_sched_prop_set_prefer_preempt(struct task_struct *p, bool set)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	hmbird_sched_prop_update_masked_scx(scx, HMBIRD_SCHED_PROP_PREFER_PREEMPT,
			set ? HMBIRD_SCHED_PROP_PREFER_PREEMPT : 0);
}

static inline void hmbird_sched_prop_set_throttle_exec_extra(struct task_struct *p,
					unsigned int throttle_exec_extra)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	hmbird_sched_prop_update_masked_scx(scx,
			HMBIRD_SCHED_PROP_THROTTLE_EXEC_EXTRA_MASK,
			((unsigned long)throttle_exec_extra << HMBIRD_SCHED_PROP_THROTTLE_EXEC_EXTRA_SHIFT) &
			HMBIRD_SCHED_PROP_THROTTLE_EXEC_EXTRA_MASK);
}

static inline void hmbird_sched_prop_set_throttle_exec_refresh(struct task_struct *p, bool set)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	hmbird_sched_prop_update_masked_scx(scx, HMBIRD_SCHED_PROP_THROTTLE_EXEC_REFRESH,
			set ? HMBIRD_SCHED_PROP_THROTTLE_EXEC_REFRESH : 0);
}

static inline unsigned long hmbird_sched_prop_scene_bit(enum hmbird_sched_prop_scene scene)
{
	return (scene == HMBIRD_SCENE_CAM) ? HMBIRD_SCHED_PROP_SCENE_CAM
					   : HMBIRD_SCHED_PROP_SCENE_II;
}

static inline void hmbird_sched_prop_mark_scene(struct task_struct *p,
						enum hmbird_sched_prop_scene scene)
{
	struct scx_entity *scx = get_oplus_ext_entity(p);
	unsigned long scene_bit;

	if (unlikely(!scx))
		return;

	scene_bit = hmbird_sched_prop_scene_bit(scene);
	hmbird_sched_prop_update_masked_scx(scx, scene_bit, scene_bit);
}

static inline void hmbird_sched_prop_set_sub_scene(struct task_struct *p, unsigned int sub_scene)
{
	struct scx_entity *scx = get_oplus_ext_entity(p);
	unsigned long sub_scene_bit;

	if (unlikely(!scx))
		return;

	sub_scene_bit = ((unsigned long)sub_scene << HMBIRD_SCHED_PROP_SUB_SCENE_SHIFT) &
			 HMBIRD_SCHED_PROP_SUB_SCENE_MASK;
	hmbird_sched_prop_update_masked_scx(scx, sub_scene_bit, sub_scene_bit);
}

static inline void hmbird_sched_prop_set_reclaim_boost_no_sence(struct task_struct *p, bool set)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	hmbird_sched_prop_update_masked_scx(scx, HMBIRD_SCHED_PROP_RECLAIM_BOOST,
			set ? HMBIRD_SCHED_PROP_RECLAIM_BOOST : 0);
}

static inline void hmbird_sched_prop_set_reclaim_boost(struct task_struct *p, bool set)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	hmbird_sched_prop_update_masked_scx(scx, HMBIRD_SCHED_PROP_RECLAIM_BOOST,
			set ? HMBIRD_SCHED_PROP_RECLAIM_BOOST : 0);
	if (set) {
		hmbird_sched_prop_set_sub_scene(p,
			(unsigned int)(HMBIRD_SCHED_PROP_SUB_SCENE_MASK >>
			HMBIRD_SCHED_PROP_SUB_SCENE_SHIFT));
		hmbird_sched_prop_mark_scene(p, HMBIRD_SCENE_CAM);
	} else {
		scx->sched_prop = HMBIRD_SCHED_PROP_PREFER_IDLE;
	}
}

static inline void hmbird_sched_prop_set_strict_affinity(struct task_struct *p, bool set)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	hmbird_sched_prop_update_masked_scx(scx, HMBIRD_SCHED_PROP_STRICT_AFFINITY,
			set ? HMBIRD_SCHED_PROP_STRICT_AFFINITY : 0);
}

static inline void hmbird_sched_prop_set_prefer_cpu(struct task_struct *p,
					unsigned int cpus, bool set)
{
	struct scx_entity *scx;

	scx = get_oplus_ext_entity(p);
	if (unlikely(!scx))
		return;

	if (set)
		hmbird_sched_prop_update_masked_scx(scx,
				HMBIRD_SCHED_PROP_PREFER_CPU_MASK | HMBIRD_SCHED_PROP_PREFER_CPU_SET,
				(((unsigned long)cpus << HMBIRD_SCHED_PROP_PREFER_CPU_SHIFT) &
				HMBIRD_SCHED_PROP_PREFER_CPU_MASK) | HMBIRD_SCHED_PROP_PREFER_CPU_SET);
	else
		hmbird_sched_prop_update_masked_scx(scx,
				HMBIRD_SCHED_PROP_PREFER_CPU_MASK | HMBIRD_SCHED_PROP_PREFER_CPU_SET, 0);
}

extern void hmbird_sched_prop_set_prefer_cluster(struct task_struct *p, unsigned int clusters, bool set);

static inline void hmbird_sched_prop_prepare_scene(struct task_struct *p,
						   enum hmbird_sched_prop_scene new_scene)
{
	struct scx_entity *scx = get_oplus_ext_entity(p);
	unsigned long cur_scene, new_bit;
	enum hmbird_sched_prop_scene old_scene;

	if (unlikely(!scx))
		return;

	new_bit = hmbird_sched_prop_scene_bit(new_scene);
	cur_scene = scx->sched_prop & HMBIRD_SCHED_PROP_SCENE_MASK;

	if (!cur_scene || (cur_scene & new_bit))
		return;

	old_scene = (cur_scene & HMBIRD_SCHED_PROP_SCENE_CAM) ?
		    HMBIRD_SCENE_CAM : HMBIRD_SCENE_II;

	pr_info("hmbird: pid=%d comm=%s scene conflict, clear %d before set %d\n",
		p->pid, p->comm, old_scene, new_scene);

	scx->sched_prop = HMBIRD_SCHED_PROP_PREFER_IDLE;
	if (test_and_clear_bit(SCX_HMBIRD_AFFINITY, &scx->scx_mask_flag)) {
		hmbird_sched_prop_set_prefer_cluster(p, 0, 0);
	}
}

static inline void hmbird_sched_prop_cancel_sub_scene(struct task_struct *p, unsigned int sub_scene)
{
	struct scx_entity *scx = get_oplus_ext_entity(p);
	unsigned long sub_scene_bit;

	if (unlikely(!scx))
		return;

	sub_scene_bit = ((unsigned long)sub_scene << HMBIRD_SCHED_PROP_SUB_SCENE_SHIFT) &
			 HMBIRD_SCHED_PROP_SUB_SCENE_MASK;
	if (sub_scene_bit == 0)
		sub_scene_bit = HMBIRD_SCHED_PROP_SUB_SCENE_MASK;

	hmbird_sched_prop_update_masked_scx(scx, sub_scene_bit, 0);
}

static inline bool feat_enable(unsigned int feat)
{
	return hmbird_feat & feat;
}

struct topapp_boost_ctl;
extern void hmbird_sched_taskset_affinity(struct task_struct *p, unsigned int affinity, bool is_cpumask);
extern unsigned int hmbird_get_allow_mask(struct task_struct *p, struct cpumask *mask, bool check_sub_sence);
extern void hmbird_disallow_run_rq(struct task_struct *p);
extern void hmbird_get_topapp_boost_tbl(int *enable, struct topapp_boost_ctl *tbc);
extern void cfg_cpus_get(cpumask_t *cpus_exclusive, cpumask_t *cpus_reserved);
extern int cfg_frame_per_sec_get(void);
extern unsigned long cfg_coefficient_get(int cluster_id);
extern unsigned long cfg_perf_high_ratio_get(int cluster_id);
extern unsigned long cfg_freq_policy_get(int cluster_id);
extern unsigned int cfg_hmbird_feat_get(void);
extern unsigned int get_hmbird_feature_param(unsigned int param_idx);
extern unsigned int cfg_busy_pct_get(void);
extern unsigned int cfg_uclamp_ctrl_get(void);
extern void hmbird_II_kick_cpu_if_idle(int cpu);
extern void hmbird_tag_imgsys_cmdq_worker(bool set);
#define DIV64_U64_ROUNDUP(X, Y) div64_u64((X) + (Y - 1), Y)
void hmbird_qos_request_min(const struct cpumask *cpus, unsigned int min_freq);
int hmbird_II_init(void);
void hmbird_II_exit(void);
void hmbird_tick_rescue_dl_servers(struct rq *rq);

#endif /* _HMBIRD_II_H_ */
