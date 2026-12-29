// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024-2026 Oplus. All rights reserved.
 */
#include "io_metrics_entry.h"
#include "procfs.h"
#include "block_metrics.h"
#include <trace/events/block.h>
#include <linux/string.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/ktime.h>
#include <linux/moduleparam.h>
#include <linux/blkdev.h>
#include <linux/cache.h>

#define BLK_METRICS_LAT(op, size, layer) \
	static atomic64_t blk_metrics_lat_##op##_##size##_##layer[LAT_500M_TO_MAX + 1]

BLK_METRICS_LAT(read,    4k, in_blk);
BLK_METRICS_LAT(read,    4k, in_drv);
BLK_METRICS_LAT(write,   4k, in_blk);
BLK_METRICS_LAT(write,   4k, in_drv);
BLK_METRICS_LAT(read,  512k, in_blk);
BLK_METRICS_LAT(read,  512k, in_drv);
BLK_METRICS_LAT(write, 512k, in_blk);
BLK_METRICS_LAT(write, 512k, in_drv);

bool block_rq_issue_enabled;
bool block_rq_complete_enabled;
module_param(block_rq_issue_enabled, bool, 0644);
MODULE_PARM_DESC(block_rq_issue_enabled, "Enable block_rq_issue debug (default: false)");
module_param(block_rq_complete_enabled, bool, 0644);
MODULE_PARM_DESC(block_rq_complete_enabled, "Enable block_rq_complete debug (default: false)");

static bool blk_issue_registered;
static bool blk_complete_registered;

struct blk_metrics_struct blk_metrics[OP_MAX][IO_SIZE_MAX] __cacheline_aligned;
spinlock_t blk_metrics_lock[OP_MAX][IO_SIZE_MAX];

static void update_lat_metrics(enum io_op_type op_type, enum io_range io_range,
			       u64 in_block, u64 in_driver)
{
	static const struct {
		enum io_op_type op;
		enum io_range range;
		atomic64_t *in_blk;
		atomic64_t *in_drv;
	} maps[] = {
		{ OP_READ,  IO_SIZE_0_TO_4K,     blk_metrics_lat_read_4k_in_blk,
						 blk_metrics_lat_read_4k_in_drv },
		{ OP_READ,  IO_SIZE_512K_TO_MAX, blk_metrics_lat_read_512k_in_blk,
						 blk_metrics_lat_read_512k_in_drv },
		{ OP_WRITE, IO_SIZE_0_TO_4K,     blk_metrics_lat_write_4k_in_blk,
						 blk_metrics_lat_write_4k_in_drv },
		{ OP_WRITE, IO_SIZE_512K_TO_MAX, blk_metrics_lat_write_512k_in_blk,
						 blk_metrics_lat_write_512k_in_drv },
	};
	int blk_range = LAT_500M_TO_MAX;
	int drv_range = LAT_500M_TO_MAX;
	int i;

	lat_range_check(in_block, blk_range);
	lat_range_check(in_driver, drv_range);

	for (i = 0; i < ARRAY_SIZE(maps); i++) {
		if (maps[i].op != op_type || maps[i].range != io_range)
			continue;

		atomic64_inc(&maps[i].in_blk[blk_range]);
		atomic64_inc(&maps[i].in_drv[drv_range]);
		break;
	}
}

static void update_metrics(struct blk_metrics_struct *metrics, u32 nr_bytes,
			   u64 in_block, u64 in_driver)
{
	metrics->total_cnt++;
	metrics->total_size += nr_bytes;
	metrics->layer[IN_BLOCK].elapse_time += in_block;
	metrics->layer[IN_BLOCK].max_time = max(metrics->layer[IN_BLOCK].max_time, in_block);
	metrics->layer[IN_DRIVER].elapse_time += in_driver;
	metrics->layer[IN_DRIVER].max_time = max(metrics->layer[IN_DRIVER].max_time, in_driver);
	metrics->max_time = max(metrics->max_time, in_block + in_driver);
}

