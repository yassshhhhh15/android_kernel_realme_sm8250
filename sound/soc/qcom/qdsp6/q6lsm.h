/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __Q6LSM_618_H__
#define __Q6LSM_618_H__

#include <linux/types.h>

/* Audio calibration ioctl magic/type matching legacy msm_audio_cal ABI */
#define Q6LSM_CAL_IOCTL_MAGIC			'a'
#define Q6LSM_AUDIO_ALLOCATE_CALIBRATION	_IOWR(Q6LSM_CAL_IOCTL_MAGIC, 200, void *)
#define Q6LSM_AUDIO_ALLOCATE_CALIBRATION32	_IOWR(Q6LSM_CAL_IOCTL_MAGIC, 200, __u32)
#define Q6LSM_AUDIO_DEALLOCATE_CALIBRATION	_IOWR(Q6LSM_CAL_IOCTL_MAGIC, 201, void *)
#define Q6LSM_AUDIO_DEALLOCATE_CALIBRATION32	_IOWR(Q6LSM_CAL_IOCTL_MAGIC, 201, __u32)
#define Q6LSM_AUDIO_SET_CALIBRATION		_IOWR(Q6LSM_CAL_IOCTL_MAGIC, 203, void *)
#define Q6LSM_AUDIO_SET_CALIBRATION32		_IOWR(Q6LSM_CAL_IOCTL_MAGIC, 203, __u32)

#define Q6LSM_LSM_CUST_TOPOLOGY_CAL_TYPE	25
#define Q6LSM_LSM_TOPOLOGY_CAL_TYPE		26
#define Q6LSM_LSM_CAL_TYPE			27

struct q6lsm_audio_cal_basic {
	/* struct audio_cal_header */
	__s32 data_size;
	__s32 version;
	__s32 cal_type;
	__s32 cal_type_size;
	/* struct audio_cal_type_header */
	__s32 type_version;
	__s32 buffer_number;
	/* struct audio_cal_data */
	__s32 cal_size;
	__s32 mem_handle;
};

struct q6lsm_audio_cal_lsm_top {
	/* struct audio_cal_header */
	__s32 data_size;
	__s32 version;
	__s32 cal_type;
	__s32 cal_type_size;
	/* struct audio_cal_type_header */
	__s32 type_version;
	__s32 buffer_number;
	/* struct audio_cal_data */
	__s32 cal_size;
	__s32 mem_handle;
	/* struct audio_cal_info_lsm_top */
	__s32 topology;
	__s32 acdb_id;
	__s32 app_type;
};

struct q6lsm_audio_cal_lsm {
	struct q6lsm_audio_cal_basic basic;
	/* struct audio_cal_info_lsm */
	__s32 acdb_id;
	__s32 path;
	__s32 app_type;
};

int q6lsm_set_topology(u32 app_type, u32 acdb_id, u32 topology_id);
int q6lsm_set_custom_topologies(const void *data, size_t size);
int q6lsm_set_lsm_cal(u32 app_type, const void *data, size_t size);
void q6lsm_set_instance_id_support(bool supported);

#endif /* __Q6LSM_618_H__ */
