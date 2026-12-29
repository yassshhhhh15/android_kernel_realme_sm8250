// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 *
 * Read-only per-process memory snapshot exposed at /proc/oplus_mem/memory_monitor.
 */

#define pr_fmt(fmt) "oplus_dump_tasks_mem: " fmt

#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/oom.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/clock.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#define JUST_IGNORE		(-1000)
#define MAX_RECORD_TASKS	1024

struct process_mem {
	char comm[TASK_COMM_LEN];
	int pid;
	int ppid;
	short oom_score_adj;
	unsigned long rss;
	unsigned long rssfile;
	unsigned long swapents_ori;
	unsigned int uid;
	unsigned long gl_dev;
};

static DEFINE_MUTEX(filter_lock);
static int show_uid_limit;
static int just_show_one_uid = JUST_IGNORE;
static int just_show_one_pid = JUST_IGNORE;
static struct proc_dir_entry *g_memory_monitor_entry;

/*
 * kgsl_get_stats() is not exported by the SM8250 6.18 core kernel, so per-PID
 * GPU accounting reports 0 here without touching core KGSL code.
 */
static unsigned long get_gpumem_by_pid(pid_t pid)
{
	return 0;
}

static int memory_monitor_show(struct seq_file *m, void *p)
{
	struct process_mem *pmem;
	struct task_struct *tsk;
	unsigned long start, rcu_lock_end, end;
	unsigned long task_lock_start, task_lock_end, task_lock_time = 0;
	unsigned long gpu_read_start, gpu_read_time = 0;
	int uid_limit, one_uid, one_pid;
	int record_tasks = 0;
	int i;

	pmem = kvmalloc_array(MAX_RECORD_TASKS, sizeof(*pmem), GFP_KERNEL);
	if (!pmem)
		return -ENOMEM;

	mutex_lock(&filter_lock);
	uid_limit = show_uid_limit;
	one_uid = just_show_one_uid;
	one_pid = just_show_one_pid;
	mutex_unlock(&filter_lock);

	seq_puts(m, "-------------------------------------------------------\n");
	seq_puts(m, "memory monitor[node_version:2] for ns\n");
	seq_puts(m, "-------------------------------------------------------\n");

	start = sched_clock();
	rcu_read_lock();

	seq_printf(m,
		   "%-24s\t%-24s\t%-24s\t%-24s\t%-24s\t%-24s\t%-24s\t%-24s\t%-24s\t%-18s\n",
		   "task_name", "pid", "uid", "oom_score_adj", "rss",
		   "swapents_ori", "ion", "GL+dev", "rssfile", "ppid");

	for_each_process(tsk) {
		unsigned int uid;

		if (!tsk->signal || (tsk->flags & PF_KTHREAD))
			continue;

		uid = __kuid_val(task_uid(tsk));
		if (one_uid != JUST_IGNORE && uid != (unsigned int)one_uid)
			continue;

		if (one_pid != JUST_IGNORE && tsk->pid != one_pid)
			continue;

		if (uid_limit > 0 && uid < (unsigned int)uid_limit)
			continue;

		task_lock(tsk);
		if (!tsk->mm) {
			task_unlock(tsk);
			continue;
		}

		task_lock_start = sched_clock();
		pmem[record_tasks].pid = tsk->pid;
		pmem[record_tasks].ppid = pid_alive(tsk) ?
			task_tgid_nr(rcu_dereference(tsk->real_parent)) : 0;
		pmem[record_tasks].uid = uid;
		memcpy(pmem[record_tasks].comm, tsk->comm, TASK_COMM_LEN);
		pmem[record_tasks].oom_score_adj = tsk->signal->oom_score_adj;
		pmem[record_tasks].rss =
			get_mm_rss(tsk->mm) << (PAGE_SHIFT - 10);
#ifdef CONFIG_MMU
		pmem[record_tasks].rss += mm_pgtables_bytes(tsk->mm) >> 10;
#endif
		pmem[record_tasks].rssfile =
			get_mm_counter(tsk->mm, MM_FILEPAGES) <<
			(PAGE_SHIFT - 10);
		pmem[record_tasks].swapents_ori =
			get_mm_counter(tsk->mm, MM_SWAPENTS) <<
			(PAGE_SHIFT - 10);
		task_unlock(tsk);
		task_lock_end = sched_clock();
		if (task_lock_end - task_lock_start > task_lock_time)
			task_lock_time = task_lock_end - task_lock_start;

		record_tasks++;
		if (record_tasks >= MAX_RECORD_TASKS)
			break;
	}

	rcu_read_unlock();
	rcu_lock_end = sched_clock();

	for (i = 0; i < record_tasks; i++) {
		gpu_read_start = sched_clock();
		pmem[i].gl_dev = get_gpumem_by_pid(pmem[i].pid);
		gpu_read_time += sched_clock() - gpu_read_start;
		seq_printf(m,
			   "%-24s\t%-24d\t%-24u\t%-24d\t%-24lu\t%-24lu\t%-24lu\t%-24lu\t%-24lu\t%-18d\n",
			   pmem[i].comm, pmem[i].pid, pmem[i].uid,
			   pmem[i].oom_score_adj, pmem[i].rss,
			   pmem[i].swapents_ori, 0LU, pmem[i].gl_dev,
			   pmem[i].rssfile, pmem[i].ppid);
	}

	end = sched_clock();
	seq_printf(m,
		   "read time: %lu ns, rcu_lock: %lu, task_lock_max : %lu, gpu_max_read_time = %lu, record_tasks = %d\n",
		   end - start, rcu_lock_end - start, task_lock_time,
		   gpu_read_time, record_tasks);
	seq_puts(m, "-------------------------------------------------------\n");

	kvfree(pmem);
	return 0;
}

