/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2020-2025 Oplus. All rights reserved.
 */

#ifndef _UXMEM_OPT_H
#define _UXMEM_OPT_H

#include <linux/list.h>
#include <linux/spinlock_types.h>
#include <linux/types.h>

enum ux_pool_migratetype {
	POOL_MIGRATETYPE_UNMOVABLE,
	POOL_MIGRATETYPE_MOVABLE,
	POOL_MIGRATETYPE_TYPES_SIZE,
};

struct ux_page_pool {
	int low;
	int high;
	int count;
	struct list_head items;
	spinlock_t lock; /* protects items, count, low, and high */
	unsigned int order;
	gfp_t gfp_mask;
};

#endif /* _UXMEM_OPT_H */
