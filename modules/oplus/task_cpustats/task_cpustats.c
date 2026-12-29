// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 Oplus. All rights reserved.
 *
 * Per-task CPU power-weighted runtime statistics for ColorOS PerformanceService:
 *   - /proc/task_cpustats
 *   - /proc/task_info/task_cpustats/task_cpustats_enable
 *   - /proc/task_info/task_cpustats/sgeinfo
 *   - /proc/task_info/task_cpustats/sgefreqinfo
 */

#define pr_fmt(fmt) "oplus_task_cpustats: " fmt

#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <trace/hooks/sched.h>

#include "task_cpustats.h"

#define TASK_CPUSTATS_DIR		"task_info"
#define TASK_CPUSTATS_SUBDIR		"task_cpustats"
#define TASK_CPUSTATS_EXIST_SUBDIR	"task_info/task_cpustats"
#define TASK_CPUSTATS_ENABLE_BUF_SZ	16
#define TASK_CPUSTATS_HASH_BITS		13
#define TASK_CPUSTATS_HASH_SIZE		(1U << TASK_CPUSTATS_HASH_BITS)
#define TASK_CPUSTATS_HASH_MASK		(TASK_CPUSTATS_HASH_SIZE - 1)

struct acct_cpustat {
	pid_t pid;
	pid_t tgid;
	u64 pwr;
	char comm[TASK_COMM_LEN];
};

struct task_cpustats_snapshot {
	size_t count;
	size_t cap;
	struct acct_cpustat entries[];
};

static struct kernel_task_cpustat *ktask_cpustat;
/* Odd generations are enabled. Each enable starts a new sampling window. */
static atomic_t task_cpustats_gen = ATOMIC_INIT(0);
static unsigned long cputime_one_jiffy;

static struct proc_dir_entry *proc_task_info;
static struct proc_dir_entry *proc_task_cpustats_dir;
static struct proc_dir_entry *proc_task_cpustats_root;
static bool created_task_info_dir;

/* The 5.15 proc ABI reports mW and mW * ms. Never label abstract EM
 * scores as physical power.
 */
static unsigned long power_mw(const struct em_perf_domain *domain,
			      unsigned long power)
{
	if (!(domain->flags & EM_PERF_DOMAIN_MICROWATTS))
		return 0;

	return power / 1000;
}

static unsigned long get_power(int cpu, unsigned int freq)
{
	struct em_perf_domain *domain = em_cpu_get(cpu);
	struct em_perf_state *table;
	unsigned long power = 0;
	int i, nr;

	if (!domain || !freq)
		return 0;

	nr = em_pd_nr_perf_states(domain);
	if (nr <= 0)
		return 0;

	rcu_read_lock();
	table = em_perf_state_from_pd(domain);
	if (table) {
		for (i = nr - 1; i >= 0; i--) {
			if (table[i].frequency == freq) {
				power = table[i].power;
				break;
			}
		}
		if (!power) {
			for (i = 0; i < nr; i++) {
				if (table[i].frequency >= freq) {
					power = table[i].power;
					break;
				}
			}
			if (!power)
				power = table[nr - 1].power;
		}
	}
	rcu_read_unlock();

	return power_mw(domain, power);
}

static int cmp_acct_pid(const void *a, const void *b)
{
	const struct acct_cpustat *ea = a;
	const struct acct_cpustat *eb = b;

	if (ea->pid < eb->pid)
		return -1;
	if (ea->pid > eb->pid)
		return 1;
	return 0;
}

static bool read_slot_consistent(const struct task_cpustat *slot,
				 struct task_cpustat *out)
{
	u32 s1, s2;
	int retry;

	for (retry = 0; retry < 4; retry++) {
		s1 = READ_ONCE(slot->seq);
		if (s1 & 1U)
			continue;
		/* Pairs with smp_wmb() after seq becomes odd on writer */
		smp_rmb();
		out->gen = READ_ONCE(slot->gen);
		out->pid = READ_ONCE(slot->pid);
		out->tgid = READ_ONCE(slot->tgid);
		out->freq = READ_ONCE(slot->freq);
		out->begin = READ_ONCE(slot->begin);
		out->end = READ_ONCE(slot->end);
		memcpy(out->comm, slot->comm, TASK_COMM_LEN);
		/* Pairs with smp_wmb() before seq becomes even on writer */
		smp_rmb();
		s2 = READ_ONCE(slot->seq);
		if (s1 == s2)
			return true;
	}
	return false;
}

