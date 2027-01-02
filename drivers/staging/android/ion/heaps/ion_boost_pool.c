// SPDX-License-Identifier: GPL-2.0
/*
 * Fill the page pools of the ION system heap before the camera needs them.
 *
 * The camera HAL of the vendor writes the number of pages that it is about to
 * allocate to /proc/boost_pool/camera and ion_uncached. The 4.19 vendor kernel
 * has separate pools for this, which always hold 192 MB. Here the pages go to
 * the normal pools of the heap, and its shrinker takes back what is not used.
 */

#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "ion_page_pool.h"

#define BOOST_POOL_MAX_PAGES	(SZ_1G >> PAGE_SHIFT)
#define BOOST_POOL_TIMEOUT	(2 * HZ)
#define PAGES_TO_MB(x)		((x) >> (20 - PAGE_SHIFT))

static struct ion_page_pool **boost_pools;
static unsigned int boost_nr_pools;
static struct task_struct *boost_task;

/* The pages that the HAL wants, for cached and for uncached buffers */
static int boost_target[2];

static long boost_nr_pages(void)
{
	long total = 0;
	unsigned int i;

	for (i = 0; i < boost_nr_pools; i++)
		total += ion_page_pool_nr_pages(boost_pools[i]);

	return total;
}

static long boost_wanted(void)
{
	return (long)READ_ONCE(boost_target[0]) + READ_ONCE(boost_target[1]);
}

/* The reclaim of the worker must not empty the pools that it fills */
bool ion_boost_pool_is_filling(void)
{
	return READ_ONCE(boost_task) == current;
}

static void boost_pool_fill(struct work_struct *work)
{
	unsigned long timeout = jiffies + BOOST_POOL_TIMEOUT;
	long limit = min_t(long, BOOST_POOL_MAX_PAGES, si_mem_available() / 4);
	unsigned int i;

	WRITE_ONCE(boost_task, current);
	for (i = 0; i < boost_nr_pools; i++) {
		struct ion_page_pool *pool = boost_pools[i];
		gfp_t gfp = pool->gfp_mask;

		/* Single pages are as fast from the buddy allocator */
		if (!pool->order)
			break;
		/* Reclaim here, so that the camera does not have to */
		if (i)
			gfp |= __GFP_RECLAIM;

		while (boost_nr_pages() < min(boost_wanted(), limit) &&
		       time_before(jiffies, timeout)) {
			struct page *page = alloc_pages(gfp, pool->order);

			if (!page)
				break;
			ion_page_pool_free(pool, page);
			cond_resched();
		}
	}
	WRITE_ONCE(boost_task, NULL);
}
static DECLARE_WORK(boost_pool_work, boost_pool_fill);

static int boost_pool_show(struct seq_file *s, void *unused)
{
	seq_printf(s, "%ldMib, wanted: %ldMib, prefill: %d\n",
		   PAGES_TO_MB(boost_nr_pages()), PAGES_TO_MB(boost_wanted()),
		   !!work_busy(&boost_pool_work));

	return 0;
}

static int boost_pool_open(struct inode *inode, struct file *file)
{
	return single_open(file, boost_pool_show, NULL);
}

/* A number of pages, 0 for the end of the camera and -1 to stop at once */
static ssize_t boost_pool_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	int *target = pde_data(file_inode(file));
	int nr_pages, ret;

	ret = kstrtoint_from_user(buf, count, 0, &nr_pages);
	if (ret)
		return ret;
	if (nr_pages < -1 || nr_pages >= BOOST_POOL_MAX_PAGES)
		return -EINVAL;

	WRITE_ONCE(*target, max(nr_pages, 0));
	if (nr_pages > 0)
		queue_work(system_dfl_wq, &boost_pool_work);

	return count;
}

static const struct proc_ops boost_pool_ops = {
	.proc_open	= boost_pool_open,
	.proc_read	= seq_read,
	.proc_write	= boost_pool_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int boost_pool_stat_show(struct seq_file *s, void *unused)
{
	seq_printf(s, "%ld,%d,%ld\n", PAGES_TO_MB(boost_nr_pages()),
		   !!work_busy(&boost_pool_work), PAGES_TO_MB(si_mem_available()));

	return 0;
}

void __init ion_boost_pool_init(struct ion_page_pool **pools, unsigned int nr_pools)
{
	struct proc_dir_entry *dir;

	boost_pools = pools;
	boost_nr_pools = nr_pools;

	dir = proc_mkdir("boost_pool", NULL);
	if (!dir)
		return;
	proc_create_data("camera", 0666, dir, &boost_pool_ops, &boost_target[0]);
	proc_create_data("ion_uncached", 0666, dir, &boost_pool_ops, &boost_target[1]);
	proc_create_single("camera_stat", 0444, dir, boost_pool_stat_show);
	proc_create_single("ion_uncached_stat", 0444, dir, boost_pool_stat_show);
}
