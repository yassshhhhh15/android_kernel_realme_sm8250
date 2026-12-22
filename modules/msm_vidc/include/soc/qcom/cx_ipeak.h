/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _VIDC_CX_IPEAK_H_
#define _VIDC_CX_IPEAK_H_
#include <linux/types.h>
struct device_node;
struct cx_ipeak_client;
static inline struct cx_ipeak_client *cx_ipeak_register(struct device_node *np, const char *name) { return NULL; }
static inline void cx_ipeak_unregister(struct cx_ipeak_client *cl) {}
static inline int cx_ipeak_update(struct cx_ipeak_client *cl, bool vote) { return 0; }
#endif
