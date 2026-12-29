/** Copyright (C), 2019-2024, OPLUS Mobile Comm Corp., Ltd.
* Description: Hmbird camera freq boost
* Author: Gao ZhiFeng 80407967
* Create: 2025-11-17
* Notes: Hmbird camera freq boost
*/
#include <linux/slab.h>
#include <linux/sysctl.h>
#include <linux/kmemleak.h>
#include <linux/ktime.h>
#include <linux/time.h>
#include <linux/mmzone.h>
#include <linux/rwsem.h>
#include <linux/rbtree.h>
#include <linux/jiffies.h>
#include <linux/spinlock.h>
#include <linux/list.h>
#include <linux/sched/signal.h>


#include "hmbird_CameraScene.h"
#include "hmbird_common.h"
#include "../hmbird_II/hmbird_II.h"
#include "../hmbird_II/hmbird_II_sysctl.h"
#include "sched.h"
#include "wake_boost.h"

#define MAX_NR_PIPELINE		(16)
#define MAX_NR_BATCH_CAM_THREAD	(5)
#define MAX_NR_CAM_THREAD_CACHE	(5)
#define MAX_CAM_THREAD_INPUT_LEN	(512)
#define MAX_CAM_THREAD_OUTPUT_LEN	(512)
#define MSEC_PER_SEC		1000L
#define NSEC_PER_MSEC		1000000L
#define JIFFIES_MS			(MSEC_PER_SEC / HZ)

#define CREATE_TRACE_POINTS
#include "trace_hmbird_CameraScene.h"

static unsigned long key_info[2];
static unsigned int boost_threshold_table[MAX_PIPELINE_STAGES];
static unsigned int jiffies_delay_table[MAX_PIPELINE_STAGES];
static unsigned int kswapd0_reclaim_boost;
static unsigned int kswapd0_throttle_exec_extra;
unsigned long camera_sub_scene_bit = 0;

#define MAX_CAMERA_SUB_SCENE_HIST	10

struct camera_sub_scene_hist {
	time64_t at_sec;
	u32 at_nsec;
	unsigned long bit;
};

static struct camera_sub_scene_hist camera_sub_scene_hist[MAX_CAMERA_SUB_SCENE_HIST];
static u64 camera_sub_scene_hist_idx;

static const struct {
	unsigned int bit;
	const char *name;
} camera_sub_scene_tbl[] = {
	{ CAMERA_START_SCENE, "start" },
	{ CAMERA_PHOTO_SCENE, "photo" },
	{ CAMERA_VIDEO_SCENE, "video" },
	{ CAMERA_PREVIEW_SCENE, "preview" },
};

static unsigned int camera_sub_scene_decode(unsigned long bit)
{
	return (unsigned int)((bit & HMBIRD_SCHED_PROP_SUB_SCENE_MASK) >>
			      HMBIRD_SCHED_PROP_SUB_SCENE_SHIFT);
}

int hmbird_get_camera_sub_scene(void)
{
	return (int)camera_sub_scene_decode(READ_ONCE(camera_sub_scene_bit));
}

static void camera_sub_scene_history_update(unsigned long sub_scene_bit)
{
	struct timespec64 ts;
	u64 *idx;

	ktime_get_real_ts64(&ts);
	idx = &camera_sub_scene_hist_idx;
	camera_sub_scene_hist[*idx].at_sec = ts.tv_sec;
	camera_sub_scene_hist[*idx].at_nsec = ts.tv_nsec;
	camera_sub_scene_hist[*idx].bit = sub_scene_bit;
	*idx = (*idx + 1) % MAX_CAMERA_SUB_SCENE_HIST;
}

static const char *camera_sub_scene_name(unsigned int val)
{
	int i;

	if (!val)
		return "undefined";

	for (i = 0; i < ARRAY_SIZE(camera_sub_scene_tbl); i++) {
		if (val & camera_sub_scene_tbl[i].bit)
			return camera_sub_scene_tbl[i].name;
	}

	return "?";
}

void hmbird_camera_sub_scene_show(struct seq_file *m)
{
	u64 next_idx = READ_ONCE(camera_sub_scene_hist_idx);
	unsigned int val = (unsigned int)hmbird_get_camera_sub_scene();
	unsigned long cur_bit = READ_ONCE(camera_sub_scene_bit);
	struct tm tm;
	char time_buf[32];
	int i, hslot;

	seq_printf(m, "current: %u (%s) bit=0x%lx\n\n",
		   val, camera_sub_scene_name(val), cur_bit);

	hslot = (next_idx + MAX_CAMERA_SUB_SCENE_HIST - 1) % MAX_CAMERA_SUB_SCENE_HIST;
	if (!READ_ONCE(camera_sub_scene_hist[hslot].at_sec)) {
		seq_puts(m, "(no history)\n\n");
		return;
	}

	seq_puts(m, "history (newest->oldest)\n");
	for (i = 0; i < MAX_CAMERA_SUB_SCENE_HIST; i++) {
		hslot = (next_idx + MAX_CAMERA_SUB_SCENE_HIST - 1 - i) %
			MAX_CAMERA_SUB_SCENE_HIST;
		if (!READ_ONCE(camera_sub_scene_hist[hslot].at_sec))
			break;

		val = camera_sub_scene_decode(READ_ONCE(camera_sub_scene_hist[hslot].bit));
		time64_to_tm(READ_ONCE(camera_sub_scene_hist[hslot].at_sec), 0, &tm);
		scnprintf(time_buf, sizeof(time_buf),
			  "%04d-%02d-%02d %02d:%02d:%02d.%03u",
			  (int)(tm.tm_year + 1900), (int)(tm.tm_mon + 1), (int)tm.tm_mday,
			  (int)tm.tm_hour, (int)tm.tm_min, (int)tm.tm_sec,
			  (unsigned int)(READ_ONCE(camera_sub_scene_hist[hslot].at_nsec) /
					 NSEC_PER_MSEC));
		seq_printf(m, "%-23s %4u (%s) 0x%lx\n",
			   time_buf, val, camera_sub_scene_name(val),
			   READ_ONCE(camera_sub_scene_hist[hslot].bit));
	}
	seq_putc(m, '\n');
}