static void block_stat_update(struct request *rq, enum io_op_type op_type,
			      u64 in_block, u64 in_driver)
{
	struct blk_metrics_struct *metrics;
	u32 nr_bytes = blk_rq_bytes(rq);
	enum io_range io_range;
	unsigned long flags;

	if (nr_bytes >= IO_SIZE_512K_TO_MAX_MASK)
		io_range = IO_SIZE_512K_TO_MAX;
	else if (nr_bytes > IO_SIZE_128K_TO_512K_MASK)
		io_range = IO_SIZE_128K_TO_512K;
	else if (nr_bytes > IO_SIZE_32K_TO_128K_MASK)
		io_range = IO_SIZE_32K_TO_128K;
	else if (nr_bytes > IO_SIZE_4K_TO_32K_MASK)
		io_range = IO_SIZE_4K_TO_32K;
	else
		io_range = IO_SIZE_0_TO_4K;

	metrics = &blk_metrics[op_type][io_range];

	spin_lock_irqsave(&blk_metrics_lock[op_type][io_range], flags);
	update_metrics(metrics, nr_bytes, in_block, in_driver);
	spin_unlock_irqrestore(&blk_metrics_lock[op_type][io_range], flags);

	if (io_range == IO_SIZE_0_TO_4K || io_range == IO_SIZE_512K_TO_MAX)
		update_lat_metrics(op_type, io_range, in_block, in_driver);
}

static const char *rq_disk_name(const struct request *rq)
{
	if (rq->q && rq->q->disk)
		return rq->q->disk->disk_name;
	if (rq->part && rq->part->bd_disk)
		return rq->part->bd_disk->disk_name;
	return "";
}

static void cb_block_rq_issue(void *ignore, struct request *rq)
{
	if (unlikely(!READ_ONCE(io_metrics_enabled)))
		return;

	rq->io_start_time_ns = ktime_get_ns();

	if (unlikely(READ_ONCE(io_metrics_debug_enabled) || block_rq_issue_enabled)) {
		char rwbs[RWBS_LEN] = {};
		unsigned int nr_bytes = blk_rq_bytes(rq);

		blk_fill_rwbs(rwbs, rq->cmd_flags);
		io_metrics_print("dev:%-6s rwbs:%-4s nr_bytes:%-10u start:%-16llu issue:%-16llu\n",
				 rq_disk_name(rq), rwbs, nr_bytes,
				 rq->start_time_ns, rq->io_start_time_ns);
	}
}

static void print_completion_debug(const struct request *rq, unsigned int nr_bytes,
				   blk_status_t error, u64 complete_time,
				   u64 in_driver, u64 in_block)
{
	char rwbs[RWBS_LEN] = {};

	blk_fill_rwbs(rwbs, rq->cmd_flags);
	io_metrics_print("dev:%-6s rwbs:%-4s nr_bytes:%-10u err:%-3d start:%-16llu issue:%-16llu comp:%-16llu drv:%-10llu blk:%-10llu\n",
			 rq_disk_name(rq), rwbs, nr_bytes, error,
			 rq->start_time_ns, rq->io_start_time_ns, complete_time,
			 in_driver, in_block);
}

static void cb_block_rq_complete(void *ignore, struct request *rq,
				 blk_status_t error, unsigned int nr_bytes)
{
	u64 io_complete_time_ns = ktime_get_ns();
	u64 in_driver;
	u64 in_block;

	if (!nr_bytes || unlikely(!READ_ONCE(io_metrics_enabled)))
		return;

	in_driver = (rq->io_start_time_ns && io_complete_time_ns > rq->io_start_time_ns) ?
		    (io_complete_time_ns - rq->io_start_time_ns) : 0;
	in_block = (rq->start_time_ns && rq->io_start_time_ns > rq->start_time_ns) ?
		   (rq->io_start_time_ns - rq->start_time_ns) : 0;

	if (!error) {
		switch (rq->cmd_flags & REQ_OP_MASK) {
		case REQ_OP_WRITE:
			block_stat_update(rq, OP_WRITE, in_block, in_driver);
			break;
		case REQ_OP_READ:
			block_stat_update(rq, OP_READ, in_block, in_driver);
			break;
		default:
			break;
		}
	}

	if (unlikely(READ_ONCE(io_metrics_debug_enabled) || block_rq_complete_enabled))
		print_completion_debug(rq, nr_bytes, error, io_complete_time_ns,
				       in_driver, in_block);
}

