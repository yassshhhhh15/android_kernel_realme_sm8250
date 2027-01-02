// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS kswapd_opt for SM8250 Linux 6.18: avoid reclaim for high-order
 * allocations that can fall back to smaller ones, and kswapd statistics.
 *
 * The kswapd nice tuning (CONFIG_KSWAPD_NICE) is left out, nothing uses it.
 *
 * Copyright (C) 2023-2025 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "kswapd_opt: " fmt

#include <linux/atomic.h>
#include <linux/jump_label.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#ifdef CONFIG_ALLOC_ADJUST_FLAGS
#include <trace/hooks/iommu.h>
#endif
#if defined(CONFIG_ALLOC_ORDER_STAT) || defined(CONFIG_ALLOC_ADJUST_FLAGS)
#include <trace/hooks/mm.h>
#endif
#ifdef CONFIG_KSWAPS_LOAD_STAT
#include <trace/events/vmscan.h>
#include <trace/hooks/vmscan.h>
#endif

#if defined(CONFIG_ALLOC_ADJUST_FLAGS) || defined(CONFIG_ALLOC_ORDER_STAT) || \
	defined(CONFIG_KSWAPS_LOAD_STAT)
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
#endif

#ifdef CONFIG_ALLOC_ADJUST_FLAGS
static DEFINE_STATIC_KEY_TRUE(alloc_adjust_enable);
static DEFINE_MUTEX(alloc_adjust_lock);
static bool g_alloc_adjust_enabled = true;
static struct proc_dir_entry *alloc_adjust_ctrl_entry;

/* Off by default: a large folio may need compaction before the fallback. */
static bool g_anon_mthp_enabled;
module_param_named(anon_mthp_enabled, g_anon_mthp_enabled, bool, 0644);
MODULE_PARM_DESC(anon_mthp_enabled,
		 "Enable anonymous multi-size THP allocations");

static int alloc_adjust_ctrl_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", READ_ONCE(g_alloc_adjust_enabled));
	return 0;
}

static int alloc_adjust_ctrl_open(struct inode *inode, struct file *file)
{
	return single_open(file, alloc_adjust_ctrl_show, NULL);
}

static ssize_t alloc_adjust_ctrl_write(struct file *file,
				       const char __user *buf,
				       size_t count, loff_t *ppos)
{
	bool enable;
	int ret;

	ret = parse_enable_flag(buf, count, &enable);
	if (ret)
		return ret;

	mutex_lock(&alloc_adjust_lock);
	if (enable != g_alloc_adjust_enabled) {
		WRITE_ONCE(g_alloc_adjust_enabled, enable);
		if (enable)
			static_branch_enable(&alloc_adjust_enable);
		else
			static_branch_disable(&alloc_adjust_enable);
	}
	mutex_unlock(&alloc_adjust_lock);

	return count;
}