int boost_enable = 0;
raw_spinlock_t pipeline_lock;
pipeline_status_t g_pipeline[MAX_NR_PIPELINE];

enum cam_thread_ops_flag {
	CAM_THREAD_NO_OPS,
	CAM_THREAD_OPS_RESET,
	CAM_THREAD_OPS_CRITICAL,
	CAM_THREAD_OPS_UCLAME_BOOST,
	CAM_THREAD_OPS_PREFER_CLUSTER,
	CAM_THREAD_OPS_SET_SUB_SCENE,
	CAM_THREAD_OPS_SET_ALL_SUB_SCENE,
	CAM_THREAD_OPS_STRICT_AFFINITY,
	CAM_THREAD_OPS_PREFER_PREEMPT,
	CAM_THREAD_OPS_UCLAMP_EFFECT_TICK_SCHED,
	CAM_THREAD_OPS_MAX,
};

struct cam_thread_params {
	int pid;
	unsigned int ops;
	unsigned int sub_scene;
	unsigned int uclamp_freq;
	unsigned int prefer_cluster;
	unsigned int strict_affinity;
	unsigned int prefer_preempt;
};

enum cam_thread_package_type {
	batch,
	single,
	MAX_CAM_THREAD_PACKAGE_TYPE,
};

struct set_cam_thread_package {
	enum cam_thread_package_type type;
	unsigned int nr_cam_thread;
	unsigned int cam_threads_params_size;
};

struct cam_thread_info {
	char comm[16];
	struct cam_thread_params ctp;
};

static struct cam_thread_info g_cam_thread_cache[MAX_NR_CAM_THREAD_CACHE];
static unsigned int g_cam_thread_cache_next;
#define CFG_CACHED_MAX		5
#define CAM_CFG_CACHE_PARAM_NUM		3
#define CAM_CFG_CACHE_PID_IDX		0
#define CAM_CFG_CACHE_VAL_IDX		1
#define CAM_CFG_CACHE_SUB_SCENE_IDX	2

struct {
	int idx;
	int cached[CFG_CACHED_MAX][CAM_CFG_CACHE_PARAM_NUM];
} cam_cfg_cached[MAX_NR_CFG_TYPE];

static inline void hmbird_sched_prop_clear_scene(struct task_struct *p)
{
	struct scx_entity *scx = get_oplus_ext_entity(p);

	if (unlikely(!scx))
		return;
	scx->sched_prop = HMBIRD_SCHED_PROP_PREFER_IDLE;
	if (test_and_clear_bit(SCX_HMBIRD_AFFINITY, &scx->scx_mask_flag)) {
		hmbird_sched_prop_set_prefer_cluster(p, 0, 0);
	}
}

