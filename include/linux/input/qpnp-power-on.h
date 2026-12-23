/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_INPUT_QPNP_POWER_ON_H
#define _LINUX_INPUT_QPNP_POWER_ON_H

#include <linux/errno.h>

enum pon_power_off_type {
	PON_POWER_OFF_RESERVED		= 0x00,
	PON_POWER_OFF_WARM_RESET	= 0x01,
	PON_POWER_OFF_SHUTDOWN		= 0x04,
	PON_POWER_OFF_DVDD_SHUTDOWN	= 0x05,
	PON_POWER_OFF_HARD_RESET	= 0x07,
	PON_POWER_OFF_DVDD_HARD_RESET	= 0x08,
	PON_POWER_OFF_MAX_TYPE		= 0x10,
};

#if IS_ENABLED(CONFIG_POWER_RESET_QCOM_PON)
int qpnp_pon_modem_pwr_off(enum pon_power_off_type type);
#else
static inline int qpnp_pon_modem_pwr_off(enum pon_power_off_type type)
{
	return -ENODEV;
}
#endif

#endif /* _LINUX_INPUT_QPNP_POWER_ON_H */