void block_register_tracepoint_probes(void)
{
	int ret;

	ret = register_trace_block_rq_issue(cb_block_rq_issue, NULL);
	if (ret)
		io_metrics_print("register block_rq_issue failed (%d)\n", ret);
	else
		blk_issue_registered = true;

	ret = register_trace_block_rq_complete(cb_block_rq_complete, NULL);
	if (ret)
		io_metrics_print("register block_rq_complete failed (%d)\n", ret);
	else
		blk_complete_registered = true;
}

void block_unregister_tracepoint_probes(void)
{
	if (blk_issue_registered) {
		unregister_trace_block_rq_issue(cb_block_rq_issue, NULL);
		blk_issue_registered = false;
	}
	if (blk_complete_registered) {
		unregister_trace_block_rq_complete(cb_block_rq_complete, NULL);
		blk_complete_registered = false;
	}
}

static int handle_cnt(struct seq_file *m, enum io_op_type op)
{
	unsigned long flags;
	u64 cnt = 0;
	int i;

	for (i = 0; i < IO_SIZE_MAX; i++) {
		spin_lock_irqsave(&blk_metrics_lock[op][i], flags);
		cnt += blk_metrics[op][i].total_cnt;
		spin_unlock_irqrestore(&blk_metrics_lock[op][i], flags);
	}
	seq_printf(m, "%llu\n", cnt);
	return 0;
}

static int handle_avg_size(struct seq_file *m, enum io_op_type op)
{
	u64 total_size = 0, total_cnt = 0;
	unsigned long flags;
	int i;

	for (i = 0; i < IO_SIZE_MAX; i++) {
		spin_lock_irqsave(&blk_metrics_lock[op][i], flags);
		total_size += blk_metrics[op][i].total_size;
		total_cnt += blk_metrics[op][i].total_cnt;
		spin_unlock_irqrestore(&blk_metrics_lock[op][i], flags);
	}
	seq_printf(m, "%llu\n", total_cnt ? (total_size / total_cnt) : 0);
	return 0;
}

static int handle_size_dist(struct seq_file *m, enum io_op_type op)
{
	unsigned long flags;
	int i;

	for (i = 0; i < IO_SIZE_MAX; i++) {
		spin_lock_irqsave(&blk_metrics_lock[op][i], flags);
		seq_printf(m, "%llu,", blk_metrics[op][i].total_cnt);
		spin_unlock_irqrestore(&blk_metrics_lock[op][i], flags);
	}
	seq_putc(m, '\n');
	return 0;
}

static int handle_avg_time(struct seq_file *m, enum io_op_type op)
{
	u64 total_time = 0, total_cnt = 0;
	unsigned long flags;
	int i;

	for (i = 0; i < IO_SIZE_MAX; i++) {
		spin_lock_irqsave(&blk_metrics_lock[op][i], flags);
		total_time += blk_metrics[op][i].layer[IN_BLOCK].elapse_time;
		total_time += blk_metrics[op][i].layer[IN_DRIVER].elapse_time;
		total_cnt += blk_metrics[op][i].total_cnt;
		spin_unlock_irqrestore(&blk_metrics_lock[op][i], flags);
	}
	seq_printf(m, "%llu\n", total_cnt ? (total_time / total_cnt) : 0);
	return 0;
}

static int handle_max_time(struct seq_file *m, enum io_op_type op)
{
	unsigned long flags;
	u64 max_time = 0;
	int i;

	for (i = 0; i < IO_SIZE_MAX; i++) {
		spin_lock_irqsave(&blk_metrics_lock[op][i], flags);
		max_time = max(max_time, blk_metrics[op][i].max_time);
		spin_unlock_irqrestore(&blk_metrics_lock[op][i], flags);
	}
	seq_printf(m, "%llu\n", max_time);
	return 0;
}

