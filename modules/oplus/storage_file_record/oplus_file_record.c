// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025-2026 Oplus. All rights reserved.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/async.h>
#include <linux/kprobes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <trace/events/filemap.h>

#define PROC_NAME		"io_file_record"
#define MAX_PROCESSES_ENTRY	32
#define TRACING_MARK_BUF_SIZE	256
#define DNAME_SNAPSHOT_LEN	128

typedef int (*tracing_is_on_t)(void);
static tracing_is_on_t tracing_is_on_fn;

#define FOR_EACH_INTEREST(i) \
	for ((i) = 0; (i) < ARRAY_SIZE(interests); (i)++)

static DEFINE_SPINLOCK(node_lock);
static struct proc_dir_entry *file_record_proc;

struct tracepoints_table {
	const char *name;
	void *func;
	struct tracepoint *tp;
	bool init;
};

static void tracing_mark(const char *fmt, ...)
{
	char buf[TRACING_MARK_BUF_SIZE];
	va_list args;

	buf[0] = 'B';
	buf[1] = '|';
	va_start(args, fmt);
	vscnprintf(buf + 2, sizeof(buf) - 2, fmt, args);
	va_end(args);
	trace_puts(buf);

	buf[0] = 'E';
	trace_puts(buf);
}

struct process_entry {
	char *process_name;
	unsigned long repeat_count;
	unsigned long last_ino;
};

static struct process_entry process_table[MAX_PROCESSES_ENTRY];
static int current_index;

static struct process_entry *find_process_entry_locked(const char *name)
{
	int i;

	for (i = 0; i < current_index; i++) {
		if (process_table[i].process_name &&
		    strcmp(process_table[i].process_name, name) == 0)
			return &process_table[i];
	}
	return NULL;
}

static int add_process_entry(const char *name)
{
	struct process_entry *entry;
	unsigned long flags;
	char *dup;

	if (!name || name[0] == '\0' || strlen(name) >= TASK_COMM_LEN)
		return -EINVAL;

	dup = kstrdup(name, GFP_KERNEL);
	if (!dup)
		return -ENOMEM;

	spin_lock_irqsave(&node_lock, flags);
	entry = find_process_entry_locked(name);
	if (entry) {
		spin_unlock_irqrestore(&node_lock, flags);
		kfree(dup);
		return 0;
	}

	if (current_index >= ARRAY_SIZE(process_table)) {
		spin_unlock_irqrestore(&node_lock, flags);
		kfree(dup);
		pr_err("oplus_file_record: process table full, cannot add %s\n", name);
		return -ENOSPC;
	}

	entry = &process_table[current_index++];
	entry->process_name = dup;
	entry->repeat_count = 1;
	entry->last_ino = 0;
	spin_unlock_irqrestore(&node_lock, flags);

	return 0;
}

static void del_process_entry_locked(const char *name)
{
	int i, j;

	for (i = 0; i < current_index; i++) {
		if (process_table[i].process_name &&
		    strcmp(process_table[i].process_name, name) == 0) {
			kfree(process_table[i].process_name);
			for (j = i; j < current_index - 1; j++)
				process_table[j] = process_table[j + 1];

			current_index--;
			process_table[current_index].process_name = NULL;
			process_table[current_index].repeat_count = 0;
			process_table[current_index].last_ino = 0;
			return;
		}
	}
}

static void clear_all_process_entries_locked(void)
{
	int i;

	for (i = 0; i < current_index; i++) {
		kfree(process_table[i].process_name);
		process_table[i].process_name = NULL;
		process_table[i].repeat_count = 0;
		process_table[i].last_ino = 0;
	}
	current_index = 0;
}