static int cfg_cam_thread_params_locked(const struct cam_thread_params *cmd)
{
	struct task_struct *task;
	unsigned int bit, hmbird_effect_type = 0;
	bool should_sub_sence = true;
	bool need_mark_scene = false;

	if (!cmd)
		return -EINVAL;
	if (cmd->pid <= 0 || cmd->ops == 0)
		return -EINVAL;

	task = get_pid_task(find_vpid(cmd->pid), PIDTYPE_PID);
	if (!task) {
		HMBIRD_SYSCTL_WARN("task with pid %d not found\n", cmd->pid);
		return -ESRCH;
	}

	hmbird_sched_prop_prepare_scene(task, HMBIRD_SCENE_CAM);

	for (bit = CAM_THREAD_NO_OPS + 1; bit < CAM_THREAD_OPS_MAX; bit++) {
		unsigned int bit_mask = BIT(bit);

		if (!(cmd->ops & bit_mask))
			continue;

		switch (bit) {
		case CAM_THREAD_OPS_RESET:
			hmbird_sched_prop_clear_scene(task);
			hmbird_sched_prop_set_throttle_exec_extra(task, 0);
			break;
		case CAM_THREAD_OPS_CRITICAL:
			hmbird_sched_prop_set_prefer_pri(task, PREFER_PRI1, true);
			hmbird_sched_prop_set_throttle_exec_extra(task,
				HMBIRD_SCHED_PROP_THROTTLE_EXEC_EXTRA_MASK >>
				HMBIRD_SCHED_PROP_THROTTLE_EXEC_EXTRA_SHIFT);
			need_mark_scene = true;
			break;
		case CAM_THREAD_OPS_UCLAME_BOOST:
			hmbird_sched_prop_set_uclamp(task, min(cmd->uclamp_freq, 1024U));
			need_mark_scene = true;
			break;
		case CAM_THREAD_OPS_PREFER_CLUSTER:
			if (cmd->prefer_cluster <= ((1U << nr_cluster) - 1)) {
				hmbird_sched_prop_set_prefer_cluster(task, cmd->prefer_cluster, 1);
				need_mark_scene = true;
			}
			break;
		case CAM_THREAD_OPS_STRICT_AFFINITY:
			if (cmd->strict_affinity > 1) {
				put_task_struct(task);
				return -EINVAL;
			}
			hmbird_sched_prop_set_strict_affinity(task, cmd->strict_affinity);
			if (cmd->strict_affinity)
				need_mark_scene = true;
			break;
		case CAM_THREAD_OPS_PREFER_PREEMPT:
			if (cmd->prefer_preempt > 1) {
				put_task_struct(task);
				return -EINVAL;
			}
			hmbird_sched_prop_set_prefer_preempt(task, cmd->prefer_preempt);
			if (cmd->prefer_preempt)
				need_mark_scene = true;
			break;
		case CAM_THREAD_OPS_SET_SUB_SCENE:
			should_sub_sence = false;
			if (cmd->sub_scene > (unsigned int)(HMBIRD_SCHED_PROP_SUB_SCENE_MASK >>
						HMBIRD_SCHED_PROP_SUB_SCENE_SHIFT))
				break;

			if (cmd->sub_scene == 0) {
				hmbird_sched_prop_cancel_sub_scene(task, cmd->sub_scene);
			} else {
				hmbird_sched_prop_set_sub_scene(task, cmd->sub_scene);
				need_mark_scene = true;
			}
			break;
		case CAM_THREAD_OPS_SET_ALL_SUB_SCENE:
			should_sub_sence = false;
			hmbird_sched_prop_set_sub_scene(task,
				(unsigned int)(HMBIRD_SCHED_PROP_SUB_SCENE_MASK >>
				HMBIRD_SCHED_PROP_SUB_SCENE_SHIFT));
			need_mark_scene = true;
			break;
		case CAM_THREAD_OPS_UCLAMP_EFFECT_TICK_SCHED:
			hmbird_effect_type = UCLAMP_EFFECT_TICK_SCHED;
			break;
		default:
			break;
		}
	}
	if (need_mark_scene && should_sub_sence) {
		hmbird_sched_prop_set_sub_scene(task, CAMERA_START_SCENE);
	}
	if (need_mark_scene)
		hmbird_sched_prop_mark_scene(task, HMBIRD_SCENE_CAM);

	memcpy(&g_cam_thread_cache[g_cam_thread_cache_next].ctp, cmd,
		sizeof(g_cam_thread_cache[g_cam_thread_cache_next].ctp));
	memcpy(g_cam_thread_cache[g_cam_thread_cache_next].comm, task->comm,
		min(sizeof(g_cam_thread_cache[g_cam_thread_cache_next].comm), sizeof(task->comm)));
	g_cam_thread_cache_next = (g_cam_thread_cache_next + 1) % MAX_NR_CAM_THREAD_CACHE;
	if (hmbird_effect_type && READ_ONCE(task->on_cpu)) {
		trace_hmbird_config_cam_task_effect(task, hmbird_effect_type);
	}
	put_task_struct(task);
	return 0;
}

static int read_cam_thread_params_locked(void *buffer, size_t *lenp, loff_t *ppos)
{
	unsigned int i;
	int out_len = 0;
	char output_buf[MAX_CAM_THREAD_OUTPUT_LEN] = { 0 };
	struct ctl_table tmp = { };

	for (i = 0; i < MAX_NR_CAM_THREAD_CACHE; i++) {
		unsigned int idx = (g_cam_thread_cache_next + MAX_NR_CAM_THREAD_CACHE - 1 - i) %
					MAX_NR_CAM_THREAD_CACHE;
		struct cam_thread_info *info = &g_cam_thread_cache[idx];

		if (info->ctp.pid > 0) {
			out_len += scnprintf(output_buf + out_len, sizeof(output_buf) - out_len,
					"#%u comm=%.*s pid=%d ops=%u sub_scene=%u uclamp=%u prefer_cluster=%u strict_affinity=%u prefer_preempt=%u\n",
					i,
					(int)sizeof(info->comm), info->comm,
					info->ctp.pid, info->ctp.ops,
					info->ctp.sub_scene, info->ctp.uclamp_freq,
					info->ctp.prefer_cluster, info->ctp.strict_affinity,
					info->ctp.prefer_preempt);
		} else {
			out_len += scnprintf(output_buf + out_len, sizeof(output_buf) - out_len,
					"#%u empty\n", i);
		}
		if (out_len >= sizeof(output_buf) - 1)
			break;
	}

	tmp.data = output_buf;
	tmp.maxlen = sizeof(output_buf);
	return proc_dostring(&tmp, 0, buffer, lenp, ppos);
}

