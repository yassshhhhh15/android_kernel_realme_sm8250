// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025 Oplus. All rights reserved.
 */
#include <linux/slab.h>
#include <linux/sysctl.h>
#include <linux/kmemleak.h>
#include <linux/pm_qos.h>
#include <linux/cpumask.h>
#include "hmbird_II.h"
#include "hmbird_II_shadow_tick.h"
#include "hmbird_II_freqgov.h"
#include "hmbird_II_sysctl.h"
#include "hmbird_II_bpf.h"

#define CREATE_TRACE_POINTS
#include "trace_hmbird_II.h"

unsigned int hmbird_debug;
extern struct heavy_boost_params heavy_boost_param;

/*
 * QoS MIN boost via sysctl
 *
 * Write a non-zero value (kHz) to request MIN boost on all present CPUs.
 * Write 0 to cancel (set to FREQ_QOS_MIN_DEFAULT_VALUE).
 *
 * Note: hmbird_qos_request_min() has an internal auto-reset (default 5s).
 */
static unsigned int sysctl_qos_min_boost_khz;
static int cfg_qos_min_boost(const struct ctl_table *table,
			     int write, void *buffer, size_t *lenp,
			     loff_t *ppos)
{
	int ret;
	unsigned int val;
	static DEFINE_MUTEX(mutex);
	cpumask_t mask;

	struct ctl_table tmp = {
		.data	= &val,
		.maxlen	= sizeof(val),
		.mode	= table->mode,
		.extra1	= table->extra1,
		.extra2	= table->extra2,
	};

	mutex_lock(&mutex);
	val = sysctl_qos_min_boost_khz;

	ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
	if (ret)
		goto out;

	if (!write || val == sysctl_qos_min_boost_khz)
		goto out;

	cpumask_copy(&mask, cpu_present_mask);
	if (val == 0)
		hmbird_qos_request_min(&mask, FREQ_QOS_MIN_DEFAULT_VALUE);
	else
		hmbird_qos_request_min(&mask, val);

	sysctl_qos_min_boost_khz = val;
out:
	mutex_unlock(&mutex);
	return ret;
}