static void init_record_process_names(void)
{
	static const char * const process_names[] = {
		"droid.ugc.aweme",
		".ugc.aweme.lite",
		"nmeng.pinduoduo",
		"com.tencent.mm",
		".smile.gifmaker",
		"kuaishou.nebula",
		"id.AlipayGphone",
		"m.taobao.taobao",
		"encent.mobileqq",
		"baidu.searchbox",
		"utonavi.minimap",
		"ngdong.app.mall",
		"com.xingin.xhs",
		"id.article.news",
		"ficationmanager",
		"ndroid.systemui",
		"om.oplus.camera",
		"loros.gallery3d",
		"oloros.launcher",
		"m.heytap.market",
		"ros.filemanager",
		"assistantscreen",
		"ndroid.settings",
		"ndroid.launcher",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(process_names); i++) {
		if (add_process_entry(process_names[i]))
			pr_err("oplus_file_record: failed to add %s\n", process_names[i]);
	}
}

static void put_dentry_async(void *data, async_cookie_t cookie)
{
	struct dentry *dentry = data;

	dput(dentry);
}

static void file_map_track_handler(void *ignore, struct folio *folio)
{
	struct address_space *mapping;
	struct process_entry *entry;
	struct dentry *dentry;
	char name_buf[DNAME_SNAPSHOT_LEN];
	unsigned long repeat_cnt;
	unsigned long flags;
	unsigned long ino;

	if (!tracing_is_on_fn || !tracing_is_on_fn())
		return;

	mapping = folio->mapping;
	if (!mapping || !mapping->host || !mapping->host->i_sb)
		return;

	ino = mapping->host->i_ino;
	if (!ino)
		return;

	spin_lock_irqsave(&node_lock, flags);
	entry = find_process_entry_locked(current->comm);
	if (!entry) {
		spin_unlock_irqrestore(&node_lock, flags);
		return;
	}

	if (ino == entry->last_ino) {
		entry->repeat_count++;
		spin_unlock_irqrestore(&node_lock, flags);
		return;
	}

	entry->last_ino = ino;
	repeat_cnt = entry->repeat_count;
	entry->repeat_count = 1;
	spin_unlock_irqrestore(&node_lock, flags);

	dentry = d_find_alias(mapping->host);
	if (!dentry)
		return;

	spin_lock(&dentry->d_lock);
	strscpy(name_buf, dentry->d_name.name, sizeof(name_buf));
	spin_unlock(&dentry->d_lock);

	tracing_mark("%d|file_record %s order=%u repeat_count=%lu\n",
		     current->tgid, name_buf, folio_order(folio), repeat_cnt);
	async_schedule(put_dentry_async, dentry);
}

static struct tracepoints_table interests[] = {
	{
		.name = "mm_filemap_add_to_page_cache",
		.func = file_map_track_handler,
	},
};

static void lookup_tracepoints(struct tracepoint *tp, void *ignore)
{
	int i;

	FOR_EACH_INTEREST(i) {
		if (strcmp(interests[i].name, tp->name) == 0)
			interests[i].tp = tp;
	}
}

static void uninstall_tracepoints(void)
{
	int i;

	FOR_EACH_INTEREST(i) {
		if (interests[i].init) {
			tracepoint_probe_unregister(interests[i].tp,
						    interests[i].func,
						    NULL);
			interests[i].init = false;
		}
	}
	tracepoint_synchronize_unregister();
}

static int install_tracepoints(void)
{
	int i, ret;

	for_each_kernel_tracepoint(lookup_tracepoints, NULL);
	FOR_EACH_INTEREST(i) {
		if (!interests[i].tp) {
			pr_err("oplus_file_record: tracepoint %s not found\n",
			       interests[i].name);
			uninstall_tracepoints();
			return -ENOENT;
		}

		ret = tracepoint_probe_register(interests[i].tp,
						interests[i].func,
						NULL);
		if (ret) {
			pr_err("oplus_file_record: register %s failed (%d)\n",
			       interests[i].name, ret);
			uninstall_tracepoints();
			return ret;
		}
		interests[i].init = true;
	}

	return 0;
}