static char *next_cam_thread_token(char **cur)
{
	char *token;

	while ((token = strsep(cur, " \t\n")) != NULL) {
		if (*token != '\0')
			return token;
	}

	return NULL;
}

static int parse_cam_thread_package(char *input_buf, struct set_cam_thread_package *pkg,
			struct cam_thread_params *cmd_list, unsigned int *cmd_nr)
{
	char *cursor = input_buf;
	char *token;
	unsigned int package_type;
	unsigned int i;

	token = next_cam_thread_token(&cursor);
	if (!token)
		return -EINVAL;
	if (kstrtouint(token, 10, &package_type))
		return -EINVAL;
	pkg->type = package_type;

	token = next_cam_thread_token(&cursor);
	if (!token || kstrtouint(token, 10, &pkg->nr_cam_thread))
		return -EINVAL;

	token = next_cam_thread_token(&cursor);
	if (!token || kstrtouint(token, 10, &pkg->cam_threads_params_size))
		return -EINVAL;

	if (pkg->type >= MAX_CAM_THREAD_PACKAGE_TYPE)
		return -EINVAL;
	if (pkg->nr_cam_thread * sizeof(struct cam_thread_params) != pkg->cam_threads_params_size)
		return -EINVAL;
	if (pkg->nr_cam_thread == 0 || pkg->nr_cam_thread > MAX_NR_BATCH_CAM_THREAD)
		return -EINVAL;
	if (pkg->type == single && pkg->nr_cam_thread != 1)
		return -EINVAL;

	for (i = 0; i < pkg->nr_cam_thread; i++) {
		struct cam_thread_params *cmd = &cmd_list[i];

		token = next_cam_thread_token(&cursor);
		if (!token || kstrtoint(token, 10, &cmd->pid))
			return -EINVAL;

		token = next_cam_thread_token(&cursor);
		if (!token || kstrtouint(token, 10, &cmd->ops))
			return -EINVAL;

		token = next_cam_thread_token(&cursor);
		if (!token || kstrtouint(token, 10, &cmd->sub_scene))
			return -EINVAL;

		token = next_cam_thread_token(&cursor);
		if (!token || kstrtouint(token, 10, &cmd->uclamp_freq))
			return -EINVAL;

		token = next_cam_thread_token(&cursor);
		if (!token || kstrtouint(token, 10, &cmd->prefer_cluster))
			return -EINVAL;

		token = next_cam_thread_token(&cursor);
		if (!token || kstrtou32(token, 10, &cmd->strict_affinity))
			return -EINVAL;

		token = next_cam_thread_token(&cursor);
		if (!token || kstrtouint(token, 10, &cmd->prefer_preempt))
			return -EINVAL;
	}

	*cmd_nr = pkg->nr_cam_thread;
	return 0;
}

static int cfg_cam_thread_params_handler(const struct ctl_table *table,
					int write, void *buffer, size_t *lenp,
					loff_t *ppos)
{
	int ret = 0;
	char input_buf[MAX_CAM_THREAD_INPUT_LEN] = { 0 };
	struct cam_thread_params cmd_list[MAX_NR_BATCH_CAM_THREAD] = { 0 };
	struct set_cam_thread_package pkg = { 0 };
	unsigned int cmd_nr = 0;
	unsigned int i;
	struct ctl_table tmp = { };

	mutex_lock(&cfg_sched_prop_mutex);
	if (!write) {
		ret = read_cam_thread_params_locked(buffer, lenp, ppos);
		goto unlock;
	}

	tmp.data = input_buf;
	tmp.maxlen = sizeof(input_buf);
	ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	if (ret)
		goto unlock;

	ret = parse_cam_thread_package(input_buf, &pkg, cmd_list, &cmd_nr);
	if (ret)
		goto unlock;

	for (i = 0; i < cmd_nr; i++) {
		ret = cfg_cam_thread_params_locked(&cmd_list[i]);
		if (ret)
			goto unlock;
	}
unlock:
	mutex_unlock(&cfg_sched_prop_mutex);
	return ret;
}

