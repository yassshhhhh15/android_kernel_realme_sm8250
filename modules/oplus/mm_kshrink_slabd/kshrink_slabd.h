/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_MM_KSHRINK_SLABD_H
#define _OPLUS_MM_KSHRINK_SLABD_H

#include <linux/types.h>

struct mem_cgroup;

/* Exported by mm/shrinker.c via EXPORT_SYMBOL_GPL(shrink_slab). */
unsigned long shrink_slab(gfp_t gfp_mask, int nid,
			  struct mem_cgroup *memcg, int priority);

#endif /* _OPLUS_MM_KSHRINK_SLABD_H */
