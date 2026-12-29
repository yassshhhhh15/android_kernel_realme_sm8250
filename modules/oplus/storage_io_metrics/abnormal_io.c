// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024-2026 Oplus. All rights reserved.
 *
 * Read-only stub on Linux 6.18: direct kernel filp_open/kernel_write dumps
 * and unexported f2fs/ufshcd_command/block_bio_*merge tracepoints are omitted.
 */
#include "io_metrics_entry.h"
#include "abnormal_io.h"

#define DUMP_MINIMUM_INTERVAL	(5 * 60)
#define DUMP_LIMIT_1_DAY	10

atomic_t abnormal_io_enabled = ATOMIC_INIT(0);
bool abnormal_io_trigger;
int abnormal_io_dump_min_interval_s = DUMP_MINIMUM_INTERVAL;
int abnormal_io_dump_limit_1_day = DUMP_LIMIT_1_DAY;

int abnormal_io_dump_to_file(const char *logpath)
{
	return -EOPNOTSUPP;
}

void abnormal_io_init(void)
{
	io_metrics_print_ratelimited("abnormal_io capture unsupported on this kernel\n");
}

void abnormal_io_exit(void)
{
}