static int cfg_task_sched_prop_with_sub_scene_handler(const struct ctl_table *table,
					int write, void *buffer, size_t *lenp,
					loff_t *ppos)
{
	int ret = 0, val = 0, i, idx;
	int pid = -1, sub_scene_arg = 0;
	bool hex = false;
	char buf[512];
	char input_buf[64];
	char thread_name[TASK_COMM_LEN] = "";
	struct task_struct *task = NULL;
	struct ctl_table tmp = { };
	enum cfg_task_sched_prop cfg_type = (unsigned long)table->data;
	enum hmbird_sched_prop_scene scene = table->extra1 ?
		(enum hmbird_sched_prop_scene)(unsigned long)table->extra1 :
		HMBIRD_SCENE_CAM;
	unsigned int sub_scene_max = (unsigned int)(HMBIRD_SCHED_PROP_SUB_SCENE_MASK >>
						HMBIRD_SCHED_PROP_SUB_SCENE_SHIFT);

	hex = cfg_type == PREFER_CPU || cfg_type == PREFER_CLUSTER || cfg_type == TASKSET_AFFINITY;

	mutex_lock(&cfg_sched_prop_mutex);
	if (!write) {
		ret = snprintf(buf, sizeof(buf), "%s:\n", table->procname);
		if (ret < 0) {
			HMBIRD_SYSCTL_WARN("msg(%s) parse error\n", buf);
			goto unlock;
		}

		for (i = 0; i < CFG_CACHED_MAX; i++) {
			idx = (cam_cfg_cached[cfg_type].idx + i) % CFG_CACHED_MAX;
			if (cam_cfg_cached[cfg_type].cached[idx][CAM_CFG_CACHE_PID_IDX] <= 0)
				continue;

			task = get_pid_task(find_vpid(cam_cfg_cached[cfg_type].cached[idx][CAM_CFG_CACHE_PID_IDX]), PIDTYPE_PID);
			if (!task)
				continue;

			ret += snprintf(buf + ret, sizeof(buf) - ret,
					hex ? "%s::%s::%x::%d\n" : "%s::%s::%d::%d\n",
					task->group_leader->comm, task->comm,
					cam_cfg_cached[cfg_type].cached[idx][CAM_CFG_CACHE_VAL_IDX],
					cam_cfg_cached[cfg_type].cached[idx][CAM_CFG_CACHE_SUB_SCENE_IDX]);
			put_task_struct(task);
		}
		tmp.data = &buf;
		tmp.maxlen = sizeof(buf);
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
		goto unlock;
	} else {
		strncpy(input_buf, (char *)buffer, sizeof(input_buf) - 1);
		input_buf[sizeof(input_buf) - 1] = '\0';
		if (sscanf(input_buf, hex ? "%d %x %d" : "%d %d %d", &pid, &val, &sub_scene_arg) == 3) {
			if (pid <= 0) {
				ret = -ESRCH;
				HMBIRD_SYSCTL_WARN("illegal pid %d\n", pid);
				goto unlock;
			}
			task = get_pid_task(find_vpid(pid), PIDTYPE_PID);
			if (!task) {
				ret = -ESRCH;
				HMBIRD_SYSCTL_WARN("task with pid %d not found\n", pid);
				goto unlock;
			}
		} else {
			if (sscanf(input_buf, "%s %d %d", thread_name, &val, &sub_scene_arg) == 3) {
				task = find_task_by_name(thread_name);
				if (!task) {
					ret = -ESRCH;
					HMBIRD_SYSCTL_WARN("task %s not found\n", thread_name);
					goto unlock;
				}
				pid = task->pid;
			} else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal input=%s\n", input_buf);
				goto unlock;
			}
		}

		if ((unsigned int)abs(sub_scene_arg) > sub_scene_max) {
			put_task_struct(task);
			ret = -EINVAL;
			goto unlock;
		}

		hmbird_sched_prop_prepare_scene(task, scene);
		switch (cfg_type) {
		case PREFER_PREEMPT:
			if (val == 1)
				hmbird_sched_prop_set_prefer_preempt(task, 1);
			else if (val == 0)
				hmbird_sched_prop_set_prefer_preempt(task, 0);
			else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", val);
			}
			break;
		case PREFER_PRI:
			if (val < 0 || val > MAX_NR_PRI) {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", val);
			} else if (val) {
				hmbird_sched_prop_set_prefer_pri(task, val - 1, 1);
			} else {
				hmbird_sched_prop_set_prefer_pri(task, val, 0);
			}
			break;
		case PREFER_CLUSTER:
			if (val < 0 || val > ((1 << nr_cluster) - 1)) {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", val);
			} else if (val) {
				hmbird_sched_prop_set_prefer_cluster(task, val, 1);
			} else {
				hmbird_sched_prop_set_prefer_cluster(task, 0, 0);
			}
			break;
		case PREFER_CPU:
			if (val < 0 || val > 0xff) {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", val);
			} else if (val) {
				hmbird_sched_prop_set_prefer_cpu(task, val, 1);
			} else {
				hmbird_sched_prop_set_prefer_cpu(task, 0, 0);
			}
			break;
		case SET_UCLAMP:
			if (val > 0 && val <= 1024) {
				hmbird_sched_prop_set_uclamp(task, val);
			} else if (val == 0) {
				hmbird_sched_prop_set_uclamp(task, 0);
			} else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", val);
			}
			break;
		case UCLAMP_KEEP_FREQ:
			if (val == 1)
				hmbird_sched_prop_uclamp_keep_freq(task, 1);
			else if (val == 0)
				hmbird_sched_prop_uclamp_keep_freq(task, 0);
			else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", val);
			}
			break;
		case STRICT_AFFINITY:
			if (val == 1)
				hmbird_sched_prop_set_strict_affinity(task, 1);
			else if (val == 0)
				hmbird_sched_prop_set_strict_affinity(task, 0);
			else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", val);
			}
			break;
		case TASKSET_AFFINITY:
			if (val >= 0 && val <= 0xff)
				hmbird_sched_taskset_affinity(task, val, true);
			else {
				ret = -EINVAL;
				HMBIRD_SYSCTL_WARN("illegal value %d\n", val);
			}
			break;
		default:
			ret = -EINVAL;
			HMBIRD_SYSCTL_WARN("no matched cfg_type %d\n", cfg_type);
			break;
		}

		if (!ret) {
			if (sub_scene_arg > 0)
				hmbird_sched_prop_set_sub_scene(task, (unsigned int)sub_scene_arg);
			else if (sub_scene_arg < 0)
				hmbird_sched_prop_cancel_sub_scene(task, (unsigned int)(-sub_scene_arg));

			hmbird_sched_prop_mark_scene(task, scene);
			idx = cam_cfg_cached[cfg_type].idx;
			cam_cfg_cached[cfg_type].cached[idx][CAM_CFG_CACHE_PID_IDX] = task->pid;
			cam_cfg_cached[cfg_type].cached[idx][CAM_CFG_CACHE_VAL_IDX] = val;
			cam_cfg_cached[cfg_type].cached[idx][CAM_CFG_CACHE_SUB_SCENE_IDX] = sub_scene_arg;
			cam_cfg_cached[cfg_type].idx = (idx + 1) % CFG_CACHED_MAX;
		}

		put_task_struct(task);
	}
