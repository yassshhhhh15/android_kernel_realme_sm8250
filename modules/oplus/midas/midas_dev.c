/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (C) 2019-2020 Oplus. All rights reserved.
 */
#define pr_fmt(fmt) KBUILD_MODNAME " %s: " fmt, __func__

#include <linux/energy_model.h>
#include <linux/mm.h>
#include <linux/seq_file.h>
#include <linux/vmalloc.h>
#include "midas_dev.h"

static dev_t midas_devno;
static struct cdev midas_cdev;
static struct class *midas_class;
static struct proc_dir_entry *g_energy_model_proc_dir;

enum midas_em_leaf_type {
	MIDAS_EM_LEAF_CPUS = 0,
	MIDAS_EM_LEAF_FLAGS,
	MIDAS_EM_LEAF_FREQ,
	MIDAS_EM_LEAF_POWER,
	MIDAS_EM_LEAF_COST,
	MIDAS_EM_LEAF_PERFORMANCE,
	MIDAS_EM_LEAF_INEFFICIENT,
};

struct midas_em_leaf_data {
	struct list_head node;
	struct em_perf_domain *pd;
	int ps_idx;
	enum midas_em_leaf_type leaf_type;
};

static LIST_HEAD(g_energy_model_leaf_data_list);
static void midas_energy_model_proc_exit(void);

static int midas_energy_model_leaf_show(struct seq_file *m, void *v)
{
	struct midas_em_leaf_data *leaf = m->private;
	struct em_perf_state *table;

	if (!leaf || !leaf->pd)
		return -EINVAL;

	switch (leaf->leaf_type) {
	case MIDAS_EM_LEAF_CPUS:
		seq_printf(m, "%*pbl\n", cpumask_pr_args(em_span_cpus(leaf->pd)));
		return 0;
	case MIDAS_EM_LEAF_FLAGS:
		seq_printf(m, "%#lx\n", leaf->pd->flags);
		return 0;
	default:
		break;
	}

	rcu_read_lock();
	table = em_perf_state_from_pd(leaf->pd);
	if (!table) {
		rcu_read_unlock();
		return -ENODATA;
	}
	switch (leaf->leaf_type) {
	case MIDAS_EM_LEAF_FREQ:
		seq_printf(m, "%lu\n", table[leaf->ps_idx].frequency);
		break;
	case MIDAS_EM_LEAF_POWER:
		seq_printf(m, "%lu\n", table[leaf->ps_idx].power);
		break;
	case MIDAS_EM_LEAF_COST:
		seq_printf(m, "%lu\n", table[leaf->ps_idx].cost);
		break;
	case MIDAS_EM_LEAF_PERFORMANCE:
		seq_printf(m, "%lu\n", table[leaf->ps_idx].performance);
		break;
	case MIDAS_EM_LEAF_INEFFICIENT:
		seq_printf(m, "%lu\n", table[leaf->ps_idx].flags);
		break;
	default:
		rcu_read_unlock();
		return -EINVAL;
	}
	rcu_read_unlock();

	return 0;
}

static int midas_energy_model_leaf_open(struct inode *inode, struct file *file)
{
	return single_open(file, midas_energy_model_leaf_show, pde_data(inode));
}