static int snapshot_add_sample(struct task_cpustats_snapshot *snap,
			       int *buckets,
			       const struct task_cpustat *sample,
			       u64 delta_pwr)
{
	u32 h = ((u32)sample->pid * 2654435761U) & TASK_CPUSTATS_HASH_MASK;
	u32 probe;

	for (probe = 0; probe < TASK_CPUSTATS_HASH_SIZE; probe++) {
		u32 slot = (h + probe) & TASK_CPUSTATS_HASH_MASK;
		int idx = buckets[slot];

		if (idx < 0) {
			if (snap->count >= snap->cap)
				return -ENOSPC;
			idx = (int)snap->count++;
			buckets[slot] = idx;
			snap->entries[idx].pid = sample->pid;
			snap->entries[idx].tgid = sample->tgid;
			snap->entries[idx].pwr = delta_pwr;
			strscpy(snap->entries[idx].comm, sample->comm,
				TASK_COMM_LEN);
			return 0;
		}
		if (snap->entries[idx].pid == sample->pid) {
			snap->entries[idx].pwr += delta_pwr;
			return 0;
		}
	}

	return -ENOSPC;
}

static void *task_cpustats_start(struct seq_file *m, loff_t *ppos)
{
	struct task_cpustats_snapshot *snap = m->private;

	if (!snap || *ppos < 0 || (size_t)*ppos >= snap->count)
		return NULL;
	return &snap->entries[*ppos];
}

static void *task_cpustats_next(struct seq_file *m, void *v, loff_t *ppos)
{
	struct task_cpustats_snapshot *snap = m->private;

	(*ppos)++;
	if (!snap || (size_t)*ppos >= snap->count)
		return NULL;
	return &snap->entries[*ppos];
}

static void task_cpustats_stop(struct seq_file *m, void *v)
{
}

static int task_cpustats_show(struct seq_file *m, void *v)
{
	const struct acct_cpustat *entry = v;

	seq_printf(m, "%d\t%d\t%llu\t%s\n",
		   entry->pid, entry->tgid, entry->pwr, entry->comm);
	return 0;
}

static const struct seq_operations task_cpustats_seq_ops = {
	.start	= task_cpustats_start,
	.next	= task_cpustats_next,
	.stop	= task_cpustats_stop,
	.show	= task_cpustats_show,
};