unlock:
	mutex_unlock(&cfg_sched_prop_mutex);
	return ret;
}

static inline unsigned int check_jiffies_delayed(unsigned long start_jiffies, int stage)
{
	if (jiffies - start_jiffies < jiffies_delay_table[stage] - 1)
		return PIPELINE_NDELAYED;
	else if (jiffies - start_jiffies > jiffies_delay_table[stage])
		return PIPELINE_DELAYED;
	else
		return PIPELINE_SLOWPATH;
}

static unsigned int __try_check_pipeline_delayed_locked_fastpath(pipeline_status_t* pipeline)
{
	return check_jiffies_delayed(pipeline->start_jiffies, pipeline->stage);
}

static bool __check_pipeline_delayed_locked_slowpath(pipeline_status_t* pipeline)
{
	unsigned long now = ktime_get_ns();

	return (now >= pipeline->start_time + boost_threshold_table[pipeline->stage]);
}

unsigned long check_pipeline_delayed_locked(void)
{
	unsigned long max_delayed = 0;

	for (int i = 0; i < MAX_NR_PIPELINE; i++) {
		if (g_pipeline[i].is_started) {
			unsigned long flag = __try_check_pipeline_delayed_locked_fastpath(&g_pipeline[i]);

			if (flag == PIPELINE_NDELAYED)
				continue;
			else if (flag == PIPELINE_DELAYED)
				goto ascend;
			else {
				if (!__check_pipeline_delayed_locked_slowpath(&g_pipeline[i]))
					continue;
			}

ascend:
			g_pipeline[i].delayed_tick_count++;
			max_delayed = max(max_delayed, g_pipeline[i].delayed_tick_count);
		}
	}
	return max_delayed;
}

static void track_camera_pipeline_status_locked(int pipeline, int stage)
{
	if (stage < PIPELINE_STAGE_START || stage > PIPELINE_STAGE_FINISH)
		return;

	g_pipeline[pipeline].stage = stage;
	g_pipeline[pipeline].delayed_tick_count = 0;
	if (stage == PIPELINE_STAGE_START) {
		g_pipeline[pipeline].start_time = ktime_get_ns();
		g_pipeline[pipeline].start_jiffies = jiffies;
		g_pipeline[pipeline].is_started = true;
	} else if (stage == PIPELINE_STAGE_FINISH) {
		g_pipeline[pipeline].is_started = false;
	}
}

