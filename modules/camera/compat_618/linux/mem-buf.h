/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAM_COMPAT_618_MEM_BUF_H_
#define _CAM_COMPAT_618_MEM_BUF_H_
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/dma-buf.h>

struct mem_buf_lend_kernel_arg {
	unsigned int nr_acl_entries;
	int *vmids;
	int *perms;
	u32 memparcel_hdl;
	u32 flags;
	u64 label;
};

static inline int mem_buf_lend(struct dma_buf *dmabuf,
			       struct mem_buf_lend_kernel_arg *arg)
{
	return -EOPNOTSUPP;
}
#endif
