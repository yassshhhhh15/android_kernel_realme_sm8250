// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS per-CPU pageset drain bypass and batch clamp module for SM8250 6.18.
 *
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "pcppages_opt: " fmt

#include <linux/gfp.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/tracepoint.h>
#include <linux/types.h>
#include <trace/hooks/mm.h>

#define MAX_ALLOWABLE_BATCH_ALLOCATION_SIZE 189

static void should_drain_all_pages(void *data,
				   gfp_t gfp_mask, unsigned int order,
				   unsigned long alloc_flags, int migratetype,
				   unsigned long did_some_progress,
				   bool *bypass)
{
	*bypass = true;
}

static void rmqueue_pcplist_override_batch(void *ignore, int *batch)
{
	if (*batch > MAX_ALLOWABLE_BATCH_ALLOCATION_SIZE)
		*batch = MAX_ALLOWABLE_BATCH_ALLOCATION_SIZE;
}

static int __init pcppages_opt_init(void)
{
	int ret;

	ret = register_trace_android_vh_drain_all_pages_bypass(
		should_drain_all_pages, NULL);
	if (ret) {
		pr_err("register drain_all_pages_bypass failed: %d\n", ret);
		return ret;
	}

	ret = register_trace_android_vh_rmqueue_pcplist_override_batch(
		rmqueue_pcplist_override_batch, NULL);
	if (ret) {
		pr_err("register rmqueue_pcplist_override_batch failed: %d\n",
		       ret);
		unregister_trace_android_vh_drain_all_pages_bypass(
			should_drain_all_pages, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}

	pr_info("init succeed\n");
	return 0;
}

static void __exit pcppages_opt_exit(void)
{
	unregister_trace_android_vh_rmqueue_pcplist_override_batch(
		rmqueue_pcplist_override_batch, NULL);
	unregister_trace_android_vh_drain_all_pages_bypass(
		should_drain_all_pages, NULL);
	tracepoint_synchronize_unregister();
	pr_info("exit succeed\n");
}

module_init(pcppages_opt_init);
module_exit(pcppages_opt_exit);

MODULE_DESCRIPTION("OPLUS per-CPU pageset drain bypass and batch clamp");
MODULE_LICENSE("GPL");
