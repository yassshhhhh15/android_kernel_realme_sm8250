/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __Q6CAL_H__
#define __Q6CAL_H__

#include <linux/types.h>

/* Numbers of the vendor HAL, see enum in msm_audio_calibration.h */
#define Q6CAL_AFE_COMMON_RX		16
#define Q6CAL_AFE_COMMON_TX		17
#define Q6CAL_AFE_TOPOLOGY		23
#define Q6CAL_AFE_CUST_TOPOLOGY		24
#define Q6CAL_CORE_CUST_TOPOLOGY	39

#define Q6CAL_PATH_RX			0
#define Q6CAL_PATH_TX			1

struct q6cal_topology {
	u32 topology;
	int acdb_id;
};

long q6cal_ioctl(unsigned int cmd, unsigned long arg);
int q6cal_get_afe_topology(int path, struct q6cal_topology *top);
void *q6cal_get_afe_common(int path, int acdb_id, size_t *size);
void *q6cal_get_cust_topologies(int type, size_t *size, unsigned int *generation);

#endif
