// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS UX memory optimization (ux page pool) for SM8250 Linux 6.18.
 *
 * Uses built-in __alloc_frozen_pages_noprof()/prep_new_page() and the shared
 * <linux/oplus_sched_assist.h> bridge without mm_osvelte or kallsyms lookups.
 *
 * Copyright (C) 2020-2025 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "uxmem_opt: " fmt

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/gfp.h>
#include <linux/hardirq.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/oplus_sched_assist.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/rt.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <linux/vmstat.h>
#include <linux/wait.h>
#include <trace/hooks/mm.h>

#include "mm/internal.h"
#include "uxmem_opt.h"

#define UX_PAGE_POOL_NAME		"ux_page_pool_fillthread"
#define MAX_UXMEM_POOL_ALLOC_RETRIES	5
#define PARA_BUF_LEN			512
#define ANDROID_CAMERA_UID		KUIDT_INIT(1047)
#define OPLUS_CAMERA_UID		KUIDT_INIT(10198)

static const unsigned int orders[] = { 0, 1 };
#define NUM_ORDERS ARRAY_SIZE(orders)

/*
 * Default pool watermarks:
 *   movable:   64 MiB order-0, 0 MiB order-1
 *   unmovable: 32 MiB order-0, 8 MiB order-1
 */
static unsigned int page_pool_nr_pages[NUM_ORDERS][POOL_MIGRATETYPE_TYPES_SIZE] = {
	{ (SZ_32M >> PAGE_SHIFT), (SZ_64M >> PAGE_SHIFT) },
	{ (SZ_8M >> PAGE_SHIFT), 0 },
};

static struct ux_page_pool *pools[NUM_ORDERS][POOL_MIGRATETYPE_TYPES_SIZE];
static struct task_struct *ux_page_pool_tsk;
static struct proc_dir_entry *ux_page_pool_entry;
static DECLARE_WAIT_QUEUE_HEAD(kworkthread_waitq);
static atomic_t kworkthread_wait_flag = ATOMIC_INIT(0);
static atomic_long_t ux_pool_alloc_fail = ATOMIC_LONG_INIT(0);
static bool ux_page_pool_enabled;
static bool fillthread_enabled;
static bool uxmem_opt_scx_enable;

/* True by default; can be disabled via oplus_bsp_uxmem_opt.enable=0. */
static bool enable = true;
module_param(enable, bool, 0644);
MODULE_PARM_DESC(enable, "Enable OPLUS UX page pool optimization");

static inline bool uxmem_opt_scx_enabled(void)
{
	return READ_ONCE(uxmem_opt_scx_enable) && oplus_hmbird_scx_enabled();
}

static int order_to_index(unsigned int order)
{
	unsigned int i;

	for (i = 0; i < NUM_ORDERS; i++) {
		if (order == orders[i])
			return i;
	}
	return -1;
}

static void page_pool_wakeup_process(void)
{
	if (unlikely(!READ_ONCE(ux_page_pool_enabled)))
		return;

	if (READ_ONCE(fillthread_enabled)) {
		atomic_set(&kworkthread_wait_flag, 1);
		wake_up_interruptible(&kworkthread_waitq);
	}
}

static void set_ux_page_pool_fillthread_cpus(void)
{
	struct cpumask mask;
	struct cpumask max_cluster;
	pg_data_t *pgdat = NODE_DATA(0);
	unsigned int cpu;
	unsigned int max_freq = 0;

	cpumask_clear(&max_cluster);
	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);

		if (!policy)
			continue;

		if (policy->cpuinfo.max_freq >= max_freq) {
			max_freq = policy->cpuinfo.max_freq;
			cpumask_copy(&max_cluster, policy->related_cpus);
		}
		cpufreq_cpu_put(policy);
	}

	cpumask_copy(&mask, cpumask_of_node(pgdat->node_id));
	if (!cpumask_empty(&max_cluster))
		cpumask_andnot(&mask, &mask, &max_cluster);

	if (!cpumask_empty(&mask))
		set_cpus_allowed_ptr(current, &mask);
}

