/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (C) 2019-2020 Oplus. All rights reserved.
 */
#define pr_fmt(fmt) KBUILD_MODNAME " %s: " fmt, __func__

#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/module.h>
#include "midas_dev.h"

static int __init midas_module_init(void)
{
	int ret;

	ret = midas_dev_init();
	if (ret)
		return ret;

	ret = binder_stats_dev_init();
	if (ret)
		midas_dev_exit();
	return ret;
}

static void __exit midas_module_exit(void)
{
	binder_stats_dev_exit();
	midas_dev_exit();
}

module_init(midas_module_init);
module_exit(midas_module_exit);
MODULE_DESCRIPTION("Oplus Midas CPU and Binder statistics");
MODULE_LICENSE("GPL v2");