static int task_cpustats_open(struct inode *inode, struct file *file)
{
	struct task_cpustats_snapshot *snap;
	struct seq_file *m;
	int *buckets;
	unsigned long end = jiffies;
	unsigned long begin = end - CTP_WINDOW_SZ * HZ;
	u32 cur_gen;
	size_t max_entries;
	int cpu, j, rc;

	cur_gen = atomic_read(&task_cpustats_gen);
	if (!(cur_gen & 1))
		return -EPERM;

	/* Bound worst-case distinct PIDs in one 5-second window */
	max_entries = min_t(size_t,
			    (size_t)num_possible_cpus() * MAX_CTP_WINDOW,
			    4096U);

	snap = kvzalloc(struct_size(snap, entries, max_entries), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	snap->cap = max_entries;

	buckets = kvmalloc_array(TASK_CPUSTATS_HASH_SIZE, sizeof(*buckets),
				 GFP_KERNEL);
	if (!buckets) {
		kvfree(snap);
		return -ENOMEM;
	}
	memset(buckets, 0xff, TASK_CPUSTATS_HASH_SIZE * sizeof(*buckets));

	for_each_possible_cpu(cpu) {
		const struct kernel_task_cpustat *kstat =
			&ktask_cpustat[cpu];

		for (j = 0; j < MAX_CTP_WINDOW; j++) {
			struct task_cpustat sample;
			unsigned long r_time;
			unsigned long pwr;
			u64 delta_pwr;

			if (!read_slot_consistent(&kstat->cpustat[j], &sample))
				continue;
			if (sample.gen != cur_gen || sample.pid <= 0)
				continue;
			if (!time_after_eq(sample.begin, begin) ||
			    !time_before_eq(sample.end, end) ||
			    !time_after(sample.end, sample.begin))
				continue;

			r_time = sample.end - sample.begin;
			pwr = get_power(cpu, sample.freq);
			delta_pwr = (u64)pwr * jiffies_to_msecs(r_time);
			if (!delta_pwr)
				continue;

			rc = snapshot_add_sample(snap, buckets, &sample, delta_pwr);
			if (rc) {
				kvfree(buckets);
				kvfree(snap);
				return rc;
			}
		}
	}

	kvfree(buckets);

	if (snap->count > 1)
		sort(snap->entries, snap->count, sizeof(snap->entries[0]),
		     cmp_acct_pid, NULL);

	rc = seq_open(file, &task_cpustats_seq_ops);
	if (rc) {
		kvfree(snap);
		return rc;
	}

	m = file->private_data;
	m->private = snap;
	return 0;
}

static int task_cpustats_release(struct inode *inode, struct file *file)
{
	struct seq_file *m = file->private_data;
	struct task_cpustats_snapshot *snap = m ? m->private : NULL;

	if (m)
		m->private = NULL;
	kvfree(snap);
	return seq_release(inode, file);
}

static const struct proc_ops task_cpustats_proc_fops = {
	.proc_open	= task_cpustats_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= task_cpustats_release,
};

static ssize_t proc_task_cpustats_enable_read(struct file *file,
					      char __user *buf,
					      size_t count, loff_t *ppos)
{
	char tmp[4];
	int len;

	len = scnprintf(tmp, sizeof(tmp), "%d\n",
			atomic_read(&task_cpustats_gen) & 1);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t proc_task_cpustats_enable_write(struct file *file,
					       const char __user *buf,
					       size_t count, loff_t *ppos)
{
	char buffer[TASK_CPUSTATS_ENABLE_BUF_SZ];
	size_t copy_len;
	unsigned int val;
	int err;

	copy_len = min(count, sizeof(buffer) - 1);
	if (copy_from_user(buffer, buf, copy_len))
		return -EFAULT;
	buffer[copy_len] = '\0';

	err = kstrtouint(strstrip(buffer), 0, &val);
	if (err)
		return err;

	if (val) {
		int old = atomic_read(&task_cpustats_gen);

		while (!atomic_try_cmpxchg(&task_cpustats_gen, &old,
					   (old + 1U) | 1U))
			cpu_relax();
	} else {
		atomic_andnot(1, &task_cpustats_gen);
	}

	return count;
}

static const struct proc_ops task_cpustats_enable_proc_fops = {
	.proc_read	= proc_task_cpustats_enable_read,
	.proc_write	= proc_task_cpustats_enable_write,
	.proc_lseek	= default_llseek,
};

static int sge_show(struct seq_file *m, void *v)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct em_perf_domain *domain = em_cpu_get(cpu);
		struct cpufreq_policy *policy;
		struct em_perf_state *table;
		unsigned int min_freq, max_freq;
		int i, nr;

		if (!domain)
			continue;

		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;

		min_freq = policy->cpuinfo.min_freq;
		max_freq = policy->cpuinfo.max_freq;
		cpufreq_cpu_put(policy);

		nr = em_pd_nr_perf_states(domain);
		if (nr <= 0)
			continue;

		seq_printf(m, "cpu %d\n", cpu);

		rcu_read_lock();
		table = em_perf_state_from_pd(domain);
		if (table) {
			for (i = nr - 1; i >= 0; i--) {
				unsigned long freq = table[i].frequency;
				unsigned long pwr = power_mw(domain, table[i].power);

				if (freq >= min_freq && freq <= max_freq)
					seq_printf(m, "freq %lu pwr %lu\n",
						   freq, pwr);
			}
		}
		rcu_read_unlock();
	}

	return 0;
}

static int sge_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, sge_show, NULL);
}

static const struct proc_ops sge_proc_fops = {
	.proc_open	= sge_proc_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int sgefreq_show(struct seq_file *m, void *v)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);
		struct cpufreq_frequency_table *pos;

		if (!policy)
			continue;

		if (policy->freq_table) {
			seq_printf(m, "cpu %d\n", cpu);
			cpufreq_for_each_valid_entry(pos, policy->freq_table) {
				if (pos->flags & CPUFREQ_BOOST_FREQ)
					continue;
				seq_printf(m, "%u\n", pos->frequency);
			}
		}
		cpufreq_cpu_put(policy);
	}

	return 0;
}

static int sgefreq_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, sgefreq_show, NULL);
}