static int cfg_debug(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	int ret = -EPERM;
	unsigned int val;
	static DEFINE_MUTEX(mutex);

	struct ctl_table tmp = {
		.data	= &val,
		.maxlen	= sizeof(val),
		.mode	= table->mode,
	};

	mutex_lock(&mutex);

	val = hmbird_debug;
	trace_hmbird_debug_update(val);
	ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
	if (ret) {
		HMBIRD_SYSCTL_WARN("get illegal hmbird_debug value\n");
		goto unlock;
	}
	if (!write || (val == hmbird_debug)) {
		goto unlock;
	}
	hmbird_debug = val;
	trace_hmbird_debug_update(val);
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static unsigned long coefficient[MAX_NR_CLUSTER];
#define DEFAULT_COEFFCIENT 1024
#define MIN_COEFFCIENT 8
#define MAX_COEFFCIENT 4096
static int parse_coefficient_and_set(const char *input)
{
	char *token, *input_copy, *cur;
	int cluster_id = 0;
	int i;
	unsigned long coefficient_tmp[MAX_NR_CLUSTER];
	if (!input) {
		HMBIRD_SYSCTL_WARN("got nothing input\n");
		return -EINVAL;
	}

	input_copy = kstrdup(input, GFP_KERNEL);
	if (!input_copy) {
		HMBIRD_SYSCTL_WARN("kstrdup failed, no mem\n");
		return -ENOMEM;
	}

	cur = input_copy;

	while ((token = strsep(&cur, ",")) != NULL) {
		if (sscanf(token, "%lu", &coefficient_tmp[cluster_id]) != 1) {
			HMBIRD_SYSCTL_WARN("coefficient %s illegal\n", input_copy);
			kfree(input_copy);
			return -EINVAL;
		}
		if (coefficient_tmp[cluster_id] < MIN_COEFFCIENT
			|| coefficient_tmp[cluster_id] > MAX_COEFFCIENT) {
			HMBIRD_SYSCTL_WARN("coefficient value %lu out of range[%d, %d]\n",
				coefficient_tmp[cluster_id], MIN_COEFFCIENT, MAX_COEFFCIENT);
			kfree(input_copy);
			return -EINVAL;
		}
		if (++cluster_id >= nr_cluster)
			break;
	}
	if (cluster_id == nr_cluster) {
		for (i = 0; i < nr_cluster; i++) {
			coefficient[i] = coefficient_tmp[i];
			trace_hmbird_cfg_coefficient(i, coefficient[i]);
		}
	} else {
		HMBIRD_SYSCTL_WARN("coeff parms num err, input %d, clusters %d\n",
			cluster_id, nr_cluster);
	}

	kfree(input_copy);
	return 0;
}

static ssize_t print_coefficient(char *buf, size_t buf_size)
{
	int len = 0, cluster_id;
	for(cluster_id = 0; cluster_id < nr_cluster; cluster_id++) {
		trace_hmbird_cfg_coefficient(cluster_id, coefficient[cluster_id]);
		len += scnprintf(buf + len, buf_size - len, "%lu ", coefficient[cluster_id]);
	}
	return len;
}

unsigned long cfg_coefficient_get(int cluster_id)
{
	if (cluster_id < 0 && cluster_id >= MAX_NR_CLUSTER)
		return 0;
	return coefficient[cluster_id];
}
static int cfg_coefficient(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	char input[128] = { };
	int ret = -EPERM;
	static DEFINE_MUTEX(mutex);
	struct ctl_table tmp = {
		.data	= &input,
		.maxlen	= sizeof(input),
	};
	mutex_lock(&mutex);
	if (write) {
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
		if (ret) {
			ret = -EFAULT;
			HMBIRD_SYSCTL_WARN("write coefficient failed, input=%s\n", input);
			goto unlock;
		}
		ret = parse_coefficient_and_set(input);
	} else {
		ret = print_coefficient(input, sizeof(input));
		if (ret < 0) {
			ret = -EFAULT;
			HMBIRD_SYSCTL_WARN("read coefficient failed, input=%s\n", input);
			goto unlock;
		}
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static unsigned long perf_high_ratio[MAX_NR_CLUSTER];
#define DEFAULT_PERF_H_RATIO	60
static int parse_perf_h_and_set(const char *input)
{
	char *token, *input_copy, *cur;
	int cluster_id = 0;
	if (!input) {
		HMBIRD_SYSCTL_WARN("input is empty\n");
		return -EINVAL;
	}

	input_copy = kstrdup(input, GFP_KERNEL);
	if (!input_copy)
		return -ENOMEM;

	cur = input_copy;

	while ((token = strsep(&cur, ",")) != NULL) {
		if (sscanf(token, "%lu", &perf_high_ratio[cluster_id]) != 1) {
			HMBIRD_SYSCTL_WARN("%s\n", input_copy);
			kfree(input_copy);
			return -EINVAL;
		}
		trace_hmbird_cfg_perf_high_ratio(cluster_id, perf_high_ratio[cluster_id]);
		if (++cluster_id >= nr_cluster)
			break;
	}

	kfree(input_copy);
	return 0;
}

static ssize_t print_perf_high_ratio(char *buf, size_t buf_size)
{
	int len = 0, cluster_id;
	for(cluster_id = 0; cluster_id < nr_cluster; cluster_id++) {
		trace_hmbird_cfg_perf_high_ratio(cluster_id, perf_high_ratio[cluster_id]);
		len += scnprintf(buf + len, buf_size - len, "%lu ", perf_high_ratio[cluster_id]);
	}
	return len;
}

unsigned long cfg_perf_high_ratio_get(int cluster_id)
{
	if (cluster_id < 0 && cluster_id >= MAX_NR_CLUSTER)
		return 0;
	return perf_high_ratio[cluster_id];
}
static int cfg_perf_high_ratio(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	char input[128] = { };
	int ret = -EPERM;
	static DEFINE_MUTEX(mutex);
	struct ctl_table tmp = {
		.data	= &input,
		.maxlen	= sizeof(input),
	};
	mutex_lock(&mutex);
	if (write) {
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
		if (ret) {
			ret = -EFAULT;
			HMBIRD_SYSCTL_WARN("high_ratio not set, ret %d\n", ret);
			goto unlock;
		}
		ret = parse_perf_h_and_set(input);
	} else {
		ret = print_perf_high_ratio(input, sizeof(input));
		if (ret < 0) {
			ret = -EFAULT;
			HMBIRD_SYSCTL_WARN("get high_ratio failed, ret %d\n", ret);
			goto unlock;
		}
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static unsigned long freq_policy[MAX_NR_CLUSTER];
#define DEFAULT_FREQ_POLICY 0
static int parse_freq_policy_and_set(const char *input)
{
	char *token, *input_copy, *cur;
	int cluster_id = 0;
	if (!input)
		return -EINVAL;

	input_copy = kstrdup(input, GFP_KERNEL);
	if (!input_copy)
		return -ENOMEM;

	cur = input_copy;

	while ((token = strsep(&cur, ",")) != NULL) {
		if (sscanf(token, "%lu", &freq_policy[cluster_id]) != 1) {
			kfree(input_copy);
			return -EINVAL;
		}
		trace_hmbird_cfg_freq_policy(cluster_id, freq_policy[cluster_id]);
		if (++cluster_id >= nr_cluster)
			break;
	}

	kfree(input_copy);
	return 0;
}

static ssize_t print_freq_policy(char *buf, size_t buf_size)
{
	int len = 0, cluster_id;
	for(cluster_id = 0; cluster_id < nr_cluster; cluster_id++) {
		trace_hmbird_cfg_freq_policy(cluster_id, freq_policy[cluster_id]);
		len += scnprintf(buf + len, buf_size - len, "%lu ", freq_policy[cluster_id]);
	}
	return len;
}

unsigned long cfg_freq_policy_get(int cluster_id)
{
	if (cluster_id < 0 && cluster_id >= MAX_NR_CLUSTER)
		return 0;
	return freq_policy[cluster_id];
}

static int cfg_freq_policy(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	char input[128] = { };
	int ret = -EPERM;
	static DEFINE_MUTEX(mutex);
	struct ctl_table tmp = {
		.data	= &input,
		.maxlen	= sizeof(input),
	};
	mutex_lock(&mutex);
	if (write) {
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
		if (ret) {
			ret = -EFAULT;
			goto unlock;
		}
		ret = parse_freq_policy_and_set(input);
	} else {
		ret = print_freq_policy(input, sizeof(input));
		if (ret < 0) {
			ret = -EFAULT;
			goto unlock;
		}
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static unsigned long cpus_reserved = 0xf0;
static unsigned long cpus_exclusive = 0x0;
static DEFINE_RAW_SPINLOCK(cfg_cpus_lock);
void cfg_cpus_get(cpumask_t *exclusive, cpumask_t *reserved)
{
	raw_spin_lock(&cfg_cpus_lock);
	exclusive->bits[0] = cpus_exclusive;
	reserved->bits[0] = cpus_reserved;
	raw_spin_unlock(&cfg_cpus_lock);
}

static int cfg_cpus(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	int ret = 0;
	char buf[32];
	unsigned long *data = (unsigned long *)table->data;
	unsigned long old_val = *data, val;
	struct ctl_table tmp = { };

	raw_spin_lock(&cfg_cpus_lock);
	if (!write) {
		if (data == &cpus_reserved) {
			ret = scnprintf(buf, sizeof(buf), "cpus_reserved=0x%lx", old_val);
		} else {
			ret = scnprintf(buf, sizeof(buf), "cpus_exclusive=0x%lx", old_val);
		}
		if (ret < 0) {
			ret = -EFAULT;
			goto unlock;
		}
		tmp.data = &buf;
		tmp.maxlen = sizeof(buf);
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	} else {
		tmp.data = &val;
		tmp.maxlen = sizeof(val);
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
		if (ret || val == old_val) {
			HMBIRD_SYSCTL_WARN("cfg_cpus val %lx not set, ret %d\n", val, ret);
			goto unlock;
		}
		*data = val;
		if (cpus_reserved & cpus_exclusive) {
			HMBIRD_SYSCTL_WARN("cpus reserved %lx and exclusive %lx might conflict.\n",
			cpus_reserved, cpus_exclusive);
		}
	}
unlock:
	raw_spin_unlock(&cfg_cpus_lock);
	return ret;
}

#define TOPAPP_BOOST_TBL_SIZE		2
#define TOPAPP_BOOST_MIN_DEMAND		256
struct topapp_boost_ctl {
	u16 demand;
	int cpu;
	struct cpumask cpus;
};

static struct topapp_boost_ctl topapp_boost_tbl[TOPAPP_BOOST_TBL_SIZE];
static int top_app_boost;
static DEFINE_RAW_SPINLOCK(topapp_boost_lock);

void hmbird_get_topapp_boost_tbl(int *enable, struct topapp_boost_ctl *tbc)
{
	int i;

	raw_spin_lock(&topapp_boost_lock);
	for (i = 0; i < TOPAPP_BOOST_TBL_SIZE && i < top_app_boost; i++) {
		tbc[i].demand = topapp_boost_tbl[i].demand;
		tbc[i].cpu = topapp_boost_tbl[i].cpu;
		tbc[i].cpus.bits[0] = topapp_boost_tbl[i].cpus.bits[0];
	}
	*enable = top_app_boost;
	raw_spin_unlock(&topapp_boost_lock);
}

/*
 * topapp_boost sysctl format:
 *   "<enable>,<demand0>:<cpu0>,<demand1>:<cpu1>"
 * Example:
 *   "2,256:4,512:7"
 *
 * Rules:
 * - enable in [1..TOPAPP_BOOST_TBL_SIZE]
 * - demand must be strictly increasing and >= TOPAPP_BOOST_MIN_DEMAND
 * - cpu's cluster_id must be strictly increasing (e.g. little -> big -> super)
 *
 * NOTE: BPF reads the table once in its init(). If you change sysctl at runtime,
 * you must re-attach/refresh the BPF program to take effect.
 */
static int parse_topapp_boost_cfg_and_set(const char *input)
{
	char *token, *input_copy, *cur;
	int tbl_idx = 0, enable = 0, cpus[TOPAPP_BOOST_TBL_SIZE], ret = 0;
	u16 demands[TOPAPP_BOOST_TBL_SIZE];
	u16 prev_demand, demand;
	int prev_cpu, cpu, prev_cluster_id, cluster_id;

	if (!input)
		return -EINVAL;

	input_copy = kstrdup(input, GFP_KERNEL);
	if (!input_copy)
		return -ENOMEM;

	cur = input_copy;

	token = strsep(&cur, ",");
	if (!token || sscanf(token, "%d", &enable) != 1 ||
		!enable || enable > TOPAPP_BOOST_TBL_SIZE) {
		ret = -EINVAL;
		goto out;
	}

	while ((token = strsep(&cur, ",")) != NULL && tbl_idx < TOPAPP_BOOST_TBL_SIZE) {
		if (sscanf(token, "%hu:%d", &demands[tbl_idx], &cpus[tbl_idx]) != 2) {
			ret = -EINVAL;
			goto out;
		}

		cluster_id = hmbird_cpu_cluster_id(cpus[tbl_idx]);
		if (demands[tbl_idx] < TOPAPP_BOOST_MIN_DEMAND ||
			cpus[tbl_idx] < 0 || cpus[tbl_idx] >= MAX_NR_CPUS ||
			cluster_id < 0 || cluster_id >= nr_cluster) {
			ret = -EINVAL;
			goto out;
		}

		if (tbl_idx > 0) {
			prev_demand = demands[tbl_idx - 1];
			demand = demands[tbl_idx];
			prev_cpu = cpus[tbl_idx - 1];
			cpu = cpus[tbl_idx];
			prev_cluster_id = hmbird_cpu_cluster_id(prev_cpu);
			cluster_id = hmbird_cpu_cluster_id(cpu);
			if (demand <= prev_demand || cluster_id <= prev_cluster_id) {
				ret = -EINVAL;
				goto out;
			}
		}
		tbl_idx++;
	}

	if (tbl_idx != enable) {
		ret = -EINVAL;
		goto out;
	}

	raw_spin_lock(&topapp_boost_lock);
	for (tbl_idx = 0; tbl_idx < enable; tbl_idx++) {
		topapp_boost_tbl[tbl_idx].demand = demands[tbl_idx];
		topapp_boost_tbl[tbl_idx].cpu = cpus[tbl_idx];
		cluster_id = hmbird_cpu_cluster_id(cpus[tbl_idx]);
		topapp_boost_tbl[tbl_idx].cpus.bits[0] = hmbird_cluster[cluster_id].cpus.bits[0];
	}
	top_app_boost = enable;
	raw_spin_unlock(&topapp_boost_lock);

out:
	kfree(input_copy);
	return ret;
}

static ssize_t print_topapp_boost_cfg(char *buf, size_t buf_size)
{
	int len = 0;
	int i;

	if (!buf || !buf_size)
		return 0;

	len += scnprintf(buf + len, buf_size - len, "%d", top_app_boost);
	for (i = 0; i < top_app_boost && i < TOPAPP_BOOST_TBL_SIZE; i++) {
		len += scnprintf(buf + len, buf_size - len, ",%hu:%d:0x%lx",
				topapp_boost_tbl[i].demand, topapp_boost_tbl[i].cpu,
				topapp_boost_tbl[i].cpus.bits[0]);
	}

	return len;
}

static int cfg_topapp_boost(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	char input[128] = { };
	int ret = -EPERM;
	static DEFINE_MUTEX(mutex);
	struct ctl_table tmp = {
		.data	= &input,
		.maxlen	= sizeof(input),
	};

	mutex_lock(&mutex);
	if (write) {
		top_app_boost = 0;
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
		if (ret) {
			ret = -EFAULT;
			goto unlock;
		}
		ret = parse_topapp_boost_cfg_and_set(input);
	} else {
		ret = print_topapp_boost_cfg(input, sizeof(input));
		if (ret < 0) {
			ret = -EFAULT;
			goto unlock;
		}
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static int frame_per_sec = 120;
int cfg_frame_per_sec_get(void)
{
	return frame_per_sec;
}
static int cfg_frame_per_sec(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	int ret = -EPERM;
	int val;
	static DEFINE_MUTEX(mutex);

	struct ctl_table tmp = {
		.data = &val,
		.maxlen = sizeof(val),
		.mode = table->mode,
	};

	mutex_lock(&mutex);
	if (!write) {
		val = frame_per_sec;
		if (val <= 0 || val > 480)
			goto unlock;
		trace_hmbird_frame_update((unsigned int)val);
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
	} else {
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
		if (ret || val == frame_per_sec || val <= 0 || val > 480) {
			HMBIRD_SYSCTL_WARN("frame_per_sec val %d not set, ret %d\n", val, ret);
			goto unlock;
		}
		frame_per_sec = val;
		trace_hmbird_frame_update((unsigned int)val);
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static unsigned int lpm_disallow_window = 0;
unsigned int cfg_lpm_disallow_window_get(void)
{
	return lpm_disallow_window;
}

static unsigned int busy_pct = 95;
unsigned int cfg_busy_pct_get(void)
{
	return busy_pct;
}
static int cfg_busy_pct(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	int ret = -EPERM;
	unsigned int val;
	static DEFINE_MUTEX(mutex);

	struct ctl_table tmp = {
		.data = &val,
		.maxlen = sizeof(val),
		.mode = table->mode,
	};

	mutex_lock(&mutex);
	if (!write) {
		val = busy_pct;
		if (val > 100)
			goto unlock;
		trace_hmbird_busy_pct_update(val);
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
	} else {
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
		if (ret || val == busy_pct || val > 100) {
			HMBIRD_SYSCTL_WARN("cfg_busy_pct val %d not set, ret %d\n", val, ret);
			goto unlock;
		}
		busy_pct = val;
		trace_hmbird_busy_pct_update(val);
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static unsigned int hmbird_uclamp_ctrl = 1;
unsigned int cfg_uclamp_ctrl_get(void)
{
	return hmbird_uclamp_ctrl;
}
static int cfg_uclamp_ctrl(const struct ctl_table *table,
			int write, void *buffer, size_t *lenp,
			loff_t *ppos)
{
	int ret = -EPERM;
	unsigned int val;
	static DEFINE_MUTEX(mutex);

	struct ctl_table tmp = {
		.data = &val,
		.maxlen = sizeof(val),
		.mode = table->mode,
	};

	mutex_lock(&mutex);
	if (!write) {
		val = hmbird_uclamp_ctrl;
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
	} else {
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
		if (ret || val == hmbird_uclamp_ctrl || val > 1) {
			HMBIRD_SYSCTL_WARN("cfg_uclamp_ctrl val %u not set, ret %d\n", val, ret);
			goto unlock;
		}
		hmbird_uclamp_ctrl = val;
		trace_hmbird_uclamp_ctrl_update(val);
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

unsigned int hmbird_feat = HMBIRD_MULTI_PREEMPT_FEATURE | HMBIRD_AFFINITY_FEATURE;
unsigned int cfg_hmbird_feat_get(void)
{
	return hmbird_feat;
}
static int cfg_hmbird_feat(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	int ret = -EPERM;
	unsigned int val;
	static DEFINE_MUTEX(mutex);

	struct ctl_table tmp = {
		.data = &val,
		.maxlen = sizeof(val),
		.mode = table->mode,
	};

	mutex_lock(&mutex);
	if (!write) {
		val = hmbird_feat;
		trace_hmbird_feature_update(val);
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
	} else {
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
		if (ret || val == hmbird_feat) {
			HMBIRD_SYSCTL_WARN("cfg_hmbird_feat val %d not set, ret %d\n", val, ret);
			goto unlock;
		}
		hmbird_feat = val;
		trace_hmbird_feature_update(val);
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

#define CFG_CACHED_MAX		8
struct task_struct *find_task_by_name(const char *name)
{
	struct task_struct *task;

	for_each_process(task) {
		if (strcmp(task->comm, name) == 0) {
			return task;
		}
	}
	return NULL;
}

struct {
	int idx;
	int cached[CFG_CACHED_MAX][2];
} cfg_cached[MAX_NR_CFG_TYPE];

enum media_scene_boost_type {
	HEAVY_TASK_BOOST,
	MAX_NR_BOOST_TYPE
};

enum cfg_critical_task_type {
	CRITICAL_TASK,
	MAX_CTM_TYPE
};

static int media_scene_boost_handler(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = 0;
	enum media_scene_boost_type boost_type = (unsigned long)table->data;
	char input_buf[64];
	char buf[128];
	int type_tmp, bottom_perf_tmp, boost_weight_tmp;
	struct ctl_table tmp = { };
	if (boost_type != HEAVY_TASK_BOOST)
		return -EINVAL;
	if (!write) {
		ret = scnprintf(buf, sizeof(buf), "type=%d, bottom_perf=%d, boost_weight=%d", heavy_boost_param.type,
							heavy_boost_param.bottom_perf, heavy_boost_param.boost_weight);
		if (ret < 0) {
			return -EINVAL;
		}
		tmp.data = &buf;
		tmp.maxlen = sizeof(buf);
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	} else {
		strncpy(input_buf, (char *)buffer, sizeof(input_buf) - 1);
		input_buf[sizeof(input_buf) - 1] = '\0';
		if (sscanf(input_buf, "%d %d %d", &type_tmp, &bottom_perf_tmp, &boost_weight_tmp) != 3) {
			return -EINVAL;
		}
		heavy_boost_param.type = type_tmp;
		heavy_boost_param.bottom_perf = bottom_perf_tmp;
		heavy_boost_param.boost_weight = boost_weight_tmp;
	}
	return ret;
}

DEFINE_MUTEX(cfg_sched_prop_mutex);
int cfg_task_sched_prop_handler(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	int ret = 0, val, i, idx, hex = false;
	int pid_and_val[2] = {-1, -1};
	char buf[512];
	char input_buf[64];
	char thread_name[TASK_COMM_LEN] = "";
	struct task_struct *task;
	struct ctl_table tmp = { };
	enum cfg_task_sched_prop cfg_type = (unsigned long)table->data;
	enum hmbird_sched_prop_scene scene = table->extra1 ?
		(enum hmbird_sched_prop_scene)(unsigned long)table->extra1 :
		HMBIRD_SCENE_II;

	hex = cfg_type == PREFER_CPU || cfg_type == PREFER_CLUSTER || cfg_type == PREFER_CPU2PRI || cfg_type == TASKSET_AFFINITY;
	mutex_lock(&cfg_sched_prop_mutex);
	if (!write) {
		ret = snprintf(buf, sizeof(buf), "%s:\n", table->procname);
		if (ret < 0) {
			HMBIRD_SYSCTL_WARN("msg(%s) parse error\n", buf);
			goto unlock;
		}
		for (i = 0; i < CFG_CACHED_MAX; i++) {
			idx = (cfg_cached[cfg_type].idx + i) % CFG_CACHED_MAX;
			if (cfg_cached[cfg_type].cached[idx][0] != -1) {
				task = get_pid_task(find_vpid(cfg_cached[cfg_type].cached[idx][0]), PIDTYPE_PID);
				if (!task)
					continue;
				ret += snprintf(buf + ret, sizeof(buf) - ret, hex ? "%s::%s::%x\n" : "%s::%s::%d\n",
								task->group_leader->comm, task->comm,
								cfg_cached[cfg_type].cached[idx][1]);
				put_task_struct(task);
			}
		}
		tmp.data = &buf;
		tmp.maxlen = sizeof(buf);
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	} else {
		strncpy(input_buf, (char *)buffer, sizeof(input_buf) - 1);
		input_buf[sizeof(input_buf) - 1] = '\0';
		if (sscanf(input_buf, hex ? "%d %x" : "%d %d", &pid_and_val[0], &pid_and_val[1]) == 2) {
			if (pid_and_val[0] <= 0) {
				ret = -ESRCH;
				HMBIRD_SYSCTL_WARN("illegal pid %d\n", pid_and_val[0]);
				goto unlock;
			}
			task = get_pid_task(find_vpid(pid_and_val[0]), PIDTYPE_PID);
			if (!task) {
				ret = -ESRCH;
				HMBIRD_SYSCTL_WARN("task with pid %d not found\n", pid_and_val[0]);
				goto unlock;
			}
		} else {
			if (sscanf(input_buf, "%s %d", thread_name, &val) == 2) {
				task = find_task_by_name(thread_name);
				if (!task) {
					ret = -ESRCH;
					HMBIRD_SYSCTL_WARN("task %s not found\n", thread_name);
					goto unlock;
				}
				pid_and_val[0] = task->pid;
				pid_and_val[1] = val;
			} else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal input=%s\n", input_buf);
				goto unlock;
			}
		}

		hmbird_sched_prop_prepare_scene(task, scene);

		switch (cfg_type) {
		case PREFER_IDLE:
			if (pid_and_val[1] == 1)
				hmbird_sched_prop_set_prefer_idle(task, 1);
			else if (pid_and_val[1] == 0)
				hmbird_sched_prop_set_prefer_idle(task, 0);
			else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", pid_and_val[1]);
			}
			break;
		case PREFER_PREEMPT2PRI:
			if (pid_and_val[1] == 1) {
				hmbird_sched_prop_set_prefer_preempt(task, 1);
				hmbird_sched_prop_set_prefer_pri(task, PREFER_PRI1, 1);
			}
			else if (pid_and_val[1] == 0) {
				hmbird_sched_prop_set_prefer_preempt(task, 0);
				hmbird_sched_prop_set_prefer_pri(task, 0, 0);
			}
			else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", pid_and_val[1]);
			}
			break;
		case PREFER_PREEMPT:
			if (pid_and_val[1] == 1)
				hmbird_sched_prop_set_prefer_preempt(task, 1);
			else if (pid_and_val[1] == 0)
				hmbird_sched_prop_set_prefer_preempt(task, 0);
			else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", pid_and_val[1]);
			}
			break;
		case PREFER_PRI:
			if (pid_and_val[1] < 0 || pid_and_val[1] > MAX_NR_PRI) {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", pid_and_val[1]);
			} else if (pid_and_val[1]) {
				hmbird_sched_prop_set_prefer_pri(task, pid_and_val[1] - 1, 1);
			} else {
				hmbird_sched_prop_set_prefer_pri(task, pid_and_val[1], 0);
			}
			break;
		case PREFER_CLUSTER:
			if (pid_and_val[1] < 0 || pid_and_val[1] > ((1 << nr_cluster) - 1)) {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", pid_and_val[1]);
			}
			else if (pid_and_val[1])
				hmbird_sched_prop_set_prefer_cluster(task, pid_and_val[1], 1);
			else
				hmbird_sched_prop_set_prefer_cluster(task, 0, 0);
			break;
		case PREFER_CPU:
			if (pid_and_val[1] < 0 || pid_and_val[1] > 0xff) {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", pid_and_val[1]);
			}
			else if (pid_and_val[1])
				hmbird_sched_prop_set_prefer_cpu(task, pid_and_val[1], 1);
			else
				hmbird_sched_prop_set_prefer_cpu(task, 0, 0);
			break;
		case PREFER_CPU2PRI:
			if (pid_and_val[1] < 0 || pid_and_val[1] > 0xff) {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", pid_and_val[1]);
			}
			else if (pid_and_val[1]) {
				hmbird_sched_prop_set_prefer_cpu(task, pid_and_val[1], 1);
				hmbird_sched_prop_set_prefer_pri(task, PREFER_PRI0, 1);
			}
			else {
				hmbird_sched_prop_set_prefer_cpu(task, 0, 0);
				hmbird_sched_prop_set_prefer_pri(task, 0, 0);
			}
			break;
		case SET_UCLAMP:
			if (pid_and_val[1] > 0 && pid_and_val[1] <= 1024)
					hmbird_sched_prop_set_uclamp(task, pid_and_val[1]);
			else if (pid_and_val[1] == 0)
				hmbird_sched_prop_set_uclamp(task, 0);
			else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", pid_and_val[1]);
			}
			break;
		case UCLAMP_KEEP_FREQ:
			if (pid_and_val[1] == 1)
				hmbird_sched_prop_uclamp_keep_freq(task, 1);
			else if (pid_and_val[1] == 0)
				hmbird_sched_prop_uclamp_keep_freq(task, 0);
			else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", pid_and_val[1]);
			}
			break;
		case TASKSET_AFFINITY:
			if (pid_and_val[1] >= 0 && pid_and_val[1] <= 0xff)
				hmbird_sched_taskset_affinity(task, pid_and_val[1], true);
			else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", pid_and_val[1]);
			}
			break;
		default:
			ret = -EINVAL;
			HMBIRD_SYSCTL_WARN("no matched cfg_type %d\n", cfg_type);
		}
		if (!ret) {
			hmbird_sched_prop_mark_scene(task, scene);
			idx = cfg_cached[cfg_type].idx;
			cfg_cached[cfg_type].cached[idx][0] = task->pid;
			cfg_cached[cfg_type].cached[idx][1] = pid_and_val[1];
			cfg_cached[cfg_type].idx = (idx + 1) % CFG_CACHED_MAX;
		}
		put_task_struct(task);
	}

unlock:
	mutex_unlock(&cfg_sched_prop_mutex);
	return ret;
}

struct ctl_table hmbird_table[] = {
	{
		.procname	= "hmbird_debug",
		.data		= &hmbird_debug,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0666,
		.proc_handler	= cfg_debug,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "qos_min_boost_khz",
		.data		= &sysctl_qos_min_boost_khz,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= cfg_qos_min_boost,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "scx_enabled",
		.data		= &__hb_ops_enabled.counter,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0444,
		.proc_handler	= proc_dointvec_minmax,
	},
	{
		.procname	= "highres_tick_enable",
		.data		= &highres_tick_ctrl,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "highres_tick_debug",
		.data		= &highres_tick_ctrl_dbg,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "coefficient",
		.data		= &coefficient,
		.maxlen		= 128,
		.mode		= 0644,
		.proc_handler	= cfg_coefficient,
	},
	{
		.procname	= "perf_high_ratio",
		.data		= &perf_high_ratio,
		.maxlen		= 128,
		.mode		= 0644,
		.proc_handler	= cfg_perf_high_ratio,
	},
	{
		.procname	= "freq_policy",
		.data		= &freq_policy,
		.maxlen		= 128,
		.mode		= 0644,
		.proc_handler	= cfg_freq_policy,
	},
	{
		.procname	= "topapp_boost",
		.data		= &topapp_boost_tbl,
		.maxlen		= 128,
		.mode		= 0644,
		.proc_handler	= cfg_topapp_boost,
	},
	{
		.procname	= "cpus_reserved",
		.data		= &cpus_reserved,
		.maxlen		= sizeof(unsigned long),
		.mode		= 0644,
		.proc_handler	= cfg_cpus,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "cpus_exclusive",
		.data		= &cpus_exclusive,
		.maxlen		= sizeof(unsigned long),
		.mode		= 0644,
		.proc_handler	= cfg_cpus,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "frame_per_sec",
		.data		= &frame_per_sec,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= cfg_frame_per_sec,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "lpm_disallow_window",
		.data		= &lpm_disallow_window,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE_HUNDRED,
	},
	{
		.procname	= "busy_pct",
		.data		= &busy_pct,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= cfg_busy_pct,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "uclamp_ctrl",
		.data		= &hmbird_uclamp_ctrl,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= cfg_uclamp_ctrl,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
	{
		.procname	= "feature",
		.data		= &hmbird_feat,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= cfg_hmbird_feat,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "prefer_idle",
		.data		= (int *)PREFER_IDLE,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_II,
		.proc_handler	= cfg_task_sched_prop_handler,
	},
	{
		.procname	= "prefer_preempt",
		.data		= (int *)PREFER_PREEMPT,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_II,
		.proc_handler	= cfg_task_sched_prop_handler,
	},
	{
		.procname	= "prefer_cluster",
		.data		= (int *)PREFER_CLUSTER,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_II,
		.proc_handler	= cfg_task_sched_prop_handler,
	},
	{
		.procname	= "prefer_cpu",
		.data		= (int *)PREFER_CPU,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_II,
		.proc_handler	= cfg_task_sched_prop_handler,
	},
	{
		.procname	= "prefer_pri",
		.data		= (int *)PREFER_PRI,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_II,
		.proc_handler	= cfg_task_sched_prop_handler,
	},
	{
		.procname	= "prefer_preempt2pri",
		.data		= (int *)PREFER_PREEMPT2PRI,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_II,
		.proc_handler	= cfg_task_sched_prop_handler,
	},
	{
		.procname	= "prefer_cpu2pri",
		.data		= (int *)PREFER_CPU2PRI,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_II,
		.proc_handler	= cfg_task_sched_prop_handler,
	},
	{
		.procname	= "set_uclamp",
		.data		= (int *)SET_UCLAMP,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_II,
		.proc_handler	= cfg_task_sched_prop_handler,
	},
	{
		.procname	= "uclamp_keep_freq",
		.data		= (int *)UCLAMP_KEEP_FREQ,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_II,
		.proc_handler	= cfg_task_sched_prop_handler,
	},
	{
		.procname	= "heavy_boost",
		.data		= (int *)HEAVY_TASK_BOOST,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= media_scene_boost_handler,
	},
	{
		.procname	= "taskset_affinity",
		.data		= (int *)TASKSET_AFFINITY,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_II,
		.proc_handler	= cfg_task_sched_prop_handler,
	},
};

static struct hmbird_param_desc g_hmbird_params_desc[MAX_NR_FEATURE_PARAMS] = {
	HMBIRD_FEATURE_PARAM_INIT("preempt_protect_threshold", PREEMPT_PROTECT_THRESHOLD, 100000, 0, 1000000),
};

static int cfg_hmbird_feature_params(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	int ret;
	struct hmbird_param_desc *hpd;
	unsigned int val, *pval = (unsigned int *)table->data;
	static DEFINE_MUTEX(mutex);
	struct ctl_table tmp = {
		.data = &val,
		.maxlen = sizeof(val),
		.mode = table->mode,
	};
	mutex_lock(&mutex);
	if (!write) {
		val = *pval;
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
	} else {
		hpd = container_of(pval, struct hmbird_param_desc, val);
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
		if (ret) {
			HMBIRD_SYSCTL_WARN("cfg %s failed, ret %d\n", hpd->name, ret);
			goto unlock;
		}
		if (val < hpd->min || val > hpd->max) {
			ret = -EINVAL;
			HMBIRD_SYSCTL_WARN("illegal cfg %s params %d\n", hpd->name, val);
			goto unlock;
		}
		hpd->val = val;
		trace_hmbird_feature_params_update(hpd->idx, hpd->val);
	}

unlock:
	mutex_unlock(&mutex);
	return ret;
}

unsigned int get_hmbird_feature_param(unsigned int param_idx)
{
	if (param_idx < MAX_NR_FEATURE_PARAMS)
		return g_hmbird_params_desc[param_idx].val;
	return 0;
}

struct ctl_table hmbird_feature_ctl_params_table[] = {
	HMBIRD_FEATURE_TABLE_ENTITY(PREEMPT_PROTECT_THRESHOLD, 0644),
};

static struct ctl_table_header *hdr;
static struct ctl_table_header *hfcpdr;
int hmbird_sysctl_init(void)
{
	int i;
	for (i = 0; i < MAX_NR_CLUSTER; i++) {
		coefficient[i] = DEFAULT_COEFFCIENT;
		perf_high_ratio[i] = DEFAULT_PERF_H_RATIO;
		freq_policy[i] = DEFAULT_FREQ_POLICY;
	}
	hdr = register_sysctl("hmbird_II", hmbird_table);
	hfcpdr = register_sysctl_sz("hmbird_II/hmbird_feature_ctl_params", hmbird_feature_ctl_params_table, MAX_NR_FEATURE_PARAMS);

	kmemleak_not_leak(hdr);
	kmemleak_not_leak(hfcpdr);
	return 0;
}

void hmbird_sysctl_deinit(void)
{
	unregister_sysctl_table(hdr);
	unregister_sysctl_table(hfcpdr);
}
