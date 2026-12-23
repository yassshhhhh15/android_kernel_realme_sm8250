/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAM_COMPAT_618_SOCINFO_H_
#define _CAM_COMPAT_618_SOCINFO_H_
#include <linux/types.h>

enum subset_part_type {
	PART_UNKNOWN = 0,
	PART_GPU = 1,
	PART_VIDEO = 2,
	PART_CAMERA = 3,
	PART_DISPLAY = 4,
	PART_AUDIO = 5,
	PART_MODEM = 6,
	PART_WLAN = 7,
	PART_COMP = 8,
	PART_SENSORS = 9,
	PART_NPU = 10,
	PART_SPSS = 11,
	PART_NAV = 12,
	PART_COMP1 = 13,
	PART_DISPLAY1 = 14,
	PART_NSP = 15,
	PART_EVA = 16,
	NUM_PARTS_MAX,
};

static inline int socinfo_get_part_count(enum subset_part_type part)
{
	return 0;
}

static inline int socinfo_get_subpart_info(enum subset_part_type part,
					   u32 *part_info, u32 num_parts)
{
	return 0;
}
#endif
