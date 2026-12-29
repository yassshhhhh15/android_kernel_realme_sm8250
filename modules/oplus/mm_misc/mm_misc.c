// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS allocation slowpath latency observability module for SM8250 Linux 6.18.
 *
 * Exposes /proc/oplus_mem/alloc_slowpath_stats (static-key disabled by default)
 * under the /proc/oplus_mem parent directory owned by built-in ZRAM.
 *
 * Copyright (C) 2025-2026 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "mm_misc: " fmt

#include <linux/atomic.h>
#include <linux/compiler_attributes.h>
#include <linux/jiffies.h>
#include <linux/jump_label.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/cputime.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <trace/hooks/mm.h>

#define KBUF_LEN 10

static bool is_digit_str(const char *str)
{
	return str[0] != '\0' && strspn(str, "0123456789") == strlen(str);
}

static int parse_enable_flag(const char __user *buf, size_t count, bool *enabled)
{
	char kbuf[KBUF_LEN] = { 0 };
	char *str;
	int val;

	if (count == 0 || count > KBUF_LEN - 1) {
		pr_warn("input length %zu invalid\n", count);
		return -EINVAL;
	}

	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;

	kbuf[count] = '\0';
	str = strstrip(kbuf);
	if (!is_digit_str(str)) {
		pr_warn("input invalid, not a digit string\n");
		return -EINVAL;
	}

	if (kstrtoint(str, 10, &val)) {
		pr_warn("not a valid number\n");
		return -EINVAL;
	}

	*enabled = !!val;
	return 0;
}

#ifdef CONFIG_ALLOC_SLOWPATH_STAT
static DEFINE_STATIC_KEY_FALSE(g_alloc_slowpath_stats);
static DEFINE_MUTEX(g_alloc_slowpath_lock);
static bool g_alloc_slowpath_stats_enabled;
static bool g_alloc_slowpath_hooks_registered;
static struct proc_dir_entry *g_alloc_slowpath_stats_entry;
static atomic64_t g_slowpath_total_ms;
static atomic64_t g_slowpath_running_ms;

static int alloc_slowpath_stats_show(struct seq_file *m, void *v)
{
	if (READ_ONCE(g_alloc_slowpath_stats_enabled)) {
		seq_printf(m, "slowpath_total_ms: %lld\n",
			   atomic64_read(&g_slowpath_total_ms));
		seq_printf(m, "slowpath_running_ms: %lld\n",
			   atomic64_read(&g_slowpath_running_ms));
	} else {
		seq_puts(m, "0\n");
	}

	return 0;
}

static int alloc_slowpath_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, alloc_slowpath_stats_show, NULL);
}

static ssize_t alloc_slowpath_stats_write(struct file *file,
					  const char __user *buf,
					  size_t count, loff_t *ppos)
{
	bool enable;
	int ret;

	ret = parse_enable_flag(buf, count, &enable);
	if (ret)
		return ret;

	mutex_lock(&g_alloc_slowpath_lock);
	if (enable != g_alloc_slowpath_stats_enabled) {
		WRITE_ONCE(g_alloc_slowpath_stats_enabled, enable);
		if (enable)
			static_branch_enable(&g_alloc_slowpath_stats);
		else
			static_branch_disable(&g_alloc_slowpath_stats);
	}
	mutex_unlock(&g_alloc_slowpath_lock);

	return count;
}

