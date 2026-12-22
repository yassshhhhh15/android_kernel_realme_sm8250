#include <linux/healthinfo/fg.h>
#include <linux/sched/rt.h>
#include <linux/export.h>
#include "dynamic_readhead.h"
#include <linux/fs.h>
#include <linux/vmstat.h>
#include <linux/cgroup.h>
#ifdef OPLUS_FEATURE_SCHED_ASSIST
#include <linux/sched_assist/sched_assist_common.h>
#endif
int dynamic_readahead_enable = 1;

static bool task_is_top_app(struct task_struct *tsk)
{
	bool ret = false;
#if defined(OPLUS_FEATURE_SCHED_ASSIST) && defined(CONFIG_CGROUP_SCHED)
	struct cgroup_subsys_state *css;

	rcu_read_lock();
	css = task_css(tsk, cpu_cgrp_id);
	ret = css && css->id == SA_CGROUP_TOP_APP;
	rcu_read_unlock();
#endif
	return ret;
}

static bool is_key_task(struct task_struct *tsk)
{
	return (
#ifdef OPLUS_FEATURE_SCHED_ASSIST
		test_task_ux(tsk) ||
#endif
		task_is_fg(tsk) ||
		task_is_top_app(tsk) ||
		rt_task(tsk));
}

/*
 * Low when the free pages of all zones together are below the sum of the
 * high watermarks.
 */
static bool is_lowmem(void)
{
	unsigned long high_wm = 0;
	struct zone *zone;

	for_each_populated_zone(zone)
		high_wm += high_wmark_pages(zone);

	return global_zone_page_state(NR_FREE_PAGES) < high_wm;
}

void adjust_readaround(struct file_ra_state *ra, pgoff_t offset)
{
	unsigned int ra_pages = ra->ra_pages;

	if (is_key_task(current)) {
		ra->start = max_t(long, 0, offset - ra->ra_pages / 2);
		ra->size = ra->ra_pages;
		ra->async_size = ra->ra_pages / 4;
		return;
	}

	if (is_lowmem()) {
		ra_pages = ra->ra_pages / 2;
	}
	ra->start = max_t(long, 0, offset - ra_pages / 2);
	ra->size = ra_pages;
	ra->async_size = ra_pages >> 2;
}

unsigned long adjust_readahead(struct file_ra_state *ra, unsigned long max_pages)
{
	if (is_key_task(current))
		return max_pages;

	if (is_lowmem()) {
		max_pages = min_t(long, max_pages, ra->ra_pages / 2);
	}
	return max_pages;
}