static int handle_range_layer_avg(struct seq_file *m, enum io_op_type op,
				  enum io_range range, enum layer_type layer)
{
	unsigned long flags;
	u64 cnt, time;

	spin_lock_irqsave(&blk_metrics_lock[op][range], flags);
	cnt = blk_metrics[op][range].total_cnt;
	time = blk_metrics[op][range].layer[layer].elapse_time;
	spin_unlock_irqrestore(&blk_metrics_lock[op][range], flags);

	seq_printf(m, "%llu\n", cnt ? (time / cnt) : 0);
	return 0;
}

static int handle_range_layer_max(struct seq_file *m, enum io_op_type op,
				  enum io_range range, enum layer_type layer)
{
	unsigned long flags;
	u64 max_time;

	spin_lock_irqsave(&blk_metrics_lock[op][range], flags);
	max_time = blk_metrics[op][range].layer[layer].max_time;
	spin_unlock_irqrestore(&blk_metrics_lock[op][range], flags);

	seq_printf(m, "%llu\n", max_time);
	return 0;
}

static int handle_lat_dist(struct seq_file *m, atomic64_t *lat_array)
{
	int i;

	for (i = 0; i <= LAT_500M_TO_MAX; i++)
		seq_printf(m, "%lld,", atomic64_read(&lat_array[i]));
	seq_putc(m, '\n');
	return 0;
}

static int handle_4k_blk_avg_time(struct seq_file *m, enum io_op_type op)
{
	return handle_range_layer_avg(m, op, IO_SIZE_0_TO_4K, IN_BLOCK);
}

static int handle_4k_blk_max_time(struct seq_file *m, enum io_op_type op)
{
	return handle_range_layer_max(m, op, IO_SIZE_0_TO_4K, IN_BLOCK);
}

static int handle_4k_blk_lat_dist(struct seq_file *m, enum io_op_type op)
{
	return handle_lat_dist(m, op == OP_READ ?
			       blk_metrics_lat_read_4k_in_blk :
			       blk_metrics_lat_write_4k_in_blk);
}

static int handle_4k_drv_avg_time(struct seq_file *m, enum io_op_type op)
{
	return handle_range_layer_avg(m, op, IO_SIZE_0_TO_4K, IN_DRIVER);
}

static int handle_4k_drv_max_time(struct seq_file *m, enum io_op_type op)
{
	return handle_range_layer_max(m, op, IO_SIZE_0_TO_4K, IN_DRIVER);
}

static int handle_4k_drv_lat_dist(struct seq_file *m, enum io_op_type op)
{
	return handle_lat_dist(m, op == OP_READ ?
			       blk_metrics_lat_read_4k_in_drv :
			       blk_metrics_lat_write_4k_in_drv);
}

static int handle_512k_blk_avg_time(struct seq_file *m, enum io_op_type op)
{
	return handle_range_layer_avg(m, op, IO_SIZE_512K_TO_MAX, IN_BLOCK);
}

static int handle_512k_blk_max_time(struct seq_file *m, enum io_op_type op)
{
	return handle_range_layer_max(m, op, IO_SIZE_512K_TO_MAX, IN_BLOCK);
}

static int handle_512k_blk_lat_dist(struct seq_file *m, enum io_op_type op)
{
	return handle_lat_dist(m, op == OP_READ ?
			       blk_metrics_lat_read_512k_in_blk :
			       blk_metrics_lat_write_512k_in_blk);
}

static int handle_512k_drv_avg_time(struct seq_file *m, enum io_op_type op)
{
	return handle_range_layer_avg(m, op, IO_SIZE_512K_TO_MAX, IN_DRIVER);
}

static int handle_512k_drv_max_time(struct seq_file *m, enum io_op_type op)
{
	return handle_range_layer_max(m, op, IO_SIZE_512K_TO_MAX, IN_DRIVER);
}

