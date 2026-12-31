// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS MGLRU fault-path folio activation optimization for SM8250 Linux 6.18.
 *
 * Uses built-in lru_gen_caps and oplus_mglru_activate_folio() exports instead
 * of kprobe/kallsyms lookups or duplicated struct cpu_fbatches definitions.
 *
 * Copyright (C) 2020-2025 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "mglru_opt: " fmt

#include <linux/atomic.h>
#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/swap.h>
#include <linux/tracepoint.h>
#include <trace/hooks/mm.h>

static atomic_t mglru_opt_enable = ATOMIC_INIT(0);
static struct proc_dir_entry *mglru_debug_entry;

static void folio_add_lru_folio_activate(void *data, struct folio *folio,
					 bool *bypass)
{
	if (lru_gen_enabled())
		*bypass = true;
}

static void filemap_fault_folio_activate(void *data, struct folio *folio)
{
	if (lru_gen_enabled() && lru_gen_in_fault() &&
	    !(current->flags & PF_MEMALLOC))
		oplus_mglru_activate_folio(folio);
}

static int register_mglru_opt_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_folio_add_lru_folio_activate(folio_add_lru_folio_activate,
								     NULL);
	if (ret) {
		pr_err("register android_vh_folio_add_lru_folio_activate failed: %d\n",
		       ret);
		return ret;
	}

	ret = register_trace_android_vh_filemap_fault_pre_folio_locked(filemap_fault_folio_activate,
								       NULL);
	if (ret) {
		pr_err("register android_vh_filemap_fault_pre_folio_locked failed: %d\n",
		       ret);
		goto err_unreg_add_lru;
	}

	ret = register_trace_android_vh_filemap_folio_mapped(filemap_fault_folio_activate, NULL);
	if (ret) {
		pr_err("register android_vh_filemap_folio_mapped failed: %d\n",
		       ret);
		goto err_unreg_pre_lock;
	}

	return 0;

err_unreg_pre_lock:
	unregister_trace_android_vh_filemap_fault_pre_folio_locked(filemap_fault_folio_activate,
								   NULL);
err_unreg_add_lru:
	unregister_trace_android_vh_folio_add_lru_folio_activate(folio_add_lru_folio_activate,
								 NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

static void unregister_mglru_opt_vendor_hooks(void)
{
	unregister_trace_android_vh_filemap_folio_mapped(filemap_fault_folio_activate, NULL);
	unregister_trace_android_vh_filemap_fault_pre_folio_locked(filemap_fault_folio_activate,
								   NULL);
	unregister_trace_android_vh_folio_add_lru_folio_activate(folio_add_lru_folio_activate,
								 NULL);
	tracepoint_synchronize_unregister();
}

static int mglru_proc_stat_show(struct seq_file *s, void *v)
{
	bool enabled = atomic_read(&mglru_opt_enable) && lru_gen_enabled();

	seq_printf(s, "mglru_opt_enabled %d\n", enabled ? 1 : 0);
	seq_printf(s, "lru_gen_enabled %d\n", lru_gen_enabled() ? 1 : 0);
	return 0;
}

static int __init mglru_opt_init(void)
{
	int ret;

	/* /proc/oplus_mem is owned by built-in ZRAM on SM8250 6.18. */
	mglru_debug_entry = proc_create_single("oplus_mem/mglru_opt_debug",
					       0440, NULL,
					       mglru_proc_stat_show);
	if (!mglru_debug_entry) {
		pr_err("failed to create /proc/oplus_mem/mglru_opt_debug\n");
		return -ENOMEM;
	}

	ret = register_mglru_opt_vendor_hooks();
	if (ret) {
		proc_remove(mglru_debug_entry);
		mglru_debug_entry = NULL;
		return ret;
	}

	atomic_set(&mglru_opt_enable, 1);
	pr_info("init succeed (lru_gen_enabled=%d)\n", lru_gen_enabled() ? 1 : 0);
	return 0;
}

static void __exit mglru_opt_exit(void)
{
	atomic_set(&mglru_opt_enable, 0);
	proc_remove(mglru_debug_entry);
	mglru_debug_entry = NULL;
	unregister_mglru_opt_vendor_hooks();
	pr_info("exit succeed\n");
}

module_init(mglru_opt_init);
module_exit(mglru_opt_exit);

MODULE_DESCRIPTION("OPLUS MGLRU fault-path folio activation optimization");
MODULE_LICENSE("GPL");
