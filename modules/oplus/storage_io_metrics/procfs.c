// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024-2026 Oplus. All rights reserved.
 */
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/seq_file.h>
#include <linux/dcache.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/moduleparam.h>

#include "procfs.h"
#include "block_metrics.h"
#include "ufs_metrics.h"
#include "abnormal_io.h"

#define STORAGE_DIR_NODE		"oplus_storage"
#define IO_METRICS_DIR_NODE		"io_metrics"
#define IO_METRICS_STAT_DIR_NODE	"forever"
#define IO_METRICS_CONTROL_DIR_NODE	"control"
#define DUMP_PATH_LEN			1024
#define LABEL_BUF_LEN			50
#define TOP_APP_MONITOR_BUF_LEN		256

static char abnormal_io_dump_path[DUMP_PATH_LEN];
static DEFINE_MUTEX(dump_path_lock);

bool proc_show_enabled = true;
module_param(proc_show_enabled, bool, 0644);
MODULE_PARM_DESC(proc_show_enabled, "Log procfs reads");

static char label_buf[LABEL_BUF_LEN] = "common";
static DEFINE_MUTEX(label_lock);

static char top_app_monitor_buf[TOP_APP_MONITOR_BUF_LEN];
static DEFINE_MUTEX(top_app_monitor_lock);

static struct proc_dir_entry *storage_procfs;
static struct proc_dir_entry *io_metrics_procfs;
static struct proc_dir_entry *io_metrics_stat_procfs;
static struct proc_dir_entry *io_metrics_control_procfs;