static int handle_512k_drv_lat_dist(struct seq_file *m, enum io_op_type op)
{
	return handle_lat_dist(m, op == OP_READ ?
			       blk_metrics_lat_read_512k_in_drv :
			       blk_metrics_lat_write_512k_in_drv);
}

typedef int (*metric_handler_func)(struct seq_file *, enum io_op_type);

#define BLK_METRIC_ENTRY(n, o, h) { (n), sizeof(n) - 1, (o), (h) }

static const struct {
	const char *name;
	size_t name_len;
	enum io_op_type op;
	metric_handler_func handler;
} blk_metric_maps[] = {
	BLK_METRIC_ENTRY("bio_read_cnt",               OP_READ,  handle_cnt),
	BLK_METRIC_ENTRY("bio_read_avg_size",          OP_READ,  handle_avg_size),
	BLK_METRIC_ENTRY("bio_read_size_dist",         OP_READ,  handle_size_dist),
	BLK_METRIC_ENTRY("bio_read_avg_time",          OP_READ,  handle_avg_time),
	BLK_METRIC_ENTRY("bio_read_max_time",          OP_READ,  handle_max_time),
	BLK_METRIC_ENTRY("bio_read_4k_blk_avg_time",   OP_READ,  handle_4k_blk_avg_time),
	BLK_METRIC_ENTRY("bio_read_4k_blk_max_time",   OP_READ,  handle_4k_blk_max_time),
	BLK_METRIC_ENTRY("bio_read_4k_blk_lat_dist",   OP_READ,  handle_4k_blk_lat_dist),
	BLK_METRIC_ENTRY("bio_read_4k_drv_avg_time",   OP_READ,  handle_4k_drv_avg_time),
	BLK_METRIC_ENTRY("bio_read_4k_drv_max_time",   OP_READ,  handle_4k_drv_max_time),
	BLK_METRIC_ENTRY("bio_read_4k_drv_lat_dist",   OP_READ,  handle_4k_drv_lat_dist),
	BLK_METRIC_ENTRY("bio_read_512k_blk_avg_time", OP_READ,  handle_512k_blk_avg_time),
	BLK_METRIC_ENTRY("bio_read_512k_blk_max_time", OP_READ,  handle_512k_blk_max_time),
	BLK_METRIC_ENTRY("bio_read_512k_blk_lat_dist", OP_READ,  handle_512k_blk_lat_dist),
	BLK_METRIC_ENTRY("bio_read_512k_drv_avg_time", OP_READ,  handle_512k_drv_avg_time),
	BLK_METRIC_ENTRY("bio_read_512k_drv_max_time", OP_READ,  handle_512k_drv_max_time),
	BLK_METRIC_ENTRY("bio_read_512k_drv_lat_dist", OP_READ,  handle_512k_drv_lat_dist),

	BLK_METRIC_ENTRY("bio_write_cnt",               OP_WRITE, handle_cnt),
	BLK_METRIC_ENTRY("bio_write_avg_size",          OP_WRITE, handle_avg_size),
	BLK_METRIC_ENTRY("bio_write_size_dist",         OP_WRITE, handle_size_dist),
	BLK_METRIC_ENTRY("bio_write_avg_time",          OP_WRITE, handle_avg_time),
	BLK_METRIC_ENTRY("bio_write_max_time",          OP_WRITE, handle_max_time),
	BLK_METRIC_ENTRY("bio_write_4k_blk_avg_time",   OP_WRITE, handle_4k_blk_avg_time),
	BLK_METRIC_ENTRY("bio_write_4k_blk_max_time",   OP_WRITE, handle_4k_blk_max_time),
	BLK_METRIC_ENTRY("bio_write_4k_blk_lat_dist",   OP_WRITE, handle_4k_blk_lat_dist),
	BLK_METRIC_ENTRY("bio_write_4k_drv_avg_time",   OP_WRITE, handle_4k_drv_avg_time),
	BLK_METRIC_ENTRY("bio_write_4k_drv_max_time",   OP_WRITE, handle_4k_drv_max_time),
	BLK_METRIC_ENTRY("bio_write_4k_drv_lat_dist",   OP_WRITE, handle_4k_drv_lat_dist),
	BLK_METRIC_ENTRY("bio_write_512k_blk_avg_time", OP_WRITE, handle_512k_blk_avg_time),
	BLK_METRIC_ENTRY("bio_write_512k_blk_max_time", OP_WRITE, handle_512k_blk_max_time),
	BLK_METRIC_ENTRY("bio_write_512k_blk_lat_dist", OP_WRITE, handle_512k_blk_lat_dist),
	BLK_METRIC_ENTRY("bio_write_512k_drv_avg_time", OP_WRITE, handle_512k_drv_avg_time),
	BLK_METRIC_ENTRY("bio_write_512k_drv_max_time", OP_WRITE, handle_512k_drv_max_time),
	BLK_METRIC_ENTRY("bio_write_512k_drv_lat_dist", OP_WRITE, handle_512k_drv_lat_dist),
	{ NULL, 0, OP_MAX, NULL }
};

