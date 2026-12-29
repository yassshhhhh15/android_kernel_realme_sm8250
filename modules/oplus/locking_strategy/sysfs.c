// SPDX-License-Identifier: GPL-2.0-only
/*
 * /proc/oplus_locking control and status interface.
 *
 * Copyright (C) 2022-2026 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_locking_strategy: " fmt

#include <linux/errno.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "locking_main.h"

#define OPLUS_LOCKING_PROC_DIR	"oplus_locking"

int thread_info_ctrl;
struct proc_dir_entry *d_oplus_locking;
EXPORT_SYMBOL_GPL(d_oplus_locking);

static ssize_t locking_enable_write(struct file *file, const char __user *buf,
				    size_t count, loff_t *ppos)
{
	char kbuf[32];
	unsigned int val;
	int ret;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;

	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	ret = kstrtouint(strim(kbuf), 0, &val);
	if (ret)
		return ret;

	ret = locking_set_enable(val);
	return ret ? ret : count;
}

static int locking_enable_show(struct seq_file *m, void *v)
{
	seq_printf(m, "0x%x\n", READ_ONCE(g_opt_enable));
	return 0;
}

static int locking_enable_open(struct inode *inode, struct file *file)
{
	return single_open(file, locking_enable_show, inode);
}

static const struct proc_ops locking_enable_ops = {
	.proc_open	= locking_enable_open,
	.proc_write	= locking_enable_write,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t thread_ctrl_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *ppos)
{
	char kbuf[16];
	int err, onoff;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;

	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	err = kstrtoint(strim(kbuf), 0, &onoff);
	if (err)
		return err;

	WRITE_ONCE(thread_info_ctrl, !!onoff);
	return count;
}

static int thread_ctrl_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", READ_ONCE(thread_info_ctrl));
	return 0;
}

static int thread_ctrl_open(struct inode *inode, struct file *file)
{
	return single_open(file, thread_ctrl_show, inode);
}

static const struct proc_ops thread_ctrl_ops = {
	.proc_open	= thread_ctrl_open,
	.proc_write	= thread_ctrl_write,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int stats_show(struct seq_file *m, void *v)
{
	unsigned int en = READ_ONCE(g_opt_enable);

	seq_printf(m, "locking_enable 0x%x\n", en);
	seq_printf(m, "mutex_ux_order %u\n", !!(en & LK_MUTEX_ENABLE));
	seq_printf(m, "rwsem_ux_order %u\n", !!(en & LK_RWSEM_ENABLE));
	seq_printf(m, "futex_ux_order %u\n", !!(en & LK_FUTEX_ENABLE));
	seq_printf(m, "osq_spin_cap %u\n", !!(en & LK_OSQ_ENABLE));
	seq_printf(m, "rwsem_priority %u\n", !!(en & LK_RWSEM_PRIORITY_ENABLE));
	seq_printf(m, "lock_boost %u\n", !!(en & LK_LOCK_BOOST_ENABLE));
	seq_printf(m, "shm_channel %u\n", !!(en & LK_SHM_CHANNEL_ENABLE));
	return 0;
}

static int stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, stats_show, inode);
}

static const struct proc_ops stats_ops = {
	.proc_open	= stats_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int lk_sysfs_init(void)
{
	struct proc_dir_entry *p;

	d_oplus_locking = proc_mkdir(OPLUS_LOCKING_PROC_DIR, NULL);
	if (!d_oplus_locking)
		return -ENOMEM;

	p = proc_create("locking_enable", 0644, d_oplus_locking,
			&locking_enable_ops);
	if (!p)
		goto err_dir;

	p = proc_create("thread_info_ctrl", 0644, d_oplus_locking,
			&thread_ctrl_ops);
	if (!p)
		goto err_enable;

	p = proc_create("stats", 0444, d_oplus_locking, &stats_ops);
	if (!p)
		goto err_ctrl;

	return 0;

err_ctrl:
	remove_proc_entry("thread_info_ctrl", d_oplus_locking);
err_enable:
	remove_proc_entry("locking_enable", d_oplus_locking);
err_dir:
	remove_proc_entry(OPLUS_LOCKING_PROC_DIR, NULL);
	d_oplus_locking = NULL;
	return -ENOMEM;
}

void lk_sysfs_exit(void)
{
	if (!d_oplus_locking)
		return;

	remove_proc_entry("stats", d_oplus_locking);
	remove_proc_entry("thread_info_ctrl", d_oplus_locking);
	remove_proc_entry("locking_enable", d_oplus_locking);
	remove_proc_entry(OPLUS_LOCKING_PROC_DIR, NULL);
	d_oplus_locking = NULL;
}
