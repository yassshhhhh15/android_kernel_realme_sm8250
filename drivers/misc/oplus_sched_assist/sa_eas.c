// SPDX-License-Identifier: GPL-2.0-only
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/oplus_sa_eas.h>
#include <linux/percpu.h>
#include <linux/seq_file.h>

#include "sa_trace.h"

DEFINE_STATIC_KEY_FALSE(oplus_sa_eas_key);
static DEFINE_MUTEX(eas_control_lock);

struct sa_eas_stats {
	u64 system_ux;
	u64 no_scene;
	u64 insensitive;
	u64 result[SA_EAS_NR];
	u64 tied_domains;
	u64 tied_wakes;
	u64 winning_ties;
	unsigned long next_trace;
};

static DEFINE_PER_CPU(struct sa_eas_stats, eas_stats);

/* Called under p->pi_lock. Only count ordinary system-labelled fair tasks. */
bool oplus_sa_eas_begin(struct task_struct *p, bool sensitive)
{
	if (p->policy != SCHED_NORMAL || (p->flags & (PF_KTHREAD | PF_EXITING)) ||
	    !oplus_sa_system_ux(p))
		return false;

	this_cpu_inc(eas_stats.system_ux);
	if (!oplus_sa_scene()) {
		this_cpu_inc(eas_stats.no_scene);
		return false;
	}
	if (!sensitive) {
		this_cpu_inc(eas_stats.insensitive);
		return false;
	}
	return true;
}

void oplus_sa_eas_end(struct task_struct *p, const struct oplus_sa_eas *obs,
		      enum oplus_sa_eas_result result, int target)
{
	struct sa_eas_stats *stats = this_cpu_ptr(&eas_stats);
	unsigned long now;

	this_cpu_inc(eas_stats.result[result]);
	if (result != SA_EAS_COMPLETE || !obs->domains)
		return;

	this_cpu_add(eas_stats.tied_domains, obs->domains);
	this_cpu_inc(eas_stats.tied_wakes);
	if (obs->alternate >= 0)
		this_cpu_inc(eas_stats.winning_ties);

	/* Bound detailed records per waking CPU. Counters remain unsampled. */
	if (!trace_oplus_sa_eas_enabled())
		return;
	now = jiffies;
	if (stats->next_trace && time_before(now, stats->next_trace))
		return;
	stats->next_trace = now + msecs_to_jiffies(10);
	trace_oplus_sa_eas(p->pid, target, obs->alternate, obs->domains);
}

static int eas_get(void *data, u64 *val)
{
	*val = oplus_sa_eas_enabled();
	return 0;
}

static int eas_set(void *data, u64 val)
{
	if (val > 1)
		return -EINVAL;
	mutex_lock(&eas_control_lock);
	if (val)
		static_branch_enable(&oplus_sa_eas_key);
	else
		static_branch_disable(&oplus_sa_eas_key);
	mutex_unlock(&eas_control_lock);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(eas_enable_fops, eas_get, eas_set, "%llu\n");

/* Cumulative per-CPU snapshots. Take deltas with observation disabled. */
static int eas_stats_show(struct seq_file *m, void *unused)
{
	int cpu, i;

	seq_puts(m, "cpu system_ux no_scene insensitive no_pd sync no_sd no_load unstable complete tied_domains tied_wakes winning_ties\n");
	for_each_possible_cpu(cpu) {
		const struct sa_eas_stats *s = per_cpu_ptr(&eas_stats, cpu);

		seq_printf(m, "%d %llu %llu %llu", cpu, READ_ONCE(s->system_ux),
			   READ_ONCE(s->no_scene), READ_ONCE(s->insensitive));
		for (i = 0; i < SA_EAS_NR; i++)
			seq_printf(m, " %llu", READ_ONCE(s->result[i]));
		seq_printf(m, " %llu %llu %llu\n", READ_ONCE(s->tied_domains),
			   READ_ONCE(s->tied_wakes), READ_ONCE(s->winning_ties));
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(eas_stats);

static int __init sa_eas_init(void)
{
	struct dentry *dir = debugfs_create_dir("oplus_sa_eas", NULL);

	if (IS_ERR(dir))
		return 0;
	debugfs_create_file("stats", 0400, dir, NULL, &eas_stats_fops);
	debugfs_create_file("enable", 0600, dir, NULL, &eas_enable_fops);
	return 0;
}
late_initcall(sa_eas_init);
