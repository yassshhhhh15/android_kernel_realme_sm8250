// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022 Oplus. All rights reserved.
 */

#include <linux/cpufreq.h>
#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>

#include "game_ctrl.h"

static int fake_cpu7_cpuinfo_max_freq;

/* When enabled, cpu7 reports the cpuinfo_max_freq of cpu4 */
unsigned int g_show_cpuinfo_max_freq(unsigned int cpu, unsigned int max_freq)
{
	struct cpufreq_policy *policy;

	if (likely(!READ_ONCE(fake_cpu7_cpuinfo_max_freq)) || cpu != 7)
		return max_freq;

	policy = cpufreq_cpu_get(4);
	if (policy) {
		max_freq = policy->cpuinfo.max_freq;
		cpufreq_cpu_put(policy);
	}

	return max_freq;
}

static ssize_t fake_cpu7_cpuinfo_max_freq_proc_write(struct file *file,
			const char __user *buf, size_t count, loff_t *ppos)
{
	int ret, fake;

	ret = kstrtoint_from_user(buf, count, 10, &fake);
	if (ret)
		return ret;

	if (fake != 0 && fake != 1)
		return -EINVAL;

	WRITE_ONCE(fake_cpu7_cpuinfo_max_freq, fake);

	return count;
}

static ssize_t fake_cpu7_cpuinfo_max_freq_proc_read(struct file *file,
			char __user *buf, size_t count, loff_t *ppos)
{
	char page[8];
	int len;

	len = scnprintf(page, sizeof(page), "%d\n", READ_ONCE(fake_cpu7_cpuinfo_max_freq));

	return simple_read_from_buffer(buf, count, ppos, page, len);
}

static const struct file_operations fake_cpu7_cpuinfo_max_freq_proc_ops = {
	.write		= fake_cpu7_cpuinfo_max_freq_proc_write,
	.read		= fake_cpu7_cpuinfo_max_freq_proc_read,
	.llseek		= default_llseek,
};

int fake_cpufreq_init(void)
{
	if (unlikely(!game_opt_dir))
		return -ENOTDIR;

	proc_create_data("fake_cpu7_cpuinfo_max_freq", 0664, game_opt_dir,
			&fake_cpu7_cpuinfo_max_freq_proc_ops, NULL);

	return 0;
}
