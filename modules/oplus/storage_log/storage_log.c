// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 Oplus. All rights reserved.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/module.h>
#include <linux/err.h>
#include <linux/string.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/math64.h>
#include <linux/sched/clock.h>

#include "storage.h"

#define LOG_BUFFER_SIZE		(1024 * 1024)
#define LOG_LINE_MAX		1024
#define LOG_READ_CHUNK_MAX	4096
#define CLEAR_STORAGE_LOG	"clear storage log"
#define STORAGE_LOG_HEAD	"storage log begin:\n"

struct storage_log_data {
	char *buf; /* ring buffer */
	char scratch[LOG_LINE_MAX];
	loff_t pos;
	size_t len;
	size_t head_len;
	spinlock_t lock;
	struct proc_dir_entry *storage;
	struct proc_dir_entry *buf_log;
};

static struct storage_log_data *log_data;

static size_t format_timestamp(char *buf, size_t size)
{
	u64 ts = local_clock();
	unsigned long rem_nsec = do_div(ts, NSEC_PER_SEC);

	return scnprintf(buf, size, "[%5lu.%06lu] ", (unsigned long)ts, rem_nsec / 1000);
}

static void storage_log_append_locked(const char *buffer, size_t count)
{
	char timestamp[64];
	size_t ts_len;

	if (!count)
		return;

	ts_len = format_timestamp(timestamp, sizeof(timestamp));
	if (ts_len + count >= LOG_BUFFER_SIZE)
		count = LOG_BUFFER_SIZE - ts_len - 1;

	if (log_data->pos + ts_len + count < LOG_BUFFER_SIZE) {
		memcpy(log_data->buf + log_data->pos, timestamp, ts_len);
		log_data->pos += ts_len;
		memcpy(log_data->buf + log_data->pos, buffer, count);
		log_data->pos += count;
	} else {
		memcpy(log_data->buf, timestamp, ts_len);
		memcpy(log_data->buf + ts_len, buffer, count);
		log_data->pos = ts_len + count;
	}
	log_data->len = min_t(size_t, log_data->len + ts_len + count, LOG_BUFFER_SIZE);
}

static ssize_t log_read(struct file *file, char __user *buf,
			size_t count, loff_t *ppos)
{
	unsigned long flags;
	size_t to_copy;
	char *kbuf;

	if (!count)
		return 0;

	to_copy = min_t(size_t, count, LOG_READ_CHUNK_MAX);
	kbuf = kmalloc(to_copy, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	spin_lock_irqsave(&log_data->lock, flags);
	if (*ppos < 0 || (size_t)*ppos >= log_data->len) {
		spin_unlock_irqrestore(&log_data->lock, flags);
		kfree(kbuf);
		return 0;
	}
	to_copy = min_t(size_t, to_copy, log_data->len - (size_t)*ppos);
	memcpy(kbuf, log_data->buf + *ppos, to_copy);
	spin_unlock_irqrestore(&log_data->lock, flags);

	if (copy_to_user(buf, kbuf, to_copy)) {
		kfree(kbuf);
		return -EFAULT;
	}

	*ppos += to_copy;
	kfree(kbuf);
	return to_copy;
}

static ssize_t log_write(struct file *file, const char __user *buf,
			 size_t count, loff_t *pos)
{
	unsigned long flags;
	char *data_buf;

	if (!count)
		return 0;

	if (count > LOG_LINE_MAX) {
		pr_err("storage_log: count(%zu) exceeds max(%d)\n", count, LOG_LINE_MAX);
		return -EINVAL;
	}

	data_buf = memdup_user(buf, count);
	if (IS_ERR(data_buf))
		return PTR_ERR(data_buf);

	pr_debug("storage_log: write count:%zu pos:%lld len:%zu\n",
		 count, (long long)log_data->pos, log_data->len);

	spin_lock_irqsave(&log_data->lock, flags);
	if (count >= strlen(CLEAR_STORAGE_LOG) &&
	    strncmp(CLEAR_STORAGE_LOG, data_buf, strlen(CLEAR_STORAGE_LOG)) == 0) {
		log_data->len = log_data->head_len;
		log_data->pos = log_data->head_len;
		spin_unlock_irqrestore(&log_data->lock, flags);
		kfree(data_buf);
		return count;
	}

	storage_log_append_locked(data_buf, count);
	spin_unlock_irqrestore(&log_data->lock, flags);

	kfree(data_buf);
	return count;
}

static const struct proc_ops log_fops = {
	.proc_read = log_read,
	.proc_write = log_write,
	.proc_lseek = default_llseek,
};

int pr_storage(const char *fmt, ...)
{
	va_list args;
	int count;
	unsigned long flags;

	if (unlikely(!log_data || !log_data->buf))
		return 0;

	spin_lock_irqsave(&log_data->lock, flags);
	va_start(args, fmt);
	count = vscnprintf(log_data->scratch, LOG_LINE_MAX, fmt, args);
	va_end(args);

	if (count > 0)
		storage_log_append_locked(log_data->scratch, count);
	spin_unlock_irqrestore(&log_data->lock, flags);

	return count;
}
EXPORT_SYMBOL_GPL(pr_storage);

static int __init storage_log_init(void)
{
	int ret = -ENOMEM;

	log_data = kzalloc(sizeof(*log_data), GFP_KERNEL);
	if (!log_data)
		return -ENOMEM;

	log_data->head_len = strlen(STORAGE_LOG_HEAD);
	log_data->len = log_data->head_len;
	log_data->pos = log_data->head_len;
	spin_lock_init(&log_data->lock);

	log_data->buf = vmalloc(LOG_BUFFER_SIZE);
	if (!log_data->buf)
		goto err_free_data;
	memcpy(log_data->buf, STORAGE_LOG_HEAD, log_data->head_len);

	log_data->storage = proc_mkdir("storage", NULL);
	if (!log_data->storage)
		goto err_vfree;

	log_data->buf_log = proc_create_data("buf_log", 0644, log_data->storage,
					     &log_fops, log_data);
	if (!log_data->buf_log)
		goto err_remove_proc;

	pr_info("storage_log: initialized\n");
	return 0;

err_remove_proc:
	proc_remove(log_data->storage);
err_vfree:
	vfree(log_data->buf);
err_free_data:
	kfree(log_data);
	log_data = NULL;
	return ret;
}

static void __exit storage_log_exit(void)
{
	if (!log_data)
		return;

	proc_remove(log_data->storage);
	vfree(log_data->buf);
	kfree(log_data);
	log_data = NULL;

	pr_info("storage_log: exited\n");
}

module_init(storage_log_init);
module_exit(storage_log_exit);
MODULE_DESCRIPTION("OPLUS storage ring-buffer log facility");
MODULE_LICENSE("GPL");
