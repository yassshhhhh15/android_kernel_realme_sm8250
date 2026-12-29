/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __IO_METRICS_PROCFS_H__
#define __IO_METRICS_PROCFS_H__

#include "io_metrics_entry.h"

extern bool proc_show_enabled;
int io_metrics_procfs_init(void);
void io_metrics_procfs_exit(void);

#endif /* __IO_METRICS_PROCFS_H__ */
