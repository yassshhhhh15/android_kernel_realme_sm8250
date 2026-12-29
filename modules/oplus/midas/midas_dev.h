/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (C) 2019-2020 Oplus. All rights reserved.
 */

#ifndef __MIDAS_DEV_H__
#define __MIDAS_DEV_H__

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/module.h>
#include <trace/hooks/cpufreq.h>
#include <linux/uaccess.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/cred.h>
#include <linux/proc_fs.h>

#define STATE_MAX    300  /* Version 0x100 ABI */
#define CNT_MAX      1024

enum {
	ID_PID = 0,
	ID_TGID,
	ID_UID,
	ID_TOTAL,
};

struct id_entry {
	unsigned int id[ID_TOTAL];
	unsigned int type;
	char pid_name[TASK_COMM_LEN];
	char tgid_name[TASK_COMM_LEN];
	unsigned long long time_in_state[STATE_MAX];
};

struct midas_mmap_data {
	unsigned int cnt;
	struct id_entry entrys[CNT_MAX];
};

static_assert(sizeof(struct id_entry) == 0x990);
static_assert(sizeof(struct midas_mmap_data) == 0x264008);

long midas_dev_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);
int __init midas_accounting_init(void);
void midas_accounting_exit(void);
int __init midas_dev_init(void);
void midas_dev_exit(void);
int __init binder_stats_dev_init(void);
void binder_stats_dev_exit(void);

#endif
