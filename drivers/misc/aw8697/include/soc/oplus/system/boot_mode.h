/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal local compatibility header for the absent 5.15 OPLUS boot-mode
 * provider.  The AW8697 driver only needs these boot-mode enum values
 * when CONFIG_QGKI is not enabled.
 */
#ifndef _OPLUS_BOOT_H
#define _OPLUS_BOOT_H

enum {
	MSM_BOOT_MODE__NORMAL,
	MSM_BOOT_MODE__FASTBOOT,
	MSM_BOOT_MODE__RECOVERY,
	MSM_BOOT_MODE__FACTORY,
	MSM_BOOT_MODE__RF,
	MSM_BOOT_MODE__WLAN,
	MSM_BOOT_MODE__MOS,
	MSM_BOOT_MODE__CHARGE,
	MSM_BOOT_MODE__SILENCE,
	MSM_BOOT_MODE__SAU,
	MSM_BOOT_MODE__AGING = 998,
	MSM_BOOT_MODE__SAFE = 999,
};

#endif  /* _OPLUS_BOOT_H */