static void page_pool_add(struct ux_page_pool *pool, struct page *page)
{
	unsigned long flags;

	spin_lock_irqsave(&pool->lock, flags);
	list_add_tail(&page->lru, &pool->items);
	WRITE_ONCE(pool->count, pool->count + 1);
	spin_unlock_irqrestore(&pool->lock, flags);
}

static struct page *page_pool_remove(struct ux_page_pool *pool)
{
	struct page *page;
	unsigned long flags;
	bool need_wakeup;

	spin_lock_irqsave(&pool->lock, flags);
	page = list_first_entry_or_null(&pool->items, struct page, lru);
	if (page) {
		WRITE_ONCE(pool->count, pool->count - 1);
		list_del(&page->lru);
	}
	need_wakeup = (pool->count < pool->low) &&
		      !(pool->gfp_mask & __GFP_MOVABLE);
	spin_unlock_irqrestore(&pool->lock, flags);

	if (need_wakeup)
		page_pool_wakeup_process();

	return page;
}

static bool page_pool_fill(struct ux_page_pool *pool)
{
	struct page *page;

	if (!pool)
		return false;

	page = __alloc_frozen_pages_noprof(pool->gfp_mask, pool->order, 0, NULL);
	if (!page)
		return false;

	page_pool_add(pool, page);
	return true;
}

static int ux_page_pool_fillthread(void *p)
{
	unsigned int i;
	int ret;

	if (unlikely(!READ_ONCE(ux_page_pool_enabled)))
		return -EINVAL;

	set_ux_page_pool_fillthread_cpus();

	while (!kthread_should_stop()) {
		ret = wait_event_interruptible(kworkthread_waitq,
					       atomic_read(&kworkthread_wait_flag) == 1 ||
					       kthread_should_stop());
		if (ret < 0 || kthread_should_stop())
			continue;

		atomic_set(&kworkthread_wait_flag, 0);

		for (i = 0; i < NUM_ORDERS; i++) {
			struct ux_page_pool *pool =
				pools[i][POOL_MIGRATETYPE_UNMOVABLE];

			if (!pool)
				continue;

			while (!kthread_should_stop() &&
			       READ_ONCE(fillthread_enabled) &&
			       READ_ONCE(pool->count) < READ_ONCE(pool->high)) {
				if (!page_pool_fill(pool))
					msleep_interruptible(20);
			}
		}
	}

	return 0;
}

static struct ux_page_pool *ux_page_pool_create(gfp_t gfp_mask,
						unsigned int order,
						unsigned int nr_pages,
						int migratetype)
{
	struct ux_page_pool *pool;

	pool = kmalloc(sizeof(*pool), GFP_KERNEL);
	if (!pool)
		return ERR_PTR(-ENOMEM);

	pool->gfp_mask = gfp_mask;
	pool->order = order;
	pool->count = 0;
	pool->high = nr_pages >> order;
	pool->low = pool->high / 2;
	INIT_LIST_HEAD(&pool->items);
	spin_lock_init(&pool->lock);

	pr_info("create pool order:%u migratetype:%d low:%d high:%d\n",
		pool->order, migratetype, pool->low, pool->high);
	return pool;
}

static struct page *ux_page_pool_alloc_pages(unsigned int order,
					     int migratetype)
{
	struct page *page = NULL;
	struct ux_page_pool *pool;
	int retries = 0;
	int pool_migratetype;
	int order_ind = order_to_index(order);

	if (unlikely(!READ_ONCE(ux_page_pool_enabled)) || order_ind < 0)
		return NULL;

	if (migratetype < 0 || migratetype > MIGRATE_MOVABLE)
		return NULL;

	pool_migratetype = (migratetype == MIGRATE_MOVABLE) ?
		POOL_MIGRATETYPE_MOVABLE : POOL_MIGRATETYPE_UNMOVABLE;

	pool = pools[order_ind][pool_migratetype];
	if (!pool)
		return NULL;

	do {
		page = page_pool_remove(pool);
		if (page)
			return page;
	} while (retries++ < MAX_UXMEM_POOL_ALLOC_RETRIES);

	atomic_long_inc(&ux_pool_alloc_fail);
	return NULL;
}