static int cfg_key_info_handler(const struct ctl_table *table,
				int write, void *buffer, size_t *lenp,
				loff_t *ppos)
{
	int ret = -EPERM;
	static int cached[2] = {-1, -1};
	int pipeline_and_state[2] = {-1, -1};
	char buf[32];
	struct ctl_table tmp = { };
	static DEFINE_MUTEX(mutex);

	if (!boost_enable)
		return ret;

	mutex_lock(&mutex);
	if (!write) {
		ret = scnprintf(buf, sizeof(buf), "%d | %d", cached[0], cached[1]);
		if (ret < 0)
			goto unlock;
		tmp.data = &buf;
		tmp.maxlen = sizeof(buf);
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	} else {
		int pipeline;
		int stage;
		unsigned long flag;
		cached[0] = -1;
		cached[1] = -1;
		tmp.data = &pipeline_and_state;
		tmp.maxlen = sizeof(pipeline_and_state);
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);

		if (ret)
			goto unlock;

		pipeline = pipeline_and_state[1] % MAX_NR_PIPELINE;
		stage = pipeline_and_state[0] + 1;
		if (stage > PIPELINE_STAGE_FINISH)
			stage = PIPELINE_STAGE_TRACE_END;

		hmbird_II_jank_systrace("C|9999|pipeline_%d|%d\n", pipeline, stage);

		raw_spin_lock_irqsave(&pipeline_lock, flag);
		track_camera_pipeline_status_locked(pipeline, pipeline_and_state[0]);
		raw_spin_unlock_irqrestore(&pipeline_lock, flag);

		if (!ret) {
			cached[0] = pipeline_and_state[0];
			cached[1] = pipeline_and_state[1];
		}
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static inline unsigned int u32_devide_roundup(unsigned int a, unsigned int b)
{
	return (a + b - 1) / b;
}

static int cfg_boost_threshold_handler(const struct ctl_table *table,
					int write, void *buffer, size_t *lenp,
					loff_t *ppos)
{
	int ret = -EPERM;
	char buf[256];
	char *token, *cur;
	int stage_count = 0;
	unsigned int thresholds[MAX_PIPELINE_STAGES];
	static DEFINE_MUTEX(mutex);

	struct ctl_table tmp = {
		.data = &buf,
		.maxlen = sizeof(buf),
		.mode = table->mode,
	};

	mutex_lock(&mutex);
	if (!write) {
		ret = scnprintf(buf, sizeof(buf), "%u", boost_threshold_table[0]);
		for (int i = 1; i < MAX_PIPELINE_STAGES && boost_threshold_table[i] != 0; i++) {
			ret += scnprintf(buf + ret, sizeof(buf) - ret, " %u",
					boost_threshold_table[i]);
		}
		tmp.data = &buf;
		tmp.maxlen = sizeof(buf);
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	} else {
		tmp.data = &buf;
		tmp.maxlen = sizeof(buf);
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
		if (ret)
			goto unlock;

		cur = buf;
		while ((token = strsep(&cur, " ")) != NULL && stage_count < MAX_PIPELINE_STAGES) {
			ret = kstrtouint(token, 10, &thresholds[stage_count]);
			if (ret)
				goto unlock;

			if (thresholds[stage_count] < 4 * NSEC_PER_MSEC)
				thresholds[stage_count] = 4 * NSEC_PER_MSEC;

			stage_count++;
		}

		if (stage_count == 0)
			goto unlock;

		for (int i = 0; i < stage_count; i++) {
			boost_threshold_table[i] = thresholds[i];
			jiffies_delay_table[i] = u32_devide_roundup(thresholds[i] / NSEC_PER_MSEC, JIFFIES_MS);
		}
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static int cfg_boost_enable_handler(const struct ctl_table *table,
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
		val = boost_enable;
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
	} else {
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
		if (ret)
			goto unlock;
		boost_enable = val;
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static int cfg_camera_sub_scene_handler(const struct ctl_table *table,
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
		val = hmbird_get_camera_sub_scene();
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
	} else {
		unsigned long sub_scene_bit;

		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
		if (ret)
			goto unlock;
		if (val < CAMERA_UNDEFINED_SCENE || val >= CAMERA_SUB_SCENE_MASK) {
			ret = -EINVAL;
			goto unlock;
		}
		if (val && (val & (val - 1))) {
			ret = -EINVAL;
			goto unlock;
		}

		sub_scene_bit = ((unsigned long)val << HMBIRD_SCHED_PROP_SUB_SCENE_SHIFT) &
			HMBIRD_SCHED_PROP_SUB_SCENE_MASK;

		WRITE_ONCE(camera_sub_scene_bit, sub_scene_bit);
		trace_hmbird_update_camera_sub_scene(sub_scene_bit);
		camera_sub_scene_history_update(sub_scene_bit);
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

static int cfg_kswapd0_boost_handler(const struct ctl_table *table,
					int write, void *buffer, size_t *lenp,
					loff_t *ppos)
{
	int ret = -EPERM;
	char input_buf[32] = { 0 };
	static DEFINE_MUTEX(mutex);
	struct ctl_table tmp = {
		.data = input_buf,
		.maxlen = sizeof(input_buf),
		.mode = table->mode,
	};
	struct task_struct *kswapd0;
	unsigned int reclaim_boost;
	unsigned int throttle_exec_extra;
	unsigned long sched_prop;

	mutex_lock(&mutex);
	if (!write) {
		scnprintf(input_buf, sizeof(input_buf), "%u %u",
			kswapd0_reclaim_boost, kswapd0_throttle_exec_extra);
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
		goto unlock;
	}

	ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	if (ret)
		goto unlock;

	ret = sscanf(input_buf, "%u %u", &reclaim_boost, &throttle_exec_extra);
	if (ret != 2) {
		ret = -EINVAL;
		HMBIRD_SYSCTL_WARN("illegal input=%s\n", input_buf);
		goto unlock;
	}

	if (reclaim_boost > 1 ||
	    throttle_exec_extra >
	    (HMBIRD_SCHED_PROP_THROTTLE_EXEC_EXTRA_MASK >> HMBIRD_SCHED_PROP_THROTTLE_EXEC_EXTRA_SHIFT)) {
		ret = -EINVAL;
		HMBIRD_SYSCTL_WARN("illegal value reclaim_boost=%u throttle_exec_extra=%u\n",
			reclaim_boost, throttle_exec_extra);
		goto unlock;
	}

	kswapd0 = NODE_DATA(0)->kswapd;
	if (!kswapd0) {
		ret = -ESRCH;
		HMBIRD_SYSCTL_WARN("kswapd0 task not found\n");
		goto unlock;
	}

	hmbird_sched_prop_set_reclaim_boost_no_sence(kswapd0, reclaim_boost);
	hmbird_sched_prop_set_throttle_exec_extra(kswapd0, throttle_exec_extra);
	if (reclaim_boost || throttle_exec_extra) {
		hmbird_sched_prop_set_sub_scene(kswapd0,
			(unsigned int)(HMBIRD_SCHED_PROP_SUB_SCENE_MASK >>
			HMBIRD_SCHED_PROP_SUB_SCENE_SHIFT));
		hmbird_sched_prop_mark_scene(kswapd0, HMBIRD_SCENE_CAM);
	} else {
		sched_prop = hmbird_get_sched_prop(kswapd0);
		if (sched_prop) {
			if ((sched_prop & ~(HMBIRD_SCHED_PROP_SUB_SCENE_MASK | HMBIRD_SCHED_PROP_SCENE_CAM)) == 0) {
				hmbird_sched_prop_clear_scene(kswapd0);
			}
		}
	}
	kswapd0_reclaim_boost = reclaim_boost;
	kswapd0_throttle_exec_extra = throttle_exec_extra;
	ret = 0;

unlock:
	mutex_unlock(&mutex);
	return ret;
}

static struct ctl_table hmbird_Camera_table[] = {
	{
		.procname	= "key_info",
		.data		= &key_info,
		.maxlen		= sizeof(unsigned long)*2,
		.mode		= 0666,
		.proc_handler	= cfg_key_info_handler,
	},
	{
		.procname	= "kswapd0_boost",
		.data		= NULL,
		.maxlen		= 0,
		.mode		= 0666,
		.proc_handler	= cfg_kswapd0_boost_handler,
	},
	{
		.procname	= "boost_threshold",
		.data		= &boost_threshold_table,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= cfg_boost_threshold_handler,
	},
	{
		.procname	= "boost_enable",
		.data		= &boost_enable,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= cfg_boost_enable_handler,
	},
	{
		.procname	= "camera_sub_scene",
		.data		= &camera_sub_scene_bit,
		.maxlen		= sizeof(camera_sub_scene_bit),
		.mode		= 0666,
		.proc_handler	= cfg_camera_sub_scene_handler,
	},
	{
		.procname	= "cam_thread_set_params",
		.data		= &g_cam_thread_cache,
		.maxlen		= sizeof(g_cam_thread_cache),
		.mode		= 0666,
		.proc_handler	= cfg_cam_thread_params_handler,
	},
	{
		.procname	= "prefer_preempt",
		.data		= (int *)PREFER_PREEMPT,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_CAM,
		.proc_handler	= cfg_task_sched_prop_with_sub_scene_handler,
	},
	{
		.procname	= "prefer_cluster",
		.data		= (int *)PREFER_CLUSTER,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_CAM,
		.proc_handler	= cfg_task_sched_prop_with_sub_scene_handler,
	},
	{
		.procname	= "prefer_cpu",
		.data		= (int *)PREFER_CPU,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_CAM,
		.proc_handler	= cfg_task_sched_prop_with_sub_scene_handler,
	},
	{
		.procname	= "prefer_pri",
		.data		= (int *)PREFER_PRI,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_CAM,
		.proc_handler	= cfg_task_sched_prop_with_sub_scene_handler,
	},
	{
		.procname	= "set_uclamp",
		.data		= (int *)SET_UCLAMP,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_CAM,
		.proc_handler	= cfg_task_sched_prop_with_sub_scene_handler,
	},
	{
		.procname	= "uclamp_keep_freq",
		.data		= (int *)UCLAMP_KEEP_FREQ,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_CAM,
		.proc_handler	= cfg_task_sched_prop_with_sub_scene_handler,
	},
	{
		.procname	= "strict_affinity",
		.data		= (int *)STRICT_AFFINITY,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_CAM,
		.proc_handler	= cfg_task_sched_prop_with_sub_scene_handler,
	},
	{
		.procname	= "taskset_affinity",
		.data		= (int *)TASKSET_AFFINITY,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.extra1		= (void *)HMBIRD_SCENE_CAM,
		.proc_handler	= cfg_task_sched_prop_with_sub_scene_handler,
	},
	{
		.procname	= "wake_boost",
		.maxlen		= WAKE_BOOST_READ_BUF_SIZE,
		.mode		= 0666,
		.proc_handler	= wake_boost_cfg_handler,
	},
};

static void camera_boost_init(void)
{
	unsigned long flag;

	raw_spin_lock_init(&pipeline_lock);

	raw_spin_lock_irqsave(&pipeline_lock, flag);
	for (int j = 0; j < MAX_NR_PIPELINE; j++) {
		g_pipeline[j].stage = PIPELINE_STAGE_FINISH;
		g_pipeline[j].delayed_tick_count = 0;
		g_pipeline[j].start_time = 0;
		g_pipeline[j].is_started = false;
	}
	raw_spin_unlock_irqrestore(&pipeline_lock, flag);
}

static struct ctl_table_header *hdr;
int hmbird_CameraScene_sysctl_init(void)
{
	camera_boost_init();

	hdr = register_sysctl("hmbird_Camera", hmbird_Camera_table);
	if (!hdr)
		return -ENOMEM;

	kmemleak_not_leak(hdr);
	return 0;
}

void hmbird_CameraScene_sysctl_deinit(void)
{
	if (hdr) {
		unregister_sysctl_table(hdr);
		hdr = NULL;
	}
}
