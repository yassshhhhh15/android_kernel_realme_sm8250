// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 *
 * Read-only kmalloc/vmalloc slab usage summary under:
 *   - /proc/oplus_mem/memleak_detect/kmalloc_used
 *   - /proc/oplus_mem/memleak_detect/vmalloc_used
 */

#define pr_fmt(fmt) "oplus_memleak_detect: " fmt

#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <mm/slab.h>
#include "vmalloc_track.h"

#define KMALLOC_USED_LEN 4096

static int kmalloc_debug = 1;
static int vmalloc_debug = 1;
module_param_named(kmalloc_debug, kmalloc_debug, int, 0444);
module_param_named(vmalloc_debug, vmalloc_debug, int, 0444);

static struct proc_dir_entry *kmalloc_used_entry;
static struct proc_dir_entry *memleak_detect_dir;

static __always_inline unsigned int kmalloc_size(unsigned int n)
{
	if (n > 2)
		return 1U << n;

	if (n == 1 && KMALLOC_MIN_SIZE <= 32)
		return 96;

	if (n == 2 && KMALLOC_MIN_SIZE <= 64)
		return 192;

	return 0;
}

static inline int type_to_num(int type)
{
	switch (type) {
	case KMALLOC_NORMAL:
		return 10;
	case KMALLOC_RECLAIM:
		return 20;
#ifdef CONFIG_ZONE_DMA
	case KMALLOC_DMA:
		return 30;
#endif
	default:
		return -1;
	}
}

static unsigned long calculate_kmalloc_slab_size(struct kmem_cache *s)
{
	struct slabinfo sinfo;

	memset(&sinfo, 0, sizeof(sinfo));
	get_slabinfo(s, &sinfo);
	return sinfo.num_objs * s->object_size;
}

static ssize_t kmalloc_used_read(struct file *file, char __user *buffer,
				 size_t count, loff_t *off)
{
	char *kbuf;
	int len = 0;
	int i, type;
	ssize_t ret;

	kbuf = kzalloc(KMALLOC_USED_LEN, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	for (i = 0; i <= KMALLOC_SHIFT_HIGH; i++) {
		for (type = KMALLOC_NORMAL; type < NR_KMALLOC_TYPES; type++) {
			struct kmem_cache *s;
			unsigned long slab_size;
			int type_num;

#ifdef CONFIG_MEMCG
			if (type == KMALLOC_CGROUP)
				continue;
#endif
			type_num = type_to_num(type);
			if (type_num < 0)
				continue;

			s = kmalloc_caches[type][i];
			if (!s)
				continue;

			slab_size = calculate_kmalloc_slab_size(s);
			if (slab_size != 0)
				len += scnprintf(&kbuf[len],
						 KMALLOC_USED_LEN - 1 - len,
						 "%d%-19u %lu\n",
						 type_num, kmalloc_size(i),
						 slab_size >> 10);

			if (len >= KMALLOC_USED_LEN - 1)
				break;
		}
		if (len >= KMALLOC_USED_LEN - 1)
			break;
	}

	if (len > 0 && kbuf[len - 1] != '\n')
		kbuf[len++] = '\n';

	ret = simple_read_from_buffer(buffer, count, off, kbuf, len);
	kfree(kbuf);
	return ret;
}

static const struct proc_ops kmalloc_used_ops = {
	.proc_read	= kmalloc_used_read,
	.proc_lseek	= default_llseek,
};

static int __init create_kmalloc_debug(struct proc_dir_entry *parent)
{
	kmalloc_used_entry = proc_create("kmalloc_used", 0444, parent,
					 &kmalloc_used_ops);
	if (!kmalloc_used_entry) {
		pr_err("create kmalloc_used proc failed\n");
		return -ENOMEM;
	}

	return 0;
}

static void destroy_kmalloc_debug(void)
{
	proc_remove(kmalloc_used_entry);
	kmalloc_used_entry = NULL;
}

static int __init memleak_detect_init(void)
{
	int ret;

	/* ZRAM owns the shared /proc/oplus_mem parent on SM8250. */
	memleak_detect_dir = proc_mkdir("oplus_mem/memleak_detect", NULL);
	if (!memleak_detect_dir) {
		pr_err("create memleak_detect proc failed\n");
		return -ENOMEM;
	}

	if (kmalloc_debug) {
		ret = create_kmalloc_debug(memleak_detect_dir);
		if (ret)
			goto err_remove_dir;
	}

	if (vmalloc_debug) {
		ret = create_vmalloc_debug(memleak_detect_dir);
		if (ret)
			goto err_destroy_kmalloc;
	}

	return 0;

err_destroy_kmalloc:
	if (kmalloc_debug)
		destroy_kmalloc_debug();
err_remove_dir:
	proc_remove(memleak_detect_dir);
	memleak_detect_dir = NULL;
	return ret;
}

static void __exit memleak_detect_exit(void)
{
	if (vmalloc_debug)
		vmalloc_debug_exit();

	if (kmalloc_debug)
		destroy_kmalloc_debug();

	proc_remove(memleak_detect_dir);
	memleak_detect_dir = NULL;
}

module_init(memleak_detect_init);
module_exit(memleak_detect_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS read-only kmalloc and vmalloc usage monitor");
MODULE_IMPORT_NS("MINIDUMP");