static bool ux_page_pool_refill(struct page *page, unsigned int order,
				int page_migratetype)
{
	struct ux_page_pool *pool;
	int order_ind = order_to_index(order);
	int pool_migratetype;

	if (unlikely(!READ_ONCE(ux_page_pool_enabled)) || order_ind < 0)
		return false;

	if (page_migratetype < 0 || page_migratetype > MIGRATE_MOVABLE)
		return false;

	pool_migratetype = (page_migratetype == MIGRATE_MOVABLE) ?
		POOL_MIGRATETYPE_MOVABLE : POOL_MIGRATETYPE_UNMOVABLE;

	pool = pools[order_ind][pool_migratetype];
	if (!pool)
		return false;

	if (READ_ONCE(pool->count) >= READ_ONCE(pool->high))
		return false;

	page_pool_add(pool, page);
	return true;
}

static int update_uxmem_pool_fill_boost(bool enable_boost)
{
	if (!ux_page_pool_tsk)
		return -ESRCH;

	oplus_hmbird_set_reclaim_boost(ux_page_pool_tsk, enable_boost);
	WRITE_ONCE(uxmem_opt_scx_enable, enable_boost);
	return 0;
}

static ssize_t ux_page_pool_write(struct file *file, const char __user *buff,
				  size_t len, loff_t *ppos)
{
	char kbuf[PARA_BUF_LEN] = { '\0' };
	char *str;
	int pool_migratetype = 0;
	int high_0 = 0;
	int high_1 = 0;
	int ret;
	struct ux_page_pool *pool;
	unsigned long flags;

	if (len == 0 || len > PARA_BUF_LEN - 1)
		return -EINVAL;

	if (copy_from_user(kbuf, buff, len))
		return -EFAULT;
	kbuf[len] = '\0';

	str = strstrip(kbuf);
	if (*str == '\0')
		return -EINVAL;

	if (strstr(str, "fillthread_pause")) {
		WRITE_ONCE(fillthread_enabled, false);
		return len;
	}

	if (strstr(str, "fillthread_resume")) {
		WRITE_ONCE(fillthread_enabled, true);
		page_pool_wakeup_process();
		return len;
	}

	if (strstr(str, "uxmem_opt_scx_enable")) {
		int val;

		ret = sscanf(str, "uxmem_opt_scx_enable %d", &val);
		if (ret != 1 || (val != 0 && val != 1))
			return -EINVAL;

		ret = update_uxmem_pool_fill_boost(!!val);
		if (ret)
			return ret;

		return len;
	}

	ret = sscanf(str, "%d %d %d", &pool_migratetype, &high_0, &high_1);
	if (ret != 3)
		return -EINVAL;

	if (pool_migratetype < 0 ||
	    pool_migratetype >= POOL_MIGRATETYPE_TYPES_SIZE)
		return -EINVAL;

	if (high_0 < 0 || high_0 > 81920 || high_1 < 0 || high_1 > 16384)
		return -EINVAL;

	pool = pools[0][pool_migratetype];
	if (!pool)
		return -EINVAL;
	spin_lock_irqsave(&pool->lock, flags);
	WRITE_ONCE(pool->high, high_0);
	WRITE_ONCE(pool->low, high_0 / 2);
	spin_unlock_irqrestore(&pool->lock, flags);

	pool = pools[1][pool_migratetype];
	if (!pool)
		return -EINVAL;
	spin_lock_irqsave(&pool->lock, flags);
	WRITE_ONCE(pool->high, high_1);
	WRITE_ONCE(pool->low, high_1 / 2);
	spin_unlock_irqrestore(&pool->lock, flags);

	return len;
}

static ssize_t ux_page_pool_read(struct file *file, char __user *buffer,
				 size_t count, loff_t *off)
{
	char kbuf[PARA_BUF_LEN];
	int len = 0;
	unsigned int i;
	int j;

	for (i = 0; i < NUM_ORDERS; i++) {
		for (j = 0; j < POOL_MIGRATETYPE_TYPES_SIZE; j++) {
			struct ux_page_pool *pool = pools[i][j];

			if (!pool)
				continue;
			len += scnprintf(kbuf + len, sizeof(kbuf) - len,
					 "order:%u migratetype:%d low: %d high: %d count:%d.\n",
					 pool->order, j,
					 READ_ONCE(pool->low),
					 READ_ONCE(pool->high),
					 READ_ONCE(pool->count));
		}
	}

	len += scnprintf(kbuf + len, sizeof(kbuf) - len,
			 "page_pool alloc fail count:%ld\n",
			 atomic_long_read(&ux_pool_alloc_fail));
	len += scnprintf(kbuf + len, sizeof(kbuf) - len,
			 "page_pool fillthread status:%s\n",
			 READ_ONCE(fillthread_enabled) ? "running" : "not running");
	len += scnprintf(kbuf + len, sizeof(kbuf) - len,
			 "uxmem_opt_scx_enable:%d\n",
			 READ_ONCE(uxmem_opt_scx_enable) ? 1 : 0);

	return simple_read_from_buffer(buffer, count, off, kbuf, len);
}

