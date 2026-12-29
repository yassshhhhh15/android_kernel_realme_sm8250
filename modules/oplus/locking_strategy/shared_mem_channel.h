/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2025-2026 Oplus. All rights reserved.
 */

#ifndef _SHARED_MEM_CHANNEL_H_
#define _SHARED_MEM_CHANNEL_H_

#include <linux/types.h>

#define SCHED_BOOST_VERSION	1

struct sched_boost_shm {
	__u32 version;
	__u32 reserved;
	__u32 flag1;
	__u32 tid1;
	__u32 flag2;
	__u32 tid2;
	__u32 flag3;
	__u32 tid3;
	__u64 timestamp_ns;
};

struct sched_boost_shm *get_proc_shm(void);
int sched_boost_init(void);
void sched_boost_exit(void);

#endif /* _SHARED_MEM_CHANNEL_H_ */
