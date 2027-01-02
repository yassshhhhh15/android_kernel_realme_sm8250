// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS external fragmentation index for the memory compaction of user space.
 *
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "proactive_compact: " fmt

#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/string.h>
#include <linux/swap.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#define PARA_BUF_LEN 64

/* Page order with respect to which external fragmentation is calculated. */
static unsigned int g_compaction_hpage_order = 4;
static unsigned int g_compaction_proactiveness = 20;
static struct proc_dir_entry *fragmentation_index_entry;

struct contig_page_info {
	unsigned long free_pages;
	unsigned long free_blocks_total;
	unsigned long free_blocks_suitable;
};

static void fill_contig_page_info(struct zone *zone,
				  unsigned int suitable_order,
				  struct contig_page_info *info)
{
	unsigned int order;

	info->free_pages = 0;
	info->free_blocks_total = 0;
	info->free_blocks_suitable = 0;

	for (order = 0; order < NR_PAGE_ORDERS; order++) {
		unsigned long blocks;

		/* Lockless diagnostic snapshot of nr_free. */
		blocks = data_race(zone->free_area[order].nr_free);
		info->free_blocks_total += blocks;
		info->free_pages += blocks << order;

		if (order >= suitable_order)
			info->free_blocks_suitable += blocks << (order - suitable_order);
	}
}

static unsigned int external_fragmentation_for_order(struct zone *zone,
						     unsigned int order)
{
	struct contig_page_info info;

	fill_contig_page_info(zone, order, &info);
	if (info.free_pages == 0)
		return 0;

	return div_u64((info.free_pages - (info.free_blocks_suitable << order)) * 100,
		       info.free_pages);
}

static unsigned int fragmentation_score_zone(struct zone *zone)
{
	unsigned int order = min_t(unsigned int, READ_ONCE(g_compaction_hpage_order),
				   MAX_PAGE_ORDER);

	return external_fragmentation_for_order(zone, order);
}

static unsigned int fragmentation_score_zone_weighted(struct zone *zone)
{
	unsigned long score;

	score = zone->present_pages * fragmentation_score_zone(zone);
	return div64_ul(score, zone->zone_pgdat->node_present_pages + 1);
}

static unsigned int fragmentation_score_node(pg_data_t *pgdat)
{
	unsigned int score = 0;
	int zoneid;

	for (zoneid = 0; zoneid < MAX_NR_ZONES; zoneid++) {
		struct zone *zone = &pgdat->node_zones[zoneid];

		if (!populated_zone(zone))
			continue;
		score += fragmentation_score_zone_weighted(zone);
	}

	return score;
}

static unsigned int fragmentation_score_wmark(void)
{
	unsigned int proactiveness = min_t(unsigned int, READ_ONCE(g_compaction_proactiveness), 100U);
	unsigned int wmark_low = max(100U - proactiveness, 5U);

	return min(wmark_low + 10U, 100U);
}

static bool should_proactive_compact_node(pg_data_t *pgdat)
{
	return fragmentation_score_node(pgdat) > fragmentation_score_wmark();
}

static int parse_setting(const char *str, const char *name, unsigned int max,
			 unsigned int *setting)
{
	size_t len = strlen(name);
	unsigned int val;

	if (strncmp(str, name, len) || kstrtouint(str + len, 0, &val) || val > max)
		return -EINVAL;

	WRITE_ONCE(*setting, val);
	return 0;
}

static ssize_t fragmentation_index_write(struct file *file,
					 const char __user *buffer,
					 size_t count, loff_t *off)
{
	char kbuf[PARA_BUF_LEN];
	char *str;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;

	if (copy_from_user(kbuf, buffer, count))
		return -EFAULT;

	kbuf[count] = '\0';
	str = strstrip(kbuf);

	if (!parse_setting(str, "compaction_hpage_order=", MAX_PAGE_ORDER,
			   &g_compaction_hpage_order) ||
	    !parse_setting(str, "compaction_proactiveness=", 100,
			   &g_compaction_proactiveness))
		return count;

	return -EINVAL;
}

static ssize_t fragmentation_index_read(struct file *file,
					char __user *buffer,
					size_t count, loff_t *off)
{
	char kbuf[PARA_BUF_LEN];
	int len;
	int is_fragmented = 0;
	pg_data_t *pgdat = NODE_DATA(0);

	if (should_proactive_compact_node(pgdat))
		is_fragmented = 1;

	len = scnprintf(kbuf, sizeof(kbuf), "%d %u %u\n", is_fragmented,
			g_compaction_hpage_order, g_compaction_proactiveness);

	return simple_read_from_buffer(buffer, count, off, kbuf, len);
}

static const struct proc_ops proc_fragmentation_index_ops = {
	.proc_read = fragmentation_index_read,
	.proc_write = fragmentation_index_write,
};

static int __init proactive_compact_init(void)
{
	/* /proc/oplus_mem is owned by built-in ZRAM on SM8250 6.18. */
	fragmentation_index_entry = proc_create("oplus_mem/fragmentation_index",
						0666, NULL,
						&proc_fragmentation_index_ops);
	if (!fragmentation_index_entry) {
		pr_err("failed to create /proc/oplus_mem/fragmentation_index\n");
		return -ENOMEM;
	}

	pr_info("init success\n");
	return 0;
}

static void __exit proactive_compact_exit(void)
{
	if (fragmentation_index_entry) {
		proc_remove(fragmentation_index_entry);
		fragmentation_index_entry = NULL;
	}

	pr_info("exit success\n");
}

module_init(proactive_compact_init);
module_exit(proactive_compact_exit);

module_param_named(compaction_hpage_order, g_compaction_hpage_order, uint, 0444);
module_param_named(compaction_proactiveness, g_compaction_proactiveness, uint, 0444);

MODULE_DESCRIPTION("OPLUS memory fragmentation index");
MODULE_LICENSE("GPL");