static const struct proc_ops proc_alloc_adjust_ctrl_ops = {
	.proc_open = alloc_adjust_ctrl_open,
	.proc_read = seq_read,
	.proc_write = alloc_adjust_ctrl_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* Both callers fall back to smaller orders or to vmalloc. */
static void alloc_adjust_flags(void *data, unsigned int order, gfp_t *flags)
{
	if (!static_branch_likely(&alloc_adjust_enable))
		return;

	if (order > PAGE_ALLOC_COSTLY_ORDER)
		*flags &= ~__GFP_RECLAIM;
}

static void adjust_anon_mthp_orders(void *data, gfp_t *gfp_mask,
				    unsigned long *orders, int *order)
{
	if (READ_ONCE(g_anon_mthp_enabled))
		return;

	*orders = 0;
	*order = 0;
}

static int register_alloc_adjust(void)
{
	int ret;

	ret = register_trace_android_vh_adjust_alloc_flags(alloc_adjust_flags, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_adjust_kvmalloc_flags(alloc_adjust_flags, NULL);
	if (ret)
		goto err_alloc;

	ret = register_trace_android_vh_customize_thp_gfp_orders(
			adjust_anon_mthp_orders, NULL);
	if (ret)
		goto err_kvmalloc;

	return 0;

err_kvmalloc:
	unregister_trace_android_vh_adjust_kvmalloc_flags(alloc_adjust_flags, NULL);
err_alloc:
	unregister_trace_android_vh_adjust_alloc_flags(alloc_adjust_flags, NULL);
	return ret;
}

static void unregister_alloc_adjust(void)
{
	unregister_trace_android_vh_customize_thp_gfp_orders(
			adjust_anon_mthp_orders, NULL);
	unregister_trace_android_vh_adjust_kvmalloc_flags(alloc_adjust_flags, NULL);
	unregister_trace_android_vh_adjust_alloc_flags(alloc_adjust_flags, NULL);
}

static int create_alloc_adjust_ctrl_proc(void)
{
	/* /proc/oplus_mem is owned by built-in ZRAM on SM8250 6.18. */
	alloc_adjust_ctrl_entry = proc_create("oplus_mem/alloc_adjust_ctrl",
					      0660, NULL, &proc_alloc_adjust_ctrl_ops);
	if (!alloc_adjust_ctrl_entry) {
		pr_err("failed to create /proc/oplus_mem/alloc_adjust_ctrl\n");
		return -ENOMEM;
	}
	return 0;
}

static void remove_alloc_adjust_ctrl_proc(void)
{
	proc_remove(alloc_adjust_ctrl_entry);
	alloc_adjust_ctrl_entry = NULL;
}
#else
static int register_alloc_adjust(void) { return 0; }
static void unregister_alloc_adjust(void) {}
static int create_alloc_adjust_ctrl_proc(void) { return 0; }
static void remove_alloc_adjust_ctrl_proc(void) {}
#endif /* CONFIG_ALLOC_ADJUST_FLAGS */

#ifdef CONFIG_ALLOC_ORDER_STAT
static DEFINE_STATIC_KEY_FALSE(kswapd_debug);
static DEFINE_MUTEX(kswapd_debug_lock);
static bool g_kswapd_debug;
static atomic64_t alloc_stats[NR_PAGE_ORDERS];
static struct proc_dir_entry *kswapd_debug_entry;
static bool alloc_order_hook_registered;

static int kswapd_debug_show(struct seq_file *m, void *v)
{
	int i;

	if (READ_ONCE(g_kswapd_debug)) {
		seq_puts(m, "order\t count\n");
		for (i = 0; i <= MAX_PAGE_ORDER; i++)
			seq_printf(m, "%d\t %lld\n", i,
				   atomic64_read(&alloc_stats[i]));
	} else {
		seq_puts(m, "0\n");
	}

	return 0;
}

static int kswapd_debug_open(struct inode *inode, struct file *file)
{
	return single_open(file, kswapd_debug_show, NULL);
}

static ssize_t kswapd_debug_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *ppos)
{
	bool enable;
	int ret;

	ret = parse_enable_flag(buf, count, &enable);
	if (ret)
		return ret;

	mutex_lock(&kswapd_debug_lock);
	if (enable != g_kswapd_debug) {
		WRITE_ONCE(g_kswapd_debug, enable);
		if (enable)
			static_branch_enable(&kswapd_debug);
		else
			static_branch_disable(&kswapd_debug);
	}
	mutex_unlock(&kswapd_debug_lock);

	return count;
}

static const struct proc_ops proc_kswapd_debug_ops = {
	.proc_open = kswapd_debug_open,
	.proc_read = seq_read,
	.proc_write = kswapd_debug_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void alloc_order_stat(void *data, gfp_t *gfp_mask, unsigned int order,
			     unsigned long alloc_start, u64 stime,
			     unsigned long did_some_progress,
			     unsigned long pages_reclaimed,
			     int retry_loop_count)
{
	if (!static_branch_unlikely(&kswapd_debug))
		return;

	if ((*gfp_mask & __GFP_KSWAPD_RECLAIM) == 0)
		return;

	if (order > MAX_PAGE_ORDER)
		return;

	atomic64_inc(&alloc_stats[order]);
}

static int register_alloc_pages_slowpath(void)
{
	int ret;

	ret = register_trace_android_vh_alloc_pages_slowpath_end(alloc_order_stat, NULL);
	if (!ret)
		alloc_order_hook_registered = true;
	return ret;
}

static void unregister_alloc_pages_slowpath(void)
{
	if (alloc_order_hook_registered) {
		unregister_trace_android_vh_alloc_pages_slowpath_end(alloc_order_stat, NULL);
		alloc_order_hook_registered = false;
	}
}

static int create_kswapd_debug_proc(void)
{
	/* /proc/oplus_mem is owned by built-in ZRAM on SM8250 6.18. */
	kswapd_debug_entry = proc_create("oplus_mem/kswapd_debug",
					 0660, NULL, &proc_kswapd_debug_ops);
	if (!kswapd_debug_entry) {
		pr_err("failed to create /proc/oplus_mem/kswapd_debug\n");
		return -ENOMEM;
	}
	return 0;
}

static void remove_kswapd_debug_proc(void)
{
	if (kswapd_debug_entry) {
		proc_remove(kswapd_debug_entry);
		kswapd_debug_entry = NULL;
	}
}
#else
static int register_alloc_pages_slowpath(void) { return 0; }
static void unregister_alloc_pages_slowpath(void) {}
static int create_kswapd_debug_proc(void) { return 0; }
static void remove_kswapd_debug_proc(void) {}
#endif /* CONFIG_ALLOC_ORDER_STAT */

#ifdef CONFIG_KSWAPS_LOAD_STAT
#define NS_PER_MS 1000000ULL

static u64 kswapd_start_time[NR_PAGE_ORDERS];
static bool kswapd_start_valid[NR_PAGE_ORDERS];
static atomic64_t kswapd_runtime_sum[NR_PAGE_ORDERS];
static bool g_kswapd_load_stat_enabled;
static DEFINE_STATIC_KEY_FALSE(kswapd_load_stat_enable);
static DEFINE_MUTEX(kswapd_load_stat_lock);
static struct proc_dir_entry *kswapd_load_stat_entry;
static bool kswapd_load_hook_registered;

static void kswapd_load_stat_start(void *data, int nid, int zid, int order)
{
	if (!static_branch_unlikely(&kswapd_load_stat_enable))
		return;

	if (order > MAX_PAGE_ORDER || order < 0)
		return;

	WRITE_ONCE(kswapd_start_time[order], current->stime);
	WRITE_ONCE(kswapd_start_valid[order], true);
}

static void kswapd_load_stat_end(void *data, int nid,
				 unsigned int highest_zoneidx,
				 unsigned int alloc_order,
				 unsigned int reclaim_order)
{
	u64 start, now;

	if (!static_branch_unlikely(&kswapd_load_stat_enable))
		return;

	if (alloc_order > MAX_PAGE_ORDER)
		return;

	if (!READ_ONCE(kswapd_start_valid[alloc_order]))
		return;

	WRITE_ONCE(kswapd_start_valid[alloc_order], false);
	start = READ_ONCE(kswapd_start_time[alloc_order]);
	now = current->stime;
	if (now >= start)
		atomic64_add(now - start, &kswapd_runtime_sum[alloc_order]);
}

static int register_kswapd_load_stat(void)
{
	int ret;

	ret = register_trace_mm_vmscan_kswapd_wake(kswapd_load_stat_start, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_vmscan_kswapd_done(kswapd_load_stat_end, NULL);
	if (ret) {
		unregister_trace_mm_vmscan_kswapd_wake(kswapd_load_stat_start, NULL);
		return ret;
	}

	kswapd_load_hook_registered = true;
	return 0;
}

static void unregister_kswapd_load_stat(void)
{
	if (kswapd_load_hook_registered) {
		unregister_trace_mm_vmscan_kswapd_wake(kswapd_load_stat_start, NULL);
		unregister_trace_android_vh_vmscan_kswapd_done(kswapd_load_stat_end, NULL);
		kswapd_load_hook_registered = false;
	}
}

static int kswapd_load_stat_show(struct seq_file *m, void *p)
{
	int i;

	if (READ_ONCE(g_kswapd_load_stat_enabled)) {
		seq_puts(m, "order\t runtime(ms)\n");
		for (i = 0; i <= MAX_PAGE_ORDER; i++)
			seq_printf(m, "%d\t %llu\n", i,
				   (u64)atomic64_read(&kswapd_runtime_sum[i]) / NS_PER_MS);
	} else {
		seq_puts(m, "0\n");
	}

	return 0;
}

static int kswapd_load_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, kswapd_load_stat_show, NULL);
}

static ssize_t kswapd_load_stat_write(struct file *file, const char __user *buf,
				      size_t count, loff_t *ppos)
{
	bool enable;
	int ret, i;

	ret = parse_enable_flag(buf, count, &enable);
	if (ret)
		return ret;

	mutex_lock(&kswapd_load_stat_lock);
	if (enable != g_kswapd_load_stat_enabled) {
		WRITE_ONCE(g_kswapd_load_stat_enabled, enable);
		if (enable) {
			static_branch_enable(&kswapd_load_stat_enable);
		} else {
			static_branch_disable(&kswapd_load_stat_enable);
			for (i = 0; i < NR_PAGE_ORDERS; i++)
				WRITE_ONCE(kswapd_start_valid[i], false);
		}
	}
	mutex_unlock(&kswapd_load_stat_lock);

	return count;
}

static const struct proc_ops proc_kswapd_load_stat_ops = {
	.proc_open = kswapd_load_stat_open,
	.proc_read = seq_read,
	.proc_write = kswapd_load_stat_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int create_kswapd_load_stat_proc(void)
{
	/* /proc/oplus_mem is owned by built-in ZRAM on SM8250 6.18. */
	kswapd_load_stat_entry = proc_create("oplus_mem/kswapd_load_stat",
					     0660, NULL, &proc_kswapd_load_stat_ops);
	if (!kswapd_load_stat_entry) {
		pr_err("failed to create /proc/oplus_mem/kswapd_load_stat\n");
		return -ENOMEM;
	}
	return 0;
}

static void remove_kswapd_load_stat_proc(void)
{
	if (kswapd_load_stat_entry) {
		proc_remove(kswapd_load_stat_entry);
		kswapd_load_stat_entry = NULL;
	}
}
#else
static int register_kswapd_load_stat(void) { return 0; }
static void unregister_kswapd_load_stat(void) {}
static int create_kswapd_load_stat_proc(void) { return 0; }
static void remove_kswapd_load_stat_proc(void) {}
#endif /* CONFIG_KSWAPS_LOAD_STAT */

static int __init kswapd_opt_init(void)
{
	int ret;

	ret = register_alloc_adjust();
	if (ret) {
		pr_err("alloc_adjust hook register failed: %d\n", ret);
		return ret;
	}

	ret = create_alloc_adjust_ctrl_proc();
	if (ret)
		goto err_unreg_adjust;

	ret = register_alloc_pages_slowpath();
	if (ret) {
		pr_err("alloc_pages_slowpath hook register failed: %d\n", ret);
		goto err_remove_adjust;
	}

	ret = create_kswapd_debug_proc();
	if (ret)
		goto err_unreg_slowpath;

	ret = register_kswapd_load_stat();
	if (ret) {
		pr_err("kswapd_load_stat hook register failed: %d\n", ret);
		goto err_remove_debug;
	}

	ret = create_kswapd_load_stat_proc();
	if (ret)
		goto err_unreg_load_stat;

	pr_info("init done\n");
	return 0;

err_unreg_load_stat:
	unregister_kswapd_load_stat();
err_remove_debug:
	remove_kswapd_debug_proc();
err_unreg_slowpath:
	unregister_alloc_pages_slowpath();
err_remove_adjust:
	remove_alloc_adjust_ctrl_proc();
err_unreg_adjust:
	unregister_alloc_adjust();
	tracepoint_synchronize_unregister();
	return ret;
}

static void __exit kswapd_opt_exit(void)
{
	remove_kswapd_load_stat_proc();
	remove_kswapd_debug_proc();
	unregister_kswapd_load_stat();
	unregister_alloc_pages_slowpath();
	remove_alloc_adjust_ctrl_proc();
	unregister_alloc_adjust();
	tracepoint_synchronize_unregister();
	pr_info("exit\n");
}

module_init(kswapd_opt_init);
module_exit(kswapd_opt_exit);

MODULE_DESCRIPTION("OPLUS kswapd load reduction and statistics");
MODULE_LICENSE("GPL");