static const struct proc_ops ux_page_pool_fops = {
	.proc_write = ux_page_pool_write,
	.proc_read = ux_page_pool_read,
};

static inline bool current_is_key_task(void)
{
	unsigned long im_flag = oplus_get_im_flag(current);

	return test_task_ux(current) || rt_task(current) ||
	       test_bit(IM_FLAG_SURFACEFLINGER, &im_flag) ||
	       test_bit(IM_FLAG_SYSTEMSERVER_PID, &im_flag) ||
	       (current->flags & PF_WQ_WORKER);
}

static inline bool current_is_key_task_scx(bool mmap_locked)
{
	if (!uxmem_opt_scx_enabled())
		return false;

	if (oplus_hmbird_is_key_task(current) &&
	    (uid_eq(current_uid(), OPLUS_CAMERA_UID) ||
	     uid_eq(current_uid(), ANDROID_CAMERA_UID)))
		return true;

	if (mmap_locked &&
	    oplus_hmbird_task_cs_flag_test(current, OPLUS_TASK_CS_FLAG_MMAP_LOCKED))
		return true;

	return false;
}

static void get_page_from_uxmempool(void *data, gfp_t gfp_mask, int order,
				    int alloc_flags, int migratetype,
				    struct page **p_page)
{
	struct page *page;

	if (*p_page)
		return;
	if (gfp_mask & __GFP_DMA32)
		return;
	if (order < 0)
		return;
	if (!current_is_key_task() && !current_is_key_task_scx(true))
		return;

	page = ux_page_pool_alloc_pages(order, migratetype);
	if (!page)
		return;

	prep_new_page(page, order, gfp_mask & ~__GFP_DIRECT_RECLAIM,
		      ALLOC_WMARK_LOW);
	*p_page = page;
}

static void uxmempool_refill(void *data, struct page *page, int order,
			     int migratetype, bool *bypass)
{
	struct zone *zone = page_zone(page);
	unsigned long mark = zone->_watermark[WMARK_LOW];
	long free_pages = zone_page_state(zone, NR_FREE_PAGES);

	if (order < 0)
		return;

	free_pages -= zone->nr_reserved_highatomic;
	if (migratetype <= MIGRATE_MOVABLE &&
	    zone_idx(zone) == ZONE_NORMAL &&
	    free_pages > (long)mark) {
		if (ux_page_pool_refill(page, order, migratetype))
			*bypass = true;
	}
}

static void should_alloc_pages_retry(void *data, gfp_t gfp_mask, int order,
				     int *alloc_flags, int migratetype,
				     struct zone *preferred_zone,
				     struct page **p_page,
				     bool *should_alloc_retry)
{
	if (unlikely(test_task_ux(current)) && !in_interrupt() &&
	    preferred_zone->nr_reserved_highatomic >= (SZ_8M >> PAGE_SHIFT) &&
	    !(*alloc_flags & ALLOC_RESERVES) && !(gfp_mask & __GFP_NORETRY)) {
		*alloc_flags |= ALLOC_NON_BLOCK;
		*should_alloc_retry = true;
	} else {
		*should_alloc_retry = false;
	}
}

static void unreserve_highatomic_bypass(void *data, bool force,
					struct zone *zone,
					bool *skip_unreserve_highatomic)
{
	if (!force && zone->nr_reserved_highatomic <= (SZ_16M >> PAGE_SHIFT))
		*skip_unreserve_highatomic = true;
	else
		*skip_unreserve_highatomic = false;
}