#define CREATE_IO_METRICS_CONTROL_NODE(__name) \
	proc_create(#__name, 0644, io_metrics_control_procfs, &__name##_proc_fops)

#define DEFINE_IO_METRICS_CONTROL(__name)				\
static int __name##_open(struct inode *inode, struct file *file)	\
{									\
	return single_open(file, __name##_show, file);			\
}									\
									\
static const struct proc_ops __name##_proc_fops = {			\
	.proc_open    = __name##_open,					\
	.proc_read    = seq_read,					\
	.proc_write   = __name##_write,					\
	.proc_lseek   = seq_lseek,					\
	.proc_release = single_release,					\
}

static const struct proc_ops block_metrics_proc_fops = {
	.proc_open    = block_metrics_proc_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static const struct proc_ops ufs_metrics_proc_fops = {
	.proc_open    = ufs_metrics_proc_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

#ifdef CONFIG_OPLUS_FEATURE_STORAGE_IOLATENCY_STATS
static const struct proc_ops io_latency_stat_proc_fops = {
	.proc_open    = io_latency_stat_proc_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static const struct proc_ops io_dist_stats_500ms_proc_fops = {
	.proc_open    = io_dist_stats_500ms_proc_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static const struct proc_ops io_dist_stats_2s_proc_fops = {
	.proc_open    = io_dist_stats_2s_proc_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static const struct proc_ops io_dist_stats_5s_proc_fops = {
	.proc_open    = io_dist_stats_5s_proc_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};
#endif /* CONFIG_OPLUS_FEATURE_STORAGE_IOLATENCY_STATS */

static int parse_int_from_user(const char __user *buf, size_t len, int *value)
{
	char buffer[32] = {};

	if (!len)
		return -EINVAL;
	len = min_t(size_t, len, sizeof(buffer) - 1);
	if (copy_from_user(buffer, buf, len))
		return -EFAULT;

	return kstrtoint(strstrip(buffer), 10, value);
}

static int enable_show(struct seq_file *seq_filp, void *data)
{
	struct file *file = seq_filp->private;
	bool val = READ_ONCE(io_metrics_enabled);

	seq_printf(seq_filp, "%d\n", val);
	if (proc_show_enabled || unlikely(READ_ONCE(io_metrics_debug_enabled))) {
		io_metrics_print("%s(%d) read %s/%s: %d\n",
				 current->comm, current->pid,
				 file->f_path.dentry->d_parent->d_iname,
				 file->f_path.dentry->d_iname, val);
	}
	return 0;
}

static ssize_t enable_write(struct file *file, const char __user *buf,
			    size_t len, loff_t *ppos)
{
	int value, ret;

	ret = parse_int_from_user(buf, len, &value);
	if (ret)
		return ret;

	WRITE_ONCE(io_metrics_enabled, !!value);
	io_metrics_print("%s(%d) write %d to %s/%s\n",
			 current->comm, current->pid, value,
			 file->f_path.dentry->d_parent->d_iname,
			 file->f_path.dentry->d_iname);
	*ppos += len;
	return len;
}
DEFINE_IO_METRICS_CONTROL(enable);

static int debug_enable_show(struct seq_file *seq_filp, void *data)
{
	struct file *file = seq_filp->private;
	bool val = READ_ONCE(io_metrics_debug_enabled);

	seq_printf(seq_filp, "%d\n", val);
	if (proc_show_enabled || unlikely(val)) {
		io_metrics_print("%s(%d) read %s/%s: %d\n",
				 current->comm, current->pid,
				 file->f_path.dentry->d_parent->d_iname,
				 file->f_path.dentry->d_iname, val);
	}
	return 0;
}

static ssize_t debug_enable_write(struct file *file, const char __user *buf,
				  size_t len, loff_t *ppos)
{
	int value, ret;

	ret = parse_int_from_user(buf, len, &value);
	if (ret)
		return ret;

	WRITE_ONCE(io_metrics_debug_enabled, !!value);
	io_metrics_print("%s(%d) write %d to %s/%s\n",
			 current->comm, current->pid, value,
			 file->f_path.dentry->d_parent->d_iname,
			 file->f_path.dentry->d_iname);
	*ppos += len;
	return len;
}
DEFINE_IO_METRICS_CONTROL(debug_enable);

static int reset_stat_show(struct seq_file *seq_filp, void *data)
{
	struct file *file = seq_filp->private;

	seq_puts(seq_filp, "0\n");
	if (proc_show_enabled || unlikely(READ_ONCE(io_metrics_debug_enabled))) {
		io_metrics_print("%s(%d) read %s/%s\n",
				 current->comm, current->pid,
				 file->f_path.dentry->d_parent->d_iname,
				 file->f_path.dentry->d_iname);
	}
	return 0;
}

static ssize_t reset_stat_write(struct file *file, const char __user *buf,
				size_t len, loff_t *ppos)
{
	int value, ret;

	ret = parse_int_from_user(buf, len, &value);
	if (ret)
		return ret;

	if (value == 1) {
		io_metrics_print("reset_stat start\n");
		io_metrics_reset();
		mutex_lock(&label_lock);
		strscpy(label_buf, "common", sizeof(label_buf));
		mutex_unlock(&label_lock);
	}

	io_metrics_print("%s(%d) write %d to %s/%s\n",
			 current->comm, current->pid, value,
			 file->f_path.dentry->d_parent->d_iname,
			 file->f_path.dentry->d_iname);
	*ppos += len;
	return len;
}
DEFINE_IO_METRICS_CONTROL(reset_stat);

static int abnormal_io_enabled_show(struct seq_file *seq_filp, void *data)
{
	struct file *file = seq_filp->private;
	int value = atomic_read(&abnormal_io_enabled);

	seq_printf(seq_filp, "%d\n", value);
	if (proc_show_enabled || unlikely(READ_ONCE(io_metrics_debug_enabled))) {
		io_metrics_print("%s(%d) read %s/%s: %d\n",
				 current->comm, current->pid,
				 file->f_path.dentry->d_parent->d_iname,
				 file->f_path.dentry->d_iname, value);
	}
	return 0;
}

static ssize_t abnormal_io_enabled_write(struct file *file, const char __user *buf,
					 size_t len, loff_t *ppos)
{
	int value, ret;

	ret = parse_int_from_user(buf, len, &value);
	if (ret)
		return ret;

	io_metrics_print_ratelimited("abnormal_io capture unsupported on this kernel\n");
	io_metrics_print("%s(%d) write %d to %s/%s\n",
			 current->comm, current->pid, value,
			 file->f_path.dentry->d_parent->d_iname,
			 file->f_path.dentry->d_iname);
	*ppos += len;
	return len;
}
DEFINE_IO_METRICS_CONTROL(abnormal_io_enabled);

static int abnormal_io_trigger_show(struct seq_file *seq_filp, void *data)
{
	seq_printf(seq_filp, "%d\n", abnormal_io_trigger);
	return 0;
}

static ssize_t abnormal_io_trigger_write(struct file *file, const char __user *buf,
					 size_t len, loff_t *ppos)
{
	int value, ret;

	ret = parse_int_from_user(buf, len, &value);
	if (ret)
		return ret;

	if (value == 1)
		io_metrics_print_ratelimited("abnormal_io dump unsupported on this kernel\n");

	*ppos += len;
	return len;
}
DEFINE_IO_METRICS_CONTROL(abnormal_io_trigger);

static int abnormal_io_dump_min_interval_s_show(struct seq_file *seq_filp, void *data)
{
	seq_printf(seq_filp, "%d\n", READ_ONCE(abnormal_io_dump_min_interval_s));
	return 0;
}

static ssize_t abnormal_io_dump_min_interval_s_write(struct file *file,
						     const char __user *buf,
						     size_t len, loff_t *ppos)
{
	int value, ret;

	ret = parse_int_from_user(buf, len, &value);
	if (ret)
		return ret;

	WRITE_ONCE(abnormal_io_dump_min_interval_s, value);
	*ppos += len;
	return len;
}
DEFINE_IO_METRICS_CONTROL(abnormal_io_dump_min_interval_s);

static int abnormal_io_dump_limit_1_day_show(struct seq_file *seq_filp, void *data)
{
	seq_printf(seq_filp, "%d\n", READ_ONCE(abnormal_io_dump_limit_1_day));
	return 0;
}

static ssize_t abnormal_io_dump_limit_1_day_write(struct file *file,
						  const char __user *buf,
						  size_t len, loff_t *ppos)
{
	int value, ret;

	ret = parse_int_from_user(buf, len, &value);
	if (ret)
		return ret;

	WRITE_ONCE(abnormal_io_dump_limit_1_day, value);
	*ppos += len;
	return len;
}
DEFINE_IO_METRICS_CONTROL(abnormal_io_dump_limit_1_day);

static int abnormal_io_dump_path_show(struct seq_file *seq_filp, void *data)
{
	mutex_lock(&dump_path_lock);
	abnormal_io_dump_path[DUMP_PATH_LEN - 1] = '\0';
	seq_printf(seq_filp, "%s\n", abnormal_io_dump_path);
	mutex_unlock(&dump_path_lock);
	return 0;
}

static ssize_t abnormal_io_dump_path_write(struct file *file, const char __user *buf,
					   size_t len, loff_t *ppos)
{
	static const char suffix[] = "/storage_io.hex";
	size_t max_prefix = DUMP_PATH_LEN - sizeof(suffix);
	char *tmp;

	if (!len || len > max_prefix)
		return -ENAMETOOLONG;

	tmp = memdup_user_nul(buf, len);
	if (IS_ERR(tmp))
		return PTR_ERR(tmp);

	mutex_lock(&dump_path_lock);
	snprintf(abnormal_io_dump_path, DUMP_PATH_LEN, "%s%s", strim(tmp), suffix);
	mutex_unlock(&dump_path_lock);

	kfree(tmp);
	*ppos += len;
	return len;
}
DEFINE_IO_METRICS_CONTROL(abnormal_io_dump_path);

static int label_show(struct seq_file *seq_filp, void *data)
{
	mutex_lock(&label_lock);
	seq_printf(seq_filp, "%s\n", label_buf);
	mutex_unlock(&label_lock);
	return 0;
}

static ssize_t label_write(struct file *file, const char __user *buf,
			   size_t len, loff_t *ppos)
{
	size_t copy_len = min_t(size_t, len, LABEL_BUF_LEN - 1);

	mutex_lock(&label_lock);
	if (copy_from_user(label_buf, buf, copy_len)) {
		mutex_unlock(&label_lock);
		return -EFAULT;
	}
	label_buf[copy_len] = '\0';
	mutex_unlock(&label_lock);

	*ppos += copy_len;
	return copy_len;
}
DEFINE_IO_METRICS_CONTROL(label);

static int top_app_monitor_show(struct seq_file *seq_filp, void *data)
{
	mutex_lock(&top_app_monitor_lock);
	seq_printf(seq_filp, "%s\n", top_app_monitor_buf);
	mutex_unlock(&top_app_monitor_lock);
	return 0;
}

static ssize_t top_app_monitor_write(struct file *file, const char __user *buf,
				     size_t len, loff_t *ppos)
{
	size_t copy_len = min_t(size_t, len, TOP_APP_MONITOR_BUF_LEN - 1);

	mutex_lock(&top_app_monitor_lock);
	if (copy_from_user(top_app_monitor_buf, buf, copy_len)) {
		mutex_unlock(&top_app_monitor_lock);
		return -EFAULT;
	}
	top_app_monitor_buf[copy_len] = '\0';
	mutex_unlock(&top_app_monitor_lock);

	*ppos += copy_len;
	return copy_len;
}
DEFINE_IO_METRICS_CONTROL(top_app_monitor);

enum node_type {
	BLOCK = 0,
	UFS,
};

struct io_metrics_procfs_node_type {
	const char *name;
	enum node_type node_type;
	umode_t mode;
};

static const struct io_metrics_procfs_node_type io_metrics_procfs_node[] = {
	/* block layer */
	{ "bio_read_cnt",                BLOCK, 0444 },
	{ "bio_read_avg_size",           BLOCK, 0444 },
	{ "bio_read_size_dist",          BLOCK, 0444 },
	{ "bio_read_avg_time",           BLOCK, 0444 },
	{ "bio_read_max_time",           BLOCK, 0444 },
	{ "bio_read_4k_blk_avg_time",    BLOCK, 0444 },
	{ "bio_read_4k_blk_max_time",    BLOCK, 0444 },
	{ "bio_read_4k_blk_lat_dist",    BLOCK, 0444 },
	{ "bio_read_4k_drv_avg_time",    BLOCK, 0444 },
	{ "bio_read_4k_drv_max_time",    BLOCK, 0444 },
	{ "bio_read_4k_drv_lat_dist",    BLOCK, 0444 },
	{ "bio_read_512k_blk_avg_time",  BLOCK, 0444 },
	{ "bio_read_512k_blk_max_time",  BLOCK, 0444 },
	{ "bio_read_512k_blk_lat_dist",  BLOCK, 0444 },
	{ "bio_read_512k_drv_avg_time",  BLOCK, 0444 },
	{ "bio_read_512k_drv_max_time",  BLOCK, 0444 },
	{ "bio_read_512k_drv_lat_dist",  BLOCK, 0444 },
	{ "bio_write_cnt",               BLOCK, 0444 },
	{ "bio_write_avg_size",          BLOCK, 0444 },
	{ "bio_write_size_dist",         BLOCK, 0444 },
	{ "bio_write_avg_time",          BLOCK, 0444 },
	{ "bio_write_max_time",          BLOCK, 0444 },
	{ "bio_write_4k_blk_avg_time",   BLOCK, 0444 },
	{ "bio_write_4k_blk_max_time",   BLOCK, 0444 },
	{ "bio_write_4k_blk_lat_dist",   BLOCK, 0444 },
	{ "bio_write_4k_drv_avg_time",   BLOCK, 0444 },
	{ "bio_write_4k_drv_max_time",   BLOCK, 0444 },
	{ "bio_write_4k_drv_lat_dist",   BLOCK, 0444 },
	{ "bio_write_512k_blk_avg_time", BLOCK, 0444 },
	{ "bio_write_512k_blk_max_time", BLOCK, 0444 },
	{ "bio_write_512k_blk_lat_dist", BLOCK, 0444 },
	{ "bio_write_512k_drv_avg_time", BLOCK, 0444 },
	{ "bio_write_512k_drv_max_time", BLOCK, 0444 },
	{ "bio_write_512k_drv_lat_dist", BLOCK, 0444 },
	/* ufs layer */
	{ "ufs_total_read_size_mb",      UFS,   0444 },
	{ "ufs_total_read_time_ms",      UFS,   0444 },
	{ "ufs_total_write_size_mb",     UFS,   0444 },
	{ "ufs_total_write_time_ms",     UFS,   0444 },
	{ "ufs_read_lat_dist",           UFS,   0444 },
	{ "ufs_write_lat_dist",          UFS,   0444 },
	{ NULL, 0, 0 }
};

static int create_proc_directory(const char *name, struct proc_dir_entry *parent,
				 struct proc_dir_entry **dir)
{
	*dir = proc_mkdir(name, parent);
	if (!*dir) {
		io_metrics_print("failed to create procfs directory: %s\n", name);
		return -ENOMEM;
	}
	return 0;
}

static const struct proc_ops *get_proc_ops(enum node_type node_type)
{
	switch (node_type) {
	case BLOCK:
		return &block_metrics_proc_fops;
	case UFS:
		return &ufs_metrics_proc_fops;
	default:
		return NULL;
	}
}

static int create_metrics_node(const struct io_metrics_procfs_node_type *node)
{
	const struct proc_ops *ops = get_proc_ops(node->node_type);

	if (!ops) {
		io_metrics_print("no proc ops for node: %s\n", node->name);
		return -EINVAL;
	}

	if (!proc_create(node->name, node->mode, io_metrics_stat_procfs, ops)) {
		io_metrics_print("failed to create metrics node: %s\n", node->name);
		return -ENOMEM;
	}
	return 0;
}

static int create_all_proc_nodes(void)
{
	int i, ret;

	for (i = 0; io_metrics_procfs_node[i].name; i++) {
		ret = create_metrics_node(&io_metrics_procfs_node[i]);
		if (ret)
			return ret;
	}

	if (!CREATE_IO_METRICS_CONTROL_NODE(enable) ||
	    !CREATE_IO_METRICS_CONTROL_NODE(debug_enable) ||
	    !CREATE_IO_METRICS_CONTROL_NODE(reset_stat) ||
	    !CREATE_IO_METRICS_CONTROL_NODE(abnormal_io_enabled) ||
	    !CREATE_IO_METRICS_CONTROL_NODE(abnormal_io_trigger) ||
	    !CREATE_IO_METRICS_CONTROL_NODE(abnormal_io_dump_min_interval_s) ||
	    !CREATE_IO_METRICS_CONTROL_NODE(abnormal_io_dump_limit_1_day) ||
	    !CREATE_IO_METRICS_CONTROL_NODE(abnormal_io_dump_path) ||
	    !CREATE_IO_METRICS_CONTROL_NODE(label) ||
	    !CREATE_IO_METRICS_CONTROL_NODE(top_app_monitor))
		return -ENOMEM;

	return 0;
}

int io_metrics_procfs_init(void)
{
	int ret;

	ret = create_proc_directory(STORAGE_DIR_NODE, NULL, &storage_procfs);
	if (ret)
		return ret;

	ret = create_proc_directory(IO_METRICS_DIR_NODE, storage_procfs, &io_metrics_procfs);
	if (ret)
		goto err_remove;

	ret = create_proc_directory(IO_METRICS_STAT_DIR_NODE, io_metrics_procfs,
				    &io_metrics_stat_procfs);
	if (ret)
		goto err_remove;

	ret = create_proc_directory(IO_METRICS_CONTROL_DIR_NODE, io_metrics_procfs,
				    &io_metrics_control_procfs);
	if (ret)
		goto err_remove;

#ifdef CONFIG_OPLUS_FEATURE_STORAGE_IOLATENCY_STATS
	if (!proc_create_data("ioLatencyStat", 0444, io_metrics_procfs,
			      &io_latency_stat_proc_fops, NULL) ||
	    !proc_create_data("io_dist_stats_500ms", 0444, io_metrics_procfs,
			      &io_dist_stats_500ms_proc_fops, NULL) ||
	    !proc_create_data("io_dist_stats_2s", 0444, io_metrics_procfs,
			      &io_dist_stats_2s_proc_fops, NULL) ||
	    !proc_create_data("io_dist_stats_5s", 0444, io_metrics_procfs,
			      &io_dist_stats_5s_proc_fops, NULL)) {
		ret = -ENOMEM;
		goto err_remove;
	}
#endif

	ret = create_all_proc_nodes();
	if (ret)
		goto err_remove;

	return 0;

err_remove:
	io_metrics_procfs_exit();
	return ret;
}

void io_metrics_procfs_exit(void)
{
	if (storage_procfs) {
		proc_remove(storage_procfs);
		storage_procfs = NULL;
		io_metrics_procfs = NULL;
		io_metrics_stat_procfs = NULL;
		io_metrics_control_procfs = NULL;
	}
}
