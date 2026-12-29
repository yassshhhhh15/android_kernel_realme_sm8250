// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS UX-aware dynamic readahead throttling module for SM8250 Linux 6.18.
 *
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "dynamic_readahead: " fmt

#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/nodemask.h>
#include <linux/oplus_sched_assist.h>
#include <linux/pagemap.h>
#include <linux/sched/rt.h>
#include <linux/tracepoint.h>
#include <linux/types.h>
#include <linux/vmstat.h>
#include <trace/hooks/mm.h>

static unsigned long long high_wm;
static bool hooks_registered;

static bool enable = true;
module_param(enable, bool, 0644);

static unsigned int background_ra_pages;
module_param(background_ra_pages, uint, 0644);

static bool is_key_task(struct task_struct *tsk)
{
	return test_task_ux(tsk) || rt_task(tsk);
}

static inline bool is_lowmem(void)
{
	return global_zone_page_state(NR_FREE_PAGES) < high_wm;
}

static void adjust_readaround(void *data, unsigned int ra_pages,
			      pgoff_t offset, pgoff_t *start,
			      unsigned int *size, unsigned int *async_size)
{
	unsigned int bg = READ_ONCE(background_ra_pages);
	bool lowmem = is_lowmem();
	pgoff_t orig_start = *start;
	unsigned int orig_size = *size;
	pgoff_t orig_end, half, new_start;
	unsigned int target;

	if (!orig_size || is_key_task(current))
		return;

	if (bg || lowmem) {
		target = min(orig_size, ra_pages ? ra_pages : orig_size);
		if (bg)
			target = min(target, bg);
		if (lowmem)
			target = max(target / 2U, 1U);
		target = clamp(target, 1U, orig_size);

		orig_end = orig_start + orig_size;
		half = target / 2U;
		new_start = offset > half ? offset - half : 0;
		new_start = max(orig_start, new_start);
		if (new_start + target > orig_end)
			new_start = orig_end - target;

		*start = new_start;
		*size = target;
		if (*async_size)
			*async_size = min(*async_size, target / 4U);
	}
}

static void adjust_readahead(void *data, struct readahead_control *ractl,
			     unsigned long *max_pages)
{
	struct file_ra_state *ra;
	unsigned int bg;

	if (!ractl || !ractl->ra || is_key_task(current))
		return;

	ra = ractl->ra;
	bg = READ_ONCE(background_ra_pages);
	if (bg)
		*max_pages = min_t(unsigned long, *max_pages, bg);
	if (is_lowmem())
		*max_pages = min_t(unsigned long, *max_pages,
				   max(ra->ra_pages / 2U, 1U));
	*max_pages = max_t(unsigned long, *max_pages, 1UL);
}

static int __init dynamic_readahead_init(void)
{
	int nid, zid, ret;

	if (!enable) {
		pr_info("disabled by module parameter\n");
		return 0;
	}

	for_each_online_node(nid) {
		pg_data_t *pgdat = NODE_DATA(nid);

		for (zid = 0; zid < MAX_NR_ZONES; zid++) {
			struct zone *zone = &pgdat->node_zones[zid];

			if (populated_zone(zone))
				high_wm += high_wmark_pages(zone);
		}
	}

	pr_info("set high_wm=%llu\n", high_wm);

	ret = register_trace_android_vh_tune_mmap_readaround(adjust_readaround,
							     NULL);
	if (ret) {
		pr_err("register tune_mmap_readaround failed: %d\n", ret);
		return ret;
	}

	ret = register_trace_android_vh_ra_tuning_max_page(adjust_readahead,
							   NULL);
	if (ret) {
		pr_err("register ra_tuning_max_page failed: %d\n", ret);
		unregister_trace_android_vh_tune_mmap_readaround(
			adjust_readaround, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}

	hooks_registered = true;
	pr_info("init succeed\n");
	return 0;
}

static void __exit dynamic_readahead_exit(void)
{
	if (!hooks_registered)
		return;

	unregister_trace_android_vh_ra_tuning_max_page(adjust_readahead, NULL);
	unregister_trace_android_vh_tune_mmap_readaround(adjust_readaround,
							 NULL);
	tracepoint_synchronize_unregister();
	hooks_registered = false;
	pr_info("exit succeed\n");
}

module_init(dynamic_readahead_init);
module_exit(dynamic_readahead_exit);

MODULE_DESCRIPTION("OPLUS UX-aware dynamic readahead throttling");
MODULE_LICENSE("GPL");
