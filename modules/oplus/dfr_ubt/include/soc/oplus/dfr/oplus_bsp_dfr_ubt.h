/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2023-2030 Oplus. All rights reserved.
 */

#ifndef _OPLUS_BSP_DFR_USERSPACE_BACKTRACE_H_
#define _OPLUS_BSP_DFR_USERSPACE_BACKTRACE_H_

#include <linux/compiler.h>
#include <linux/err.h>
#include <linux/platform_device.h>
#include <linux/sched.h>

/*
 * Direct call when oplus_bsp_dfr_ubt.ko is guaranteed to be loaded first,
 * or platform device matching for optional runtime binding.
 */
void dump_userspace_backtrace(struct task_struct *task);

static struct platform_device userspace_backtrace_device __maybe_unused = {
	.name = NULL,
	.id = -1,
};

static inline void dump_userspace_bt(struct task_struct *task)
{
	void (*dump_bt_fn)(struct task_struct *task);
	struct platform_device *pdev = &userspace_backtrace_device;

	dump_bt_fn = dev_get_drvdata(&pdev->dev);
	if (dump_bt_fn)
		dump_bt_fn(task);
}

static inline int dump_userspace_init(const char *name)
{
	struct platform_device *pdev = &userspace_backtrace_device;
	int ret;

	if (!name)
		return -EINVAL;

	pdev->name = name;
	ret = platform_device_register(pdev);
	if (ret) {
		pdev->name = NULL;
		return ret;
	}

	return 0;
}

static inline void dump_userspace_exit(void)
{
	struct platform_device *pdev = &userspace_backtrace_device;

	if (pdev->name) {
		platform_device_unregister(pdev);
		pdev->name = NULL;
	}
}

#endif /* _OPLUS_BSP_DFR_USERSPACE_BACKTRACE_H_ */