static unsigned long total_pool_pages(void)
{
	unsigned long total = 0;
	unsigned int i;
	int j;

	for (i = 0; i < NUM_ORDERS; i++) {
		for (j = 0; j < POOL_MIGRATETYPE_TYPES_SIZE; j++) {
			struct ux_page_pool *pool = pools[i][j];

			if (pool)
				total += (unsigned long)READ_ONCE(pool->count) << orders[i];
		}
	}

	return total;
}

static void meminfo_adjust(void *data, unsigned long *totalram,
			   unsigned long *freeram)
{
	if (unlikely(!READ_ONCE(ux_page_pool_enabled)))
		return;

	if ((unsigned long)totalram > PAGE_SIZE)
		*freeram += total_pool_pages();
}

static void calc_alloc_flags(void *data, gfp_t gfp_mask,
			     unsigned int *alloc_flags, bool *bypass)
{
	if (current == ux_page_pool_tsk)
		*bypass = true;
}

static void mem_available_adjust(void *data, unsigned long *available)
{
	if (unlikely(!READ_ONCE(ux_page_pool_enabled)))
		return;

	*available += total_pool_pages();
}

static int register_uxmem_opt_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_alloc_pages_reclaim_bypass(get_page_from_uxmempool, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_free_unref_page_bypass(uxmempool_refill, NULL);
	if (ret)
		goto err_reclaim;

	ret = register_trace_android_vh_should_alloc_pages_retry(should_alloc_pages_retry, NULL);
	if (ret)
		goto err_free_unref;

	ret = register_trace_android_vh_unreserve_highatomic_bypass(unreserve_highatomic_bypass,
								    NULL);
	if (ret)
		goto err_retry;

	ret = register_trace_android_vh_si_meminfo_adjust(meminfo_adjust, NULL);
	if (ret)
		goto err_highatomic;

	ret = register_trace_android_vh_calc_alloc_flags(calc_alloc_flags, NULL);
	if (ret)
		goto err_meminfo;

	ret = register_trace_android_vh_si_mem_available_adjust(mem_available_adjust, NULL);
	if (ret)
		goto err_calc;

	return 0;

err_calc:
	unregister_trace_android_vh_calc_alloc_flags(calc_alloc_flags, NULL);
err_meminfo:
	unregister_trace_android_vh_si_meminfo_adjust(meminfo_adjust, NULL);
err_highatomic:
	unregister_trace_android_vh_unreserve_highatomic_bypass(unreserve_highatomic_bypass, NULL);
err_retry:
	unregister_trace_android_vh_should_alloc_pages_retry(should_alloc_pages_retry, NULL);
err_free_unref:
	unregister_trace_android_vh_free_unref_page_bypass(uxmempool_refill, NULL);
err_reclaim:
	unregister_trace_android_vh_alloc_pages_reclaim_bypass(get_page_from_uxmempool, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

static void unregister_uxmem_opt_vendor_hooks(void)
{
	unregister_trace_android_vh_si_mem_available_adjust(mem_available_adjust, NULL);
	unregister_trace_android_vh_calc_alloc_flags(calc_alloc_flags, NULL);
	unregister_trace_android_vh_si_meminfo_adjust(meminfo_adjust, NULL);
	unregister_trace_android_vh_unreserve_highatomic_bypass(unreserve_highatomic_bypass, NULL);
	unregister_trace_android_vh_should_alloc_pages_retry(should_alloc_pages_retry, NULL);
	unregister_trace_android_vh_free_unref_page_bypass(uxmempool_refill, NULL);
	unregister_trace_android_vh_alloc_pages_reclaim_bypass(get_page_from_uxmempool, NULL);
	tracepoint_synchronize_unregister();
}

static void ux_page_pool_destroy(void)
{
	unsigned int i;
	int j;

	WRITE_ONCE(ux_page_pool_enabled, false);
	WRITE_ONCE(fillthread_enabled, false);

	if (ux_page_pool_entry) {
		proc_remove(ux_page_pool_entry);
		ux_page_pool_entry = NULL;
	}

	if (ux_page_pool_tsk) {
		wake_up_interruptible(&kworkthread_waitq);
		kthread_stop(ux_page_pool_tsk);
		ux_page_pool_tsk = NULL;
	}

	for (i = 0; i < NUM_ORDERS; i++) {
		for (j = 0; j < POOL_MIGRATETYPE_TYPES_SIZE; j++) {
			struct ux_page_pool *pool = pools[i][j];
			struct page *page;

			if (!pool)
				continue;

			while ((page = page_pool_remove(pool)) != NULL)
				__free_pages(page, pool->order);

			kfree(pool);
			pools[i][j] = NULL;
		}
	}
}

static int ux_page_pool_init(void)
{
	unsigned int i;
	int ret;

	for (i = 0; i < NUM_ORDERS; i++) {
		struct ux_page_pool *pool;
		gfp_t gfp;

		gfp = (GFP_HIGHUSER | __GFP_ZERO | __GFP_NOWARN | __GFP_NORETRY) & ~__GFP_RECLAIM;

		pool = ux_page_pool_create(gfp, orders[i],
					   page_pool_nr_pages[i][POOL_MIGRATETYPE_UNMOVABLE],
					   POOL_MIGRATETYPE_UNMOVABLE);
		if (IS_ERR(pool)) {
			ret = PTR_ERR(pool);
			goto err_destroy;
		}
		pools[i][POOL_MIGRATETYPE_UNMOVABLE] = pool;

		gfp = (GFP_HIGHUSER_MOVABLE | __GFP_ZERO | __GFP_NOWARN |
		       __GFP_NORETRY) & ~__GFP_RECLAIM;

		pool = ux_page_pool_create(gfp, orders[i],
					   page_pool_nr_pages[i][POOL_MIGRATETYPE_MOVABLE],
					   POOL_MIGRATETYPE_MOVABLE);
		if (IS_ERR(pool)) {
			ret = PTR_ERR(pool);
			goto err_destroy;
		}
		pools[i][POOL_MIGRATETYPE_MOVABLE] = pool;
	}

	WRITE_ONCE(ux_page_pool_enabled, true);

	ux_page_pool_tsk = kthread_run(ux_page_pool_fillthread, NULL,
				       UX_PAGE_POOL_NAME);
	if (IS_ERR(ux_page_pool_tsk)) {
		ret = PTR_ERR(ux_page_pool_tsk);
		ux_page_pool_tsk = NULL;
		pr_err("run %s failed: %d\n", UX_PAGE_POOL_NAME, ret);
		goto err_destroy;
	}
	WRITE_ONCE(fillthread_enabled, true);
	page_pool_wakeup_process();

	/* /proc/oplus_mem is owned by built-in ZRAM on SM8250 6.18. */
	ux_page_pool_entry = proc_create("oplus_mem/ux_page_pool", 0660, NULL,
					 &ux_page_pool_fops);
	if (!ux_page_pool_entry) {
		pr_err("failed to create /proc/oplus_mem/ux_page_pool\n");
		ret = -ENOMEM;
		goto err_destroy;
	}

	return 0;

err_destroy:
	ux_page_pool_destroy();
	return ret;
}

static int __init uxmem_opt_init(void)
{
	int ret;

	if (!enable) {
		pr_info("disabled by module param\n");
		return 0;
	}

	if (IS_ENABLED(CONFIG_PAGE_POISONING)) {
		pr_err("conflict with CONFIG_PAGE_POISONING\n");
		return -EINVAL;
	}

	ret = ux_page_pool_init();
	if (ret)
		return ret;

	ret = register_uxmem_opt_vendor_hooks();
	if (ret) {
		pr_err("register vendor hooks failed: %d\n", ret);
		ux_page_pool_destroy();
		return ret;
	}

	pr_info("init succeed\n");
	return 0;
}

static void __exit uxmem_opt_exit(void)
{
	if (!READ_ONCE(ux_page_pool_enabled))
		return;

	WRITE_ONCE(ux_page_pool_enabled, false);
	unregister_uxmem_opt_vendor_hooks();
	ux_page_pool_destroy();
	pr_info("exit succeed\n");
}

module_init(uxmem_opt_init);
module_exit(uxmem_opt_exit);

MODULE_DESCRIPTION("OPLUS UX memory optimization (ux page pool)");
MODULE_LICENSE("GPL");