static const struct proc_ops midas_energy_model_leaf_proc_ops = {
	.proc_open = midas_energy_model_leaf_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int midas_energy_model_create_leaf(struct proc_dir_entry *parent,
					  const char *name,
					  struct em_perf_domain *pd,
					  int ps_idx,
					  enum midas_em_leaf_type leaf_type)
{
	struct midas_em_leaf_data *leaf;
	struct proc_dir_entry *entry;

	leaf = kzalloc(sizeof(*leaf), GFP_KERNEL);
	if (!leaf)
		return -ENOMEM;

	leaf->pd = pd;
	leaf->ps_idx = ps_idx;
	leaf->leaf_type = leaf_type;

	entry = proc_create_data(name, 0444, parent,
				 &midas_energy_model_leaf_proc_ops, leaf);
	if (!entry) {
		kfree(leaf);
		return -ENOMEM;
	}

	list_add_tail(&leaf->node, &g_energy_model_leaf_data_list);
	return 0;
}

static int __init midas_energy_model_proc_init(void)
{
	struct em_perf_domain *seen_pds[NR_CPUS];
	int seen_cnt = 0;
	int cpu, i, j;
	int ret = 0;

	/* ZRAM owns the shared parent on SM8250. */
	g_energy_model_proc_dir = proc_mkdir("oplus_mem/energy_model", NULL);
	if (!g_energy_model_proc_dir)
		return -ENOMEM;

	for_each_possible_cpu(cpu) {
		struct em_perf_domain *pd = em_cpu_get(cpu);
		struct em_perf_state *table;
		bool is_known = false;
		int base_cpu;
		char cpu_dir_name[16];
		struct proc_dir_entry *cpu_dir;
		unsigned long *freq_copy;

		if (!pd)
			continue;

		for (j = 0; j < seen_cnt; j++) {
			if (seen_pds[j] == pd) {
				is_known = true;
				break;
			}
		}
		if (is_known)
			continue;

		if (seen_cnt < NR_CPUS)
			seen_pds[seen_cnt++] = pd;

		base_cpu = cpumask_first(em_span_cpus(pd));
		if (base_cpu >= nr_cpu_ids)
			base_cpu = cpu;

		snprintf(cpu_dir_name, sizeof(cpu_dir_name), "cpu%d", base_cpu);
		cpu_dir = proc_mkdir(cpu_dir_name, g_energy_model_proc_dir);
		if (!cpu_dir) {
			ret = -ENOMEM;
			goto err_out;
		}

		ret = midas_energy_model_create_leaf(cpu_dir, "cpus", pd, -1,
						     MIDAS_EM_LEAF_CPUS);
		if (ret)
			goto err_out;

		ret = midas_energy_model_create_leaf(cpu_dir, "flags", pd, -1,
						     MIDAS_EM_LEAF_FLAGS);
		if (ret)
			goto err_out;

		freq_copy = kmalloc_array(pd->nr_perf_states, sizeof(*freq_copy), GFP_KERNEL);
		if (!freq_copy) {
			ret = -ENOMEM;
			goto err_out;
		}

		rcu_read_lock();
		table = em_perf_state_from_pd(pd);
		if (!table) {
			rcu_read_unlock();
			kfree(freq_copy);
			ret = -ENODATA;
			goto err_out;
		}
		for (i = 0; i < pd->nr_perf_states; i++)
			freq_copy[i] = table[i].frequency;
		rcu_read_unlock();

		for (i = 0; i < pd->nr_perf_states; i++) {
			char ps_dir_name[32];
			struct proc_dir_entry *ps_dir;

			snprintf(ps_dir_name, sizeof(ps_dir_name), "ps:%lu",
				 freq_copy[i]);
			ps_dir = proc_mkdir(ps_dir_name, cpu_dir);
			if (!ps_dir) {
				ret = -ENOMEM;
				break;
			}

			ret = midas_energy_model_create_leaf(ps_dir, "frequency", pd, i,
							     MIDAS_EM_LEAF_FREQ);
			if (ret)
				break;
			ret = midas_energy_model_create_leaf(ps_dir, "power", pd, i,
							     MIDAS_EM_LEAF_POWER);
			if (ret)
				break;
			ret = midas_energy_model_create_leaf(ps_dir, "cost", pd, i,
							     MIDAS_EM_LEAF_COST);
			if (ret)
				break;
			ret = midas_energy_model_create_leaf(ps_dir, "performance", pd, i,
							     MIDAS_EM_LEAF_PERFORMANCE);
			if (ret)
				break;
			ret = midas_energy_model_create_leaf(ps_dir, "inefficient", pd, i,
							     MIDAS_EM_LEAF_INEFFICIENT);
			if (ret)
				break;
		}

		kfree(freq_copy);
		if (ret)
			goto err_out;
	}

	if (!seen_cnt) {
		ret = -ENODEV;
		goto err_out;
	}
	return 0;

err_out:
	midas_energy_model_proc_exit();
	return ret;
}

static void midas_energy_model_proc_exit(void)
{
	struct midas_em_leaf_data *leaf, *tmp;

	if (g_energy_model_proc_dir) {
		proc_remove(g_energy_model_proc_dir);
		g_energy_model_proc_dir = NULL;
	}

	list_for_each_entry_safe(leaf, tmp, &g_energy_model_leaf_data_list, node) {
		list_del(&leaf->node);
		kfree(leaf);
	}
}

static int midas_dev_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (vma->vm_pgoff || vma->vm_end - vma->vm_start !=
	    PAGE_ALIGN(sizeof(struct midas_mmap_data)))
		return -EINVAL;
	if (!(vma->vm_flags & VM_MAYSHARE) || vma->vm_flags & (VM_WRITE | VM_EXEC))
		return -EACCES;
	vm_flags_clear(vma, VM_MAYWRITE | VM_MAYEXEC);
	return remap_vmalloc_range(vma, file->private_data, 0);
}

static int midas_dev_open(struct inode *inode, struct file *file)
{
	file->private_data = vmalloc_user(sizeof(struct midas_mmap_data));
	return file->private_data ? 0 : -ENOMEM;
}

static int midas_dev_release(struct inode *inode, struct file *file)
{
	vfree(file->private_data);
	return 0;
}

static const struct file_operations midas_dev_fops = {
	.owner = THIS_MODULE,
	.open = midas_dev_open,
	.release = midas_dev_release,
	.mmap = midas_dev_mmap,
	.unlocked_ioctl = midas_dev_ioctl,
};

int __init midas_dev_init(void)
{
	struct device *dev;
	int ret;

	ret = midas_accounting_init();
	if (ret)
		return ret;
	ret = midas_energy_model_proc_init();
	if (ret)
		goto stop_accounting;
	ret = alloc_chrdev_region(&midas_devno, 0, 1, "midas_dev");
	if (ret)
		goto remove_em;
	midas_class = class_create("midas");
	if (IS_ERR(midas_class)) {
		ret = PTR_ERR(midas_class);
		goto unregister;
	}
	cdev_init(&midas_cdev, &midas_dev_fops);
	midas_cdev.owner = THIS_MODULE;
	ret = cdev_add(&midas_cdev, midas_devno, 1);
	if (ret)
		goto destroy_class;
	dev = device_create(midas_class, NULL, midas_devno, NULL, "midas_dev");
	if (!IS_ERR(dev))
		return 0;

	ret = PTR_ERR(dev);
	cdev_del(&midas_cdev);
destroy_class:
	class_destroy(midas_class);
unregister:
	unregister_chrdev_region(midas_devno, 1);
remove_em:
	midas_energy_model_proc_exit();
stop_accounting:
	midas_accounting_exit();
	return ret;
}

void midas_dev_exit(void)
{
	device_destroy(midas_class, midas_devno);
	cdev_del(&midas_cdev);
	class_destroy(midas_class);
	unregister_chrdev_region(midas_devno, 1);
	midas_energy_model_proc_exit();
	midas_accounting_exit();
}