static int memory_monitor_open(struct inode *inode, struct file *file)
{
	return single_open(file, memory_monitor_show, NULL);
}

static ssize_t memory_monitor_write(struct file *file, const char __user *buff,
				    size_t len, loff_t *ppos)
{
	char write_data[16] = {0};
	char *data_first_num;
	int val;

	if (!buff || len == 0)
		return -EINVAL;

	if (len > sizeof(write_data) - 1)
		len = sizeof(write_data) - 1;

	if (copy_from_user(write_data, buff, len)) {
		pr_err("copy_from_user failed\n");
		return -EFAULT;
	}

	write_data[len] = '\0';
	if (write_data[len - 1] == '\n')
		write_data[len - 1] = '\0';

	/* Filter by single UID: "u<uid>" */
	data_first_num = strchr(write_data, 'u');
	if (data_first_num) {
		if (kstrtoint(data_first_num + 1, 10, &val))
			return -EINVAL;
		mutex_lock(&filter_lock);
		just_show_one_uid = val;
		just_show_one_pid = JUST_IGNORE;
		mutex_unlock(&filter_lock);
		return len;
	}

	/* Filter by single PID: "p<pid>" */
	data_first_num = strchr(write_data, 'p');
	if (data_first_num) {
		if (kstrtoint(data_first_num + 1, 10, &val))
			return -EINVAL;
		mutex_lock(&filter_lock);
		just_show_one_pid = val;
		just_show_one_uid = JUST_IGNORE;
		mutex_unlock(&filter_lock);
		return len;
	}

	if (kstrtoint(write_data, 10, &val))
		return -EINVAL;

	mutex_lock(&filter_lock);
	show_uid_limit = val;
	just_show_one_pid = JUST_IGNORE;
	just_show_one_uid = JUST_IGNORE;
	mutex_unlock(&filter_lock);
	return len;
}

static const struct proc_ops memory_monitor_fops = {
	.proc_open	= memory_monitor_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
	.proc_write	= memory_monitor_write,
};

static int __init memory_monitor_init(void)
{
	/* ZRAM owns the shared /proc/oplus_mem parent on SM8250. */
	g_memory_monitor_entry = proc_create("oplus_mem/memory_monitor", 0644,
					     NULL, &memory_monitor_fops);
	if (!g_memory_monitor_entry) {
		pr_err("create proc memory_monitor failed\n");
		return -ENOMEM;
	}

	return 0;
}

static void __exit memory_monitor_exit(void)
{
	proc_remove(g_memory_monitor_entry);
	g_memory_monitor_entry = NULL;
}

module_init(memory_monitor_init);
module_exit(memory_monitor_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS read-only per-task memory usage monitor");
