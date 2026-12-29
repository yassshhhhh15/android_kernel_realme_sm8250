/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Sync File validation framework and debug information
 *
 * Copyright (C) 2012 Google, Inc.
 */

#ifndef _OPLUS_SYNC_DEBUG_H
#define _OPLUS_SYNC_DEBUG_H

#include <linux/dma-fence.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/rbtree.h>
#include <linux/spinlock.h>
#include <linux/sync_file.h>
#include <uapi/linux/sync_file.h>

/**
 * struct sync_timeline - sync object
 * @kref:	reference count on timeline
 * @name:	name of the sync_timeline, useful for debugging
 * @context:	dma_fence context id
 * @value:	current signaled timeline counter value
 * @pt_tree:	rbtree of active (unsignaled/errored) sync_pts
 * @pt_list:	list of active (unsignaled/errored) sync_pts
 * @lock:	lock protecting @pt_tree, @pt_list, and @value
 */
struct sync_timeline {
	struct kref		kref;
	char			name[32];

	/* protected by lock */
	u64			context;
	int			value;

	struct rb_root		pt_tree;
	struct list_head	pt_list;
	spinlock_t		lock;
};

static inline struct sync_timeline *dma_fence_parent(struct dma_fence *fence)
{
	return container_of(fence->lock, struct sync_timeline, lock);
}

/**
 * struct sync_pt - sync_pt object
 * @base:	base fence object
 * @link:	link on the sync timeline's list
 * @node:	node in the sync timeline's rbtree
 * @deadline:	the earliest fence deadline hint
 */
struct sync_pt {
	struct dma_fence	base;
	struct list_head	link;
	struct rb_node		node;
	ktime_t			deadline;
};

#endif /* _OPLUS_SYNC_DEBUG_H */