static int get_metric_value(struct seq_file *seq, const char *metric_name)
{
	size_t metric_name_len = strlen(metric_name);
	int i;

	for (i = 0; blk_metric_maps[i].name; i++) {
		if (metric_name_len != blk_metric_maps[i].name_len)
			continue;

		if (strncmp(metric_name, blk_metric_maps[i].name, metric_name_len) == 0)
			return blk_metric_maps[i].handler(seq, blk_metric_maps[i].op);
	}
	io_metrics_print("unknown metric: %s\n", metric_name);
	return -EINVAL;
}

static int block_metrics_proc_show(struct seq_file *m, void *data)
{
	struct file *file = m->private;
	const char *node_name;

	if (unlikely(!READ_ONCE(io_metrics_enabled))) {
		seq_printf(m, "io_metrics_enabled not set to 1:%d\n",
			   READ_ONCE(io_metrics_enabled));
		return 0;
	}

	if (!file)
		return -EINVAL;

	if (!file->f_path.dentry || !file->f_path.dentry->d_parent)
		return -ENOENT;

	node_name = file->f_path.dentry->d_iname;
	if (proc_show_enabled || unlikely(READ_ONCE(io_metrics_debug_enabled))) {
		io_metrics_print("%s(%d) read %s/%s\n",
				 current->comm, current->pid,
				 file->f_path.dentry->d_parent->d_iname,
				 node_name);
	}
	return get_metric_value(m, node_name);
}

int block_metrics_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, block_metrics_proc_show, file);
}

static void reset_lat_array(atomic64_t *arr)
{
	int i;

	for (i = 0; i <= LAT_500M_TO_MAX; i++)
		atomic64_set(&arr[i], 0);
}

void block_metrics_reset(void)
{
	unsigned long flags;
	int op, size;

	for (op = 0; op < OP_MAX; op++) {
		for (size = 0; size < IO_SIZE_MAX; size++) {
			spin_lock_irqsave(&blk_metrics_lock[op][size], flags);
			memset(&blk_metrics[op][size], 0, sizeof(struct blk_metrics_struct));
			spin_unlock_irqrestore(&blk_metrics_lock[op][size], flags);
		}
	}

	reset_lat_array(blk_metrics_lat_read_4k_in_blk);
	reset_lat_array(blk_metrics_lat_read_4k_in_drv);
	reset_lat_array(blk_metrics_lat_write_4k_in_blk);
	reset_lat_array(blk_metrics_lat_write_4k_in_drv);
	reset_lat_array(blk_metrics_lat_read_512k_in_blk);
	reset_lat_array(blk_metrics_lat_read_512k_in_drv);
	reset_lat_array(blk_metrics_lat_write_512k_in_blk);
	reset_lat_array(blk_metrics_lat_write_512k_in_drv);
}

void block_metrics_init(void)
{
	int op, size;

	for (op = 0; op < OP_MAX; op++) {
		for (size = 0; size < IO_SIZE_MAX; size++)
			spin_lock_init(&blk_metrics_lock[op][size]);
	}
	block_metrics_reset();
}
