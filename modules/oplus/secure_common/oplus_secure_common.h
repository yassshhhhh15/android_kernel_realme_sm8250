/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2020-2025 Oplus. All rights reserved.
 */

#ifndef _OPLUS_SECURE_COMMON_H_
#define _OPLUS_SECURE_COMMON_H_

#include <linux/platform_device.h>
#include <linux/types.h>

enum secure_type {
	SECURE_BOOT_OFF,
	SECURE_BOOT_ON,
	SECURE_BOOT_ON_STAGE_1,
	SECURE_BOOT_ON_STAGE_2,
	SECURE_BOOT_UNKNOWN,
};

enum secure_device_sn_bound_state {
	SECURE_DEVICE_SN_BOUND_OFF,
	SECURE_DEVICE_SN_BOUND_ON,
	SECURE_DEVICE_SN_BOUND_UNKNOWN,
};

struct secure_data {
	struct device *dev;
	u32 sec_reg_num;
	u32 sec_en_anti_reg;
	u32 sec_override1_reg;
	u32 override1_en_value;
	u32 cryptokey_unsupport;
	u32 secureboot_compatible;
};

#endif /* _OPLUS_SECURE_COMMON_H_ */
