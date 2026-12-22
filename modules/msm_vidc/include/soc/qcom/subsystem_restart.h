/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _VIDC_SUBSYS_RESTART_H_
#define _VIDC_SUBSYS_RESTART_H_
#include <linux/printk.h>
static inline void subsystem_crashed(const char *subsys_name)
{
	pr_warn("msm_vidc: subsystem_crashed(%s)\n", subsys_name ? subsys_name : "");
}
#endif
