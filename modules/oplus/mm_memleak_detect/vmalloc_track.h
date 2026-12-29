/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#ifndef _VMALLOC_TRACK_H
#define _VMALLOC_TRACK_H

struct proc_dir_entry;

int create_vmalloc_debug(struct proc_dir_entry *parent);
void vmalloc_debug_exit(void);

#endif /* _VMALLOC_TRACK_H */
