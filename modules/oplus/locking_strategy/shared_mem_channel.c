// SPDX-License-Identifier: GPL-2.0-only
/*
 * Userspace-kernel shared memory channel (/dev/sched_boost) for lock boost.
 *
 * open() is gated behind lk_shm_channel_key (default disabled).
 *
 * Copyright (C) 2025-2026 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_locking_strategy: " fmt

#include <linux/device.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched/task.h>
#include <linux/slab.h>

#include "locking_main.h"
#include "shared_mem_channel.h"

#define SCHED_BOOST_DEVICE_NAME	"sched_boost"

struct sched_boost_ctx {
	struct task_struct *owner;
};

static int sched_boost_major;
static struct class *sched_boost_class;
static struct device *sched_boost_device;
static bool sched_boost_initialized;

static struct page *g_shm_page;
static struct sched_boost_shm *g_shm_vaddr;
static struct sched_boost_ctx *g_proc_ctx;

struct sched_boost_shm *get_proc_shm(void)
{
	return READ_ONCE(g_shm_vaddr);
}
EXPORT_SYMBOL_GPL(get_proc_shm);

static void shm_clear_entries(struct sched_boost_shm *shm)
{
	if (!shm)
		return;

	WRITE_ONCE(shm->flag1, 0);
	WRITE_ONCE(shm->tid1, 0);
	WRITE_ONCE(shm->flag2, 0);
	WRITE_ONCE(shm->tid2, 0);
	WRITE_ONCE(shm->flag3, 0);
	WRITE_ONCE(shm->tid3, 0);
	WRITE_ONCE(shm->timestamp_ns, 0);
}

static int sched_boost_open(struct inode *inode, struct file *file)
{
	struct sched_boost_shm *shm = READ_ONCE(g_shm_vaddr);
	struct sched_boost_ctx *ctx;

	if (!static_branch_unlikely(&lk_shm_channel_key))
		return -ENODEV;

	if (!shm)
		return -ENXIO;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->owner = get_task_struct(current);

	if (cmpxchg(&g_proc_ctx, NULL, ctx) != NULL) {
		put_task_struct(ctx->owner);
		kfree(ctx);
		return -EBUSY;
	}

	shm_clear_entries(shm);
	file->private_data = ctx;
	return 0;
}

static int sched_boost_release(struct inode *inode, struct file *file)
{
	struct sched_boost_ctx *ctx = file->private_data;

	if (!ctx)
		return 0;

	shm_clear_entries(READ_ONCE(g_shm_vaddr));
	cmpxchg(&g_proc_ctx, ctx, NULL);
	put_task_struct(ctx->owner);
	kfree(ctx);
	file->private_data = NULL;
	return 0;
}

static void sched_boost_vma_close(struct vm_area_struct *vma)
{
	struct page *page = vma->vm_private_data;

	if (page)
		put_page(page);
}

static const struct vm_operations_struct sched_boost_vm_ops = {
	.close = sched_boost_vma_close,
};

static int sched_boost_mmap(struct file *file, struct vm_area_struct *vma)
{
	unsigned long size = vma->vm_end - vma->vm_start;
	struct page *page = READ_ONCE(g_shm_page);
	int ret;

	if (!page)
		return -ENXIO;

	if (size != PAGE_SIZE || !(vma->vm_flags & VM_SHARED))
		return -EINVAL;

	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP | VM_DONTCOPY);

	get_page(page);
	vma->vm_private_data = page;
	vma->vm_ops = &sched_boost_vm_ops;

	ret = remap_pfn_range(vma, vma->vm_start, page_to_pfn(page),
			      size, vma->vm_page_prot);
	if (ret) {
		put_page(page);
		vma->vm_private_data = NULL;
		return ret;
	}

	return 0;
}

static const struct file_operations sched_boost_fops = {
	.owner		= THIS_MODULE,
	.open		= sched_boost_open,
	.release	= sched_boost_release,
	.mmap		= sched_boost_mmap,
};

int sched_boost_init(void)
{
	struct sched_boost_shm *shm;
	struct page *page;
	int ret;

	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!page)
		return -ENOMEM;

	shm = page_address(page);
	if (!shm) {
		__free_page(page);
		return -ENOMEM;
	}

	shm->version = SCHED_BOOST_VERSION;
	g_shm_page = page;
	WRITE_ONCE(g_shm_vaddr, shm);

	ret = register_chrdev(0, SCHED_BOOST_DEVICE_NAME, &sched_boost_fops);
	if (ret < 0)
		goto err_chrdev;
	sched_boost_major = ret;

	sched_boost_class = class_create(SCHED_BOOST_DEVICE_NAME);
	if (IS_ERR(sched_boost_class)) {
		ret = PTR_ERR(sched_boost_class);
		goto err_class;
	}

	sched_boost_device = device_create(sched_boost_class, NULL,
					   MKDEV(sched_boost_major, 0),
					   NULL, SCHED_BOOST_DEVICE_NAME);
	if (IS_ERR(sched_boost_device)) {
		ret = PTR_ERR(sched_boost_device);
		goto err_device;
	}

	sched_boost_initialized = true;
	return 0;

err_device:
	class_destroy(sched_boost_class);
	sched_boost_class = NULL;
err_class:
	unregister_chrdev(sched_boost_major, SCHED_BOOST_DEVICE_NAME);
	sched_boost_major = 0;
err_chrdev:
	WRITE_ONCE(g_shm_vaddr, NULL);
	__free_page(page);
	g_shm_page = NULL;
	return ret;
}

void sched_boost_exit(void)
{
	if (!sched_boost_initialized)
		return;

	sched_boost_initialized = false;
	device_destroy(sched_boost_class, MKDEV(sched_boost_major, 0));
	sched_boost_device = NULL;
	class_destroy(sched_boost_class);
	sched_boost_class = NULL;
	unregister_chrdev(sched_boost_major, SCHED_BOOST_DEVICE_NAME);
	sched_boost_major = 0;

	WRITE_ONCE(g_shm_vaddr, NULL);
	if (g_shm_page) {
		put_page(g_shm_page);
		g_shm_page = NULL;
	}
}
