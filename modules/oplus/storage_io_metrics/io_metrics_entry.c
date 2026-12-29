// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024-2026 Oplus. All rights reserved.
 */
#include "io_metrics_entry.h"
#include "block_metrics.h"
#include "ufs_metrics.h"
#include "procfs.h"
#include "abnormal_io.h"

bool io_metrics_enabled;
bool io_metrics_debug_enabled;

static void io_metrics_register_tracepoints(void)
{
	/*
	 * Active exported probes on Linux 6.18:
	 *  - block_rq_issue / block_rq_complete (block_metrics.c)
	 *  - android_vh_ufs_compl_command (ufs_metrics.c)
	 *
	 * Omitted (unexported core tracepoints or disabled on >= 6.6):
	 *  - f2fs_metrics.c tracepoints (f2fs_submit_*, f2fs_discard, etc.)
	 *  - ufshcd_command, block_bio_frontmerge, block_bio_backmerge
	 */
	block_register_tracepoint_probes();
	ufs_register_tracepoint_probes();
}

static void io_metrics_unregister_tracepoints(void)
{
	block_unregister_tracepoint_probes();
	ufs_unregister_tracepoint_probes();
	tracepoint_synchronize_unregister();
}

void io_metrics_reset(void)
{
	WRITE_ONCE(io_metrics_enabled, false);
	smp_wmb(); /* Ensure writers observe disabled state before reset */

	block_metrics_reset();
	ufs_metrics_reset();

	smp_wmb(); /* Ensure reset completes before re-enabling */
	WRITE_ONCE(io_metrics_enabled, true);
}

static int __init io_metrics_init(void)
{
	int ret;

	io_metrics_print("starting...\n");
	WRITE_ONCE(io_metrics_enabled, false);

	block_metrics_init();
	ufs_metrics_init();
	io_metrics_register_tracepoints();

	ret = io_metrics_procfs_init();
	if (ret) {
		io_metrics_print("io_metrics_procfs_init failed (%d)\n", ret);
		io_metrics_unregister_tracepoints();
		return ret;
	}

	WRITE_ONCE(io_metrics_enabled, true);
	io_metrics_print("started\n");
	return 0;
}

static void __exit io_metrics_exit(void)
{
	WRITE_ONCE(io_metrics_enabled, false);
	io_metrics_procfs_exit();
	io_metrics_unregister_tracepoints();
	io_metrics_print("exited\n");
}

module_init(io_metrics_init);
module_exit(io_metrics_exit);

MODULE_DESCRIPTION("OPLUS read-only storage IO latency and throughput metrics");
MODULE_VERSION("1.0");
MODULE_LICENSE("GPL");