static int file_record_proc_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&node_lock, flags);
	for (i = 0; i < current_index; i++) {
		if (process_table[i].process_name)
			seq_printf(m, "%s\n", process_table[i].process_name);
	}
	spin_unlock_irqrestore(&node_lock, flags);

	return 0;
}

static int file_record_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, file_record_proc_show, NULL);
}

static ssize_t file_record_proc_write(struct file *file, const char __user *buf,
				      size_t count, loff_t *ppos)
{
	char *buffer, *cur, *cmd, *name;
	unsigned long flags;
	int ret = 0;

	if (!count || count > PAGE_SIZE)
		return -EINVAL;

	buffer = memdup_user_nul(buf, count);
	if (IS_ERR(buffer))
		return PTR_ERR(buffer);

	cur = strim(buffer);
	cmd = strsep(&cur, " ");
	name = strsep(&cur, " ");

	if (!cmd || !cmd[0]) {
		ret = -EINVAL;
		goto out;
	}

	if (!strcmp(cmd, "-add")) {
		if (!name || !name[0])
			ret = -EINVAL;
		else
			ret = add_process_entry(name);
	} else if (!strcmp(cmd, "-del")) {
		if (!name || !name[0]) {
			ret = -EINVAL;
		} else {
			spin_lock_irqsave(&node_lock, flags);
			del_process_entry_locked(name);
			spin_unlock_irqrestore(&node_lock, flags);
		}
	} else if (!strcmp(cmd, "-clear")) {
		spin_lock_irqsave(&node_lock, flags);
		clear_all_process_entries_locked();
		spin_unlock_irqrestore(&node_lock, flags);
	} else {
		ret = -EINVAL;
	}

out:
	kfree(buffer);
	return ret ? ret : count;
}

static void trace_symbol_init(void)
{
	struct kprobe tracing_is_on_kp = {
		.symbol_name = "tracing_is_on",
	};
	int ret;

	ret = register_kprobe(&tracing_is_on_kp);
	if (ret) {
		pr_err("oplus_file_record: resolve tracing_is_on failed (%d)\n", ret);
		return;
	}
	tracing_is_on_fn = (tracing_is_on_t)tracing_is_on_kp.addr;
	unregister_kprobe(&tracing_is_on_kp);
	pr_info("oplus_file_record: resolved tracing_is_on\n");
}

static const struct proc_ops file_record_proc_fops = {
	.proc_open = file_record_proc_open,
	.proc_read = seq_read,
	.proc_write = file_record_proc_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init oplus_file_record_init(void)
{
	unsigned long flags;
	int ret;

	trace_symbol_init();
	init_record_process_names();

	ret = install_tracepoints();
	if (ret)
		goto err_clear;

	file_record_proc = proc_create(PROC_NAME, 0644, NULL, &file_record_proc_fops);
	if (!file_record_proc) {
		pr_err("oplus_file_record: failed to create /proc/%s\n", PROC_NAME);
		ret = -ENOMEM;
		goto err_uninstall_tp;
	}

	pr_info("oplus_file_record: initialized\n");
	return 0;

err_uninstall_tp:
	uninstall_tracepoints();
	async_synchronize_full();
err_clear:
	spin_lock_irqsave(&node_lock, flags);
	clear_all_process_entries_locked();
	spin_unlock_irqrestore(&node_lock, flags);
	return ret;
}

static void __exit oplus_file_record_exit(void)
{
	unsigned long flags;

	proc_remove(file_record_proc);
	uninstall_tracepoints();
	async_synchronize_full();

	spin_lock_irqsave(&node_lock, flags);
	clear_all_process_entries_locked();
	spin_unlock_irqrestore(&node_lock, flags);

	pr_info("oplus_file_record: exited\n");
}

module_init(oplus_file_record_init);
module_exit(oplus_file_record_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Record page-cache file accesses into ftrace buffer");
