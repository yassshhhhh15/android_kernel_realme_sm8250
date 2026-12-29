/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Oplus. All rights reserved.
 */
#ifndef _OPLUS_WAKE_BOOST_H_
#define _OPLUS_WAKE_BOOST_H_

#include <linux/types.h>

struct ctl_table;

#define WAKE_BOOST_DURATION_MIN_MS    1
#define WAKE_BOOST_DURATION_MAX_MS    3000
#define WAKE_BOOST_READ_BUF_SIZE      128

struct task_struct;
u8 wake_boost_consume(struct task_struct *p);

int wake_boost(pid_t waker_tid, u32 duration_ms, u32 max_boost_cnt,
	       pid_t filter_tgid);

int wake_boost_init(void);
void wake_boost_exit(void);

int wake_boost_cfg_handler(const struct ctl_table *table, int write,
			   void *buffer, size_t *lenp, loff_t *ppos);

#endif /* _OPLUS_WAKE_BOOST_H_ */
