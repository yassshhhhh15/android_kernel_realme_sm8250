/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __BLOCK_METRICS_H__
#define __BLOCK_METRICS_H__

#include <linux/fs.h>

#define IO_SIZE_4K_TO_32K_MASK		4096U
#define IO_SIZE_32K_TO_128K_MASK	32768U
#define IO_SIZE_128K_TO_512K_MASK	131072U
#define IO_SIZE_512K_TO_MAX_MASK	524288U

/* IO size buckets */
enum io_range {
	IO_SIZE_0_TO_4K = 0,  /* (0, 4K]      */
	IO_SIZE_4K_TO_32K,    /* (4K, 32K]    */
	IO_SIZE_32K_TO_128K,  /* (32K, 128K]  */
	IO_SIZE_128K_TO_512K, /* (128K, 512K] */
	IO_SIZE_512K_TO_MAX,  /* (512K, +inf) */
	IO_SIZE_MAX
};

enum io_op_type {
	OP_READ = 0,
	OP_WRITE,
	OP_MAX
};

enum layer_type {
	IN_DRIVER = 0, /* Time spent in driver layer */
	IN_BLOCK,      /* Time spent in block layer  */
	LAYER_MAX
};

struct blk_metrics_struct {
	u64 timestamp;
	u64 total_cnt;
	u64 total_size;
	u64 max_time;
	struct {
		u64 elapse_time;
		u64 max_time;
	} layer[LAYER_MAX];
};

extern bool block_rq_issue_enabled;
extern bool block_rq_complete_enabled;
extern struct blk_metrics_struct blk_metrics[OP_MAX][IO_SIZE_MAX];
extern spinlock_t blk_metrics_lock[OP_MAX][IO_SIZE_MAX];

void block_register_tracepoint_probes(void);
void block_unregister_tracepoint_probes(void);
int block_metrics_proc_open(struct inode *inode, struct file *file);
void block_metrics_reset(void);
void block_metrics_init(void);

#endif /* __BLOCK_METRICS_H__ */