static const struct proc_ops proc_alloc_slowpath_stats_ops = {
	.proc_open = alloc_slowpath_stats_open,
	.proc_read = seq_read,
	.proc_write = alloc_slowpath_stats_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void alloc_slowpath_start(void *data __maybe_unused, u64 *stime)
{
	if (static_branch_unlikely(&g_alloc_slowpath_stats)) {
		u64 utime, st = 0;

		task_cputime(current, &utime, &st);
		/* Keep 0 reserved as sentinel for mid-slowpath enable. */
		*stime = st ? st : 1ULL;
	}
}

static void alloc_slowpath_end(void *data __maybe_unused,
			       gfp_t *gfp_mask __maybe_unused,
			       unsigned int order __maybe_unused,
			       unsigned long alloc_start,
			       u64 stime,
			       unsigned long did_some_progress __maybe_unused,
			       unsigned long pages_reclaimed __maybe_unused,
			       int retry_loop_count __maybe_unused)
{
	u64 utime, stime_end, running, total;

	if (!static_branch_unlikely(&g_alloc_slowpath_stats))
		return;

	/* Skip samples that entered slowpath before stats were enabled. */
	if (!stime)
		return;

	task_cputime(current, &utime, &stime_end);
	if (stime_end >= stime) {
		running = (stime_end - stime) / NSEC_PER_MSEC;
		atomic64_add(running, &g_slowpath_running_ms);
	}
	total = jiffies_to_msecs(jiffies - alloc_start);
	atomic64_add(total, &g_slowpath_total_ms);
}

static int register_alloc_slowpath_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_alloc_pages_slowpath_start(
		alloc_slowpath_start, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_alloc_pages_slowpath_end(
		alloc_slowpath_end, NULL);
	if (ret) {
		unregister_trace_android_vh_alloc_pages_slowpath_start(
			alloc_slowpath_start, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}

	g_alloc_slowpath_hooks_registered = true;
	return 0;
}

static void unregister_alloc_slowpath_hooks(void)
{
	if (g_alloc_slowpath_hooks_registered) {
		unregister_trace_android_vh_alloc_pages_slowpath_start(
			alloc_slowpath_start, NULL);
		unregister_trace_android_vh_alloc_pages_slowpath_end(
			alloc_slowpath_end, NULL);
		g_alloc_slowpath_hooks_registered = false;
	}
}

static int create_alloc_slowpath_stats_proc(void)
{
	/* /proc/oplus_mem is owned by built-in ZRAM on SM8250 6.18. */
	g_alloc_slowpath_stats_entry = proc_create(
		"oplus_mem/alloc_slowpath_stats", 0660, NULL,
		&proc_alloc_slowpath_stats_ops);
	if (!g_alloc_slowpath_stats_entry) {
		pr_err("failed to create /proc/oplus_mem/alloc_slowpath_stats\n");
		return -ENOMEM;
	}

	return 0;
}

static void remove_alloc_slowpath_stats_proc(void)
{
	if (g_alloc_slowpath_stats_entry) {
		proc_remove(g_alloc_slowpath_stats_entry);
		g_alloc_slowpath_stats_entry = NULL;
	}
}
#else
static int register_alloc_slowpath_hooks(void) { return 0; }
static void unregister_alloc_slowpath_hooks(void) {}
static int create_alloc_slowpath_stats_proc(void) { return 0; }
static void remove_alloc_slowpath_stats_proc(void) {}
#endif /* CONFIG_ALLOC_SLOWPATH_STAT */

static int __init mm_misc_init(void)
{
	int ret;

	ret = register_alloc_slowpath_hooks();
	if (ret) {
		pr_err("alloc_slowpath vendor_hook register failed: %d\n", ret);
		return ret;
	}

	ret = create_alloc_slowpath_stats_proc();
	if (ret) {
		unregister_alloc_slowpath_hooks();
		tracepoint_synchronize_unregister();
		return ret;
	}

	pr_info("init done\n");
	return 0;
}

static void __exit mm_misc_exit(void)
{
	remove_alloc_slowpath_stats_proc();
	unregister_alloc_slowpath_hooks();
	tracepoint_synchronize_unregister();
	pr_info("exit\n");
}

module_init(mm_misc_init);
module_exit(mm_misc_exit);

MODULE_DESCRIPTION("OPLUS slowpath allocation latency observability");
MODULE_LICENSE("GPL");