static const struct proc_ops sgefreq_proc_fops = {
	.proc_open	= sgefreq_proc_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static void proc_task_cpustats_cleanup(void)
{
	if (proc_task_cpustats_root) {
		proc_remove(proc_task_cpustats_root);
		proc_task_cpustats_root = NULL;
	}
	if (proc_task_cpustats_dir) {
		proc_remove(proc_task_cpustats_dir);
		proc_task_cpustats_dir = NULL;
	}
	if (created_task_info_dir && proc_task_info) {
		proc_remove(proc_task_info);
		proc_task_info = NULL;
		created_task_info_dir = false;
	}
}

static int proc_task_cpustats_init(void)
{
	struct proc_dir_entry *entry;

	proc_task_info = proc_mkdir(TASK_CPUSTATS_DIR, NULL);
	if (proc_task_info) {
		created_task_info_dir = true;
		proc_task_cpustats_dir = proc_mkdir(TASK_CPUSTATS_SUBDIR,
						    proc_task_info);
	} else {
		created_task_info_dir = false;
		proc_task_cpustats_dir = proc_mkdir(TASK_CPUSTATS_EXIST_SUBDIR,
						    NULL);
	}

	if (!proc_task_cpustats_dir) {
		pr_err("failed to create /proc/%s\n", TASK_CPUSTATS_EXIST_SUBDIR);
		goto err_cleanup;
	}

	/* Writable by PerformanceService / system_server under SELinux oplus_ctp_proc */
	entry = proc_create("task_cpustats_enable", 0666,
			    proc_task_cpustats_dir,
			    &task_cpustats_enable_proc_fops);
	if (!entry) {
		pr_err("failed to create task_cpustats_enable\n");
		goto err_cleanup;
	}

	entry = proc_create("sgeinfo", 0444, proc_task_cpustats_dir,
			    &sge_proc_fops);
	if (!entry) {
		pr_err("failed to create sgeinfo\n");
		goto err_cleanup;
	}

	entry = proc_create("sgefreqinfo", 0444, proc_task_cpustats_dir,
			    &sgefreq_proc_fops);
	if (!entry) {
		pr_err("failed to create sgefreqinfo\n");
		goto err_cleanup;
	}

	proc_task_cpustats_root = proc_create("task_cpustats", 0444, NULL,
					      &task_cpustats_proc_fops);
	if (!proc_task_cpustats_root) {
		pr_err("failed to create /proc/task_cpustats\n");
		goto err_cleanup;
	}

	return 0;

err_cleanup:
	proc_task_cpustats_cleanup();
	return -ENOMEM;
}

static void account_task_time_handler(void *data, struct task_struct *p,
				      struct rq *rq, int user_tick)
{
	struct kernel_task_cpustat *kstat;
	struct task_cpustat *slot;
	unsigned long now;
	unsigned int idx;
	u32 seq, gen = atomic_read(&task_cpustats_gen);
	int cpu;

	if (!(gen & 1))
		return;

	if (!p || is_idle_task(p))
		return;

	cpu = raw_smp_processor_id();
	if (!cpu_possible(cpu))
		return;

	kstat = &ktask_cpustat[cpu];
	idx = kstat->idx % MAX_CTP_WINDOW;
	slot = &kstat->cpustat[idx];
	now = jiffies;

	seq = READ_ONCE(slot->seq);
	WRITE_ONCE(slot->seq, seq + 1);
	/* Publish odd seq before updating payload fields; pairs with smp_rmb() */
	smp_wmb();

	WRITE_ONCE(slot->gen, gen);
	WRITE_ONCE(slot->pid, p->pid);
	WRITE_ONCE(slot->tgid, p->tgid);
	WRITE_ONCE(slot->freq, cpufreq_quick_get(cpu));
	WRITE_ONCE(slot->begin, now - cputime_one_jiffy);
	WRITE_ONCE(slot->end, now);
	memcpy(slot->comm, p->comm, TASK_COMM_LEN);

	/* Ensure payload writes are visible before publishing even seq */
	smp_wmb();
	WRITE_ONCE(slot->seq, seq + 2);
	kstat->idx = idx + 1;
}

static int __init oplus_task_cpustats_init(void)
{
	int rc;

	cputime_one_jiffy = max_t(unsigned long, nsecs_to_jiffies(TICK_NSEC), 1UL);

	/* A ring exceeds PCPU_MIN_UNIT_SIZE even at HZ=250. */
	ktask_cpustat = kvcalloc(nr_cpu_ids, sizeof(*ktask_cpustat), GFP_KERNEL);
	if (!ktask_cpustat)
		return -ENOMEM;

	rc = register_trace_android_vh_account_task_time(
		account_task_time_handler, NULL);
	if (rc) {
		pr_err("register_trace_android_vh_account_task_time failed: %d\n",
		       rc);
		goto err_free_rings;
	}

	rc = proc_task_cpustats_init();
	if (rc)
		goto err_unreg_hook;

	pr_info("initialized (window=%u ticks, cpus=%u)\n",
		MAX_CTP_WINDOW, num_possible_cpus());
	return 0;

err_unreg_hook:
	unregister_trace_android_vh_account_task_time(
		account_task_time_handler, NULL);
	tracepoint_synchronize_unregister();
err_free_rings:
	kvfree(ktask_cpustat);
	ktask_cpustat = NULL;
	return rc;
}

static void __exit oplus_task_cpustats_exit(void)
{
	atomic_andnot(1, &task_cpustats_gen);
	proc_task_cpustats_cleanup();
	unregister_trace_android_vh_account_task_time(
		account_task_time_handler, NULL);
	tracepoint_synchronize_unregister();
	kvfree(ktask_cpustat);
	ktask_cpustat = NULL;
}

module_init(oplus_task_cpustats_init);
module_exit(oplus_task_cpustats_exit);

MODULE_DESCRIPTION("OPLUS per-task CPU power statistics for SM8250");
MODULE_LICENSE("GPL");
