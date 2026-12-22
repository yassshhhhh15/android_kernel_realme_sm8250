// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022 Oplus. All rights reserved.
 */

#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>

#include "game_ctrl.h"

#define SKIP_GAMESELF_SCHED_SETAFFINITY (1 << 0)
#define DEBUG_SCHED_SETAFFINITY_INFO (1 << 1)

static int skip_gameself_setaffinity;

/* Called from sched_setaffinity(), returns true to ignore the request */
bool g_skip_setaffinity(struct task_struct *p, const struct cpumask *in_mask)
{
	int flags = READ_ONCE(skip_gameself_setaffinity);
	bool skip;

	if (likely(flags <= 0) || p->tgid != get_game_tgid())
		return false;

	skip = (flags & SKIP_GAMESELF_SCHED_SETAFFINITY) && current->tgid == p->tgid;

	if (flags & DEBUG_SCHED_SETAFFINITY_INFO)
		pr_info("gameopt, %s: c_comm=%s, c_pid=%d, c_tgid=%d, comm=%s, pid=%d, tgid=%d, in_mask=%*pbl, skip=%d\n",
			__func__, current->comm, current->pid, current->tgid, p->comm, p->pid, p->tgid,
			cpumask_pr_args(in_mask), skip);

	return skip;
}

static ssize_t skip_gameself_setaffinity_proc_write(struct file *file,
	const char __user *buf, size_t count, loff_t *ppos)
{
	int ret, value;

	ret = kstrtoint_from_user(buf, count, 10, &value);
	if (ret)
		return ret;

	WRITE_ONCE(skip_gameself_setaffinity, value);

	return count;
}

static ssize_t skip_gameself_setaffinity_proc_read(struct file *file,
	char __user *buf, size_t count, loff_t *ppos)
{
	char page[16];
	int len;

	len = scnprintf(page, sizeof(page), "%d\n", READ_ONCE(skip_gameself_setaffinity));

	return simple_read_from_buffer(buf, count, ppos, page, len);
}

static const struct file_operations skip_gameself_setaffinity_proc_ops = {
	.write		= skip_gameself_setaffinity_proc_write,
	.read		= skip_gameself_setaffinity_proc_read,
	.llseek		= default_llseek,
};

int affinity_ctrl_init(void)
{
	if (unlikely(!game_opt_dir))
		return -ENOTDIR;

	proc_create_data("skip_gameself_setaffinity", 0664, game_opt_dir,
			&skip_gameself_setaffinity_proc_ops, NULL);

	return 0;
}
