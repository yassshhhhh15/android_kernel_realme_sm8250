/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2020 Oplus. All rights reserved.
 * Adapted for SM8250 Linux 6.18 out-of-tree module build.
 */

#ifndef _OPLUS_TASK_CPUSTATS_H
#define _OPLUS_TASK_CPUSTATS_H

#include <linux/sched.h>
#include <linux/types.h>

/* 10-second per-CPU ring buffer of tick samples */
#define MAX_CTP_WINDOW		(10 * HZ)
/* 5-second aggregation window on /proc/task_cpustats read */
#define CTP_WINDOW_SZ		5

struct task_cpustat {
	u32 seq;
	u32 gen;
	pid_t pid;
	pid_t tgid;
	unsigned int freq;
	unsigned long begin;
	unsigned long end;
	char comm[TASK_COMM_LEN];
};

struct kernel_task_cpustat {
	unsigned int idx;
	struct task_cpustat cpustat[MAX_CTP_WINDOW];
};

#endif /* _OPLUS_TASK_CPUSTATS_H */
