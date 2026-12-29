#ifndef _HMBIRD_II_SYSCTL_H_
#define _HMBIRD_II_SYSCTL_H_

struct hmbird_param_desc {
	char name[64];
	unsigned int idx;
	unsigned int val;
	unsigned int min;
	unsigned int max;
};

enum hmbird_sched_prop_scene {
	HMBIRD_SCENE_II = 0,
	HMBIRD_SCENE_CAM,
	HMBIRD_SCENE_MAX,
};

enum cfg_task_sched_prop {
	PREFER_IDLE,
	PREFER_PREEMPT,
	PREFER_PREEMPT2PRI,
	PREFER_CLUSTER,
	PREFER_CPU,
	PREFER_PRI,
	PREFER_CPU2PRI,
	SET_UCLAMP,
	UCLAMP_KEEP_FREQ,
	SCHED_PROP_DIRECTLY,
	TASKSET_AFFINITY,
	STRICT_AFFINITY,
	MAX_NR_CFG_TYPE
};

#define HMBIRD_FEATURE_PARAM_INIT(_NAME, _IDX, _DEF, _MIN, _MAX)  \
	[_IDX] = {                                                \
		.name = (_NAME),                                  \
		.idx = (_IDX),                                    \
		.val = (_DEF),                                    \
		.min = (_MIN),                                    \
		.max = (_MAX),                                    \
	}

#define HMBIRD_FEATURE_TABLE_ENTITY(_IDX, _MODE) \
	{ \
		.procname     = g_hmbird_params_desc[_IDX].name, \
		.data         = &g_hmbird_params_desc[_IDX].val, \
		.maxlen       = sizeof(unsigned int),		 \
		.mode         = _MODE,				 \
		.proc_handler = cfg_hmbird_feature_params,	 \
	}

extern struct mutex cfg_sched_prop_mutex;
struct task_struct *find_task_by_name(const char *name);

int cfg_task_sched_prop_handler(const struct ctl_table *table, int write,
				void *buffer, size_t *lenp, loff_t *ppos);

#endif /*_HMBIRD_II_SYSCTL_H_*/
