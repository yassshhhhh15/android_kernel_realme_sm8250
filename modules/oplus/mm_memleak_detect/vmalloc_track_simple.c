// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_memleak_detect: " fmt

#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/proc_fs.h>
#include <linux/vmalloc.h>

#include "vmalloc_track.h"

#define KBUF_LEN 64

static struct proc_dir_entry *vmalloc_used_entry;

static ssize_t vmalloc_used_read(struct file *filp, char __user *buff,
				 size_t count, loff_t *off)
{
	char kbuf[KBUF_LEN];
	int len;

	len = scnprintf(kbuf, KBUF_LEN, "%lu\n",
			vmalloc_nr_pages() << (PAGE_SHIFT - 10));
	return simple_read_from_buffer(buff, count, off, kbuf, len);
}

static const struct proc_ops vmalloc_used_fops = {
	.proc_read	= vmalloc_used_read,
	.proc_lseek	= default_llseek,
};

int create_vmalloc_debug(struct proc_dir_entry *parent)
{
	vmalloc_used_entry = proc_create("vmalloc_used", 0444, parent,
					 &vmalloc_used_fops);
	if (!vmalloc_used_entry) {
		pr_err("create vmalloc_used proc failed\n");
		return -ENOMEM;
	}

	return 0;
}

void vmalloc_debug_exit(void)
{
	proc_remove(vmalloc_used_entry);
	vmalloc_used_entry = NULL;
}
