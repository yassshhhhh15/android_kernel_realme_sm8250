// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025 Oplus. All rights reserved.
 *
 * Limit how long a fair task waits for the CPU. A task that has waited for
 * its ddl (in ms) is picked before the task with the smallest vruntime, and
 * may then run for its ddl_rthres (in ms). UX tasks and lock owners are still
 * picked first. Both values come from the cpu cgroup of the task, or from
 * the ddl_task ioctls.
 *
 * The rq lock protects the tree of waiting tasks and the ddl fields of the
 * tasks on this rq.
 */

#include <linux/cgroup.h>
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/proc_fs.h>
#include <linux/rbtree.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#include "../sched/sched.h"
#include "sched_assist_common.h"
#include "sa_ddl.h"

#define MAX_DDL_LIMIT		5000
#define MAX_DDL_RTHRES		150
#define DDL_RTHRES_DEFAULT	60

/* The ABI of ColorOS 17, a pid and the two limits in ms */
struct ddl_ioctl_data {
	s32 pid;
	u16 ddl;
	u16 ddl_rthres;
};

#define DDL_MAGIC		0xDD
#define IOCTL_SET_THREAD_DDL	_IOW(DDL_MAGIC, 0, struct ddl_ioctl_data)
#define IOCTL_SET_PROCESS_DDL	_IOW(DDL_MAGIC, 1, struct ddl_ioctl_data)

struct ddl_group {
	const char *name;
	unsigned int ddl;
	unsigned int ddl_rthres;
};

static const struct ddl_group ddl_groups[] = {
	{ "foreground",		200, 80 },
	{ "background",		600, 50 },
	{ "top-app",		100, 100 },
	{ "system-background",	500, 60 },
	{ "foreground_window",	200, 80 },
	{ "bg",			600, 50 },
};

static const struct ddl_group ddl_root_group = { NULL, 300, 60 };
static const struct ddl_group ddl_other_group = { NULL, 400, 60 };

static unsigned int sched_ddl_enabled = 1;

static unsigned int task_ddl(struct task_struct *p)
{
	int ddl = p->ddl;

	if (p->policy == SCHED_IDLE)
		return 0;

	return ddl >= 0 ? ddl : READ_ONCE(task_group(p)->ddl);
}

static u64 task_ddl_rthres(struct task_struct *p)
{
	unsigned int rthres = p->ddl_rthres;

	if (!rthres)
		rthres = READ_ONCE(task_group(p)->ddl_rthres);

	return (u64)(rthres ?: DDL_RTHRES_DEFAULT) * NSEC_PER_MSEC;
}

/* Was the task picked for its ddl, and has it run for less than the limit? */
static bool ddl_active(struct task_struct *p)
{
	if (!p->ddl_active)
		return false;

	if (p->se.sum_exec_runtime - p->ddl_exec_start < task_ddl_rthres(p))
		return true;

	p->ddl_active = false;
	return false;
}

static void ddl_queue(struct rq *rq, struct task_struct *p)
{
	struct rb_node **link = &rq->ddl_root.rb_root.rb_node;
	struct rb_node *parent = NULL;
	unsigned int ddl = task_ddl(p);
	bool leftmost = true;

	if (p->ddl_queued || !ddl)
		return;

	if (!p->ddl_wait_start)
		p->ddl_wait_start = rq_clock(rq);

	/* A task that was interrupted in its ddl_rthres goes on with it */
	p->ddl_expire = p->ddl_wait_start;
	if (!ddl_active(p))
		p->ddl_expire += (u64)ddl * NSEC_PER_MSEC;

	while (*link) {
		struct task_struct *entry;

		parent = *link;
		entry = rb_entry(parent, struct task_struct, ddl_node);
		if ((s64)(p->ddl_expire - entry->ddl_expire) < 0) {
			link = &parent->rb_left;
		} else {
			link = &parent->rb_right;
			leftmost = false;
		}
	}

	rb_link_node(&p->ddl_node, parent, link);
	rb_insert_color_cached(&p->ddl_node, &rq->ddl_root, leftmost);
	p->ddl_queued = true;
}

static void ddl_unqueue(struct rq *rq, struct task_struct *p)
{
	if (!p->ddl_queued)
		return;

	rb_erase_cached(&p->ddl_node, &rq->ddl_root);
	p->ddl_queued = false;
}

void oplus_ddl_enqueue(struct rq *rq, struct task_struct *p)
{
	/* Keep the time waited so far if the task was only moved */
	if (!p->on_rq) {
		p->ddl_wait_start = 0;
		p->ddl_active = false;
	}

	ddl_queue(rq, p);
}

void oplus_ddl_dequeue(struct rq *rq, struct task_struct *p)
{
	ddl_unqueue(rq, p);
}

/* p is going to run */
void oplus_ddl_set_next(struct rq *rq, struct task_struct *p)
{
	ddl_unqueue(rq, p);
	p->ddl_wait_start = 0;
}

/* p stops running, but is still runnable */
void oplus_ddl_put_prev(struct rq *rq, struct task_struct *p)
{
	ddl_queue(rq, p);
}

void oplus_ddl_leave_fair(struct task_struct *p)
{
	p->ddl_wait_start = 0;
	p->ddl_active = false;
}

void oplus_ddl_tick(struct rq *rq, struct task_struct *curr)
{
	if (curr->ddl_active && !ddl_active(curr))
		resched_curr(rq);
}

/* Must a waking task that is not UX leave curr alone? */
bool oplus_ddl_protects(struct task_struct *curr)
{
	return READ_ONCE(sched_ddl_enabled) && ddl_active(curr);
}

static bool ddl_throttled(struct task_struct *p)
{
#ifdef CONFIG_CFS_BANDWIDTH
	return p->se.cfs_rq->throttle_count;
#else
	return false;
#endif
}

/*
 * simple is false if the previous task is a fair task that was not put yet.
 * It is not in the tree then.
 */
bool oplus_ddl_pick(struct rq *rq, struct task_struct **p,
		    struct sched_entity **se, bool simple)
{
	struct task_struct *curr = rq->curr;
	struct rb_node *node;
	u64 now;

	if (!READ_ONCE(sched_ddl_enabled))
		return false;

	if (!simple && curr->se.on_rq && ddl_active(curr) &&
	    curr->se.cfs_rq->skip != &curr->se) {
		*p = curr;
		*se = &curr->se;
		return true;
	}

	now = rq_clock(rq);
	for (node = rb_first_cached(&rq->ddl_root); node; node = rb_next(node)) {
		struct task_struct *t = rb_entry(node, struct task_struct, ddl_node);

		if ((s64)(now - t->ddl_expire) < 0)
			break;

		if (ddl_throttled(t))
			continue;

		if (!ddl_active(t)) {
			t->ddl_active = true;
			t->ddl_exec_start = t->se.sum_exec_runtime;
			rq->nr_ddl_picked++;
		}
		*p = t;
		*se = &t->se;
		return true;
	}

	return false;
}

/* The limits of the new group replace the ones set for the task */
void oplus_ddl_move_group(struct task_struct *p)
{
	p->ddl = -1;
	p->ddl_rthres = 0;
}

static struct task_group *ddl_css_tg(struct cgroup_subsys_state *css)
{
	return container_of(css, struct task_group, css);
}

void oplus_ddl_init_group(struct cgroup_subsys_state *css)
{
	const struct ddl_group *group = &ddl_other_group;
	struct task_group *tg = ddl_css_tg(css);
	int i;

	if (!css->parent) {
		group = &ddl_root_group;
	} else {
		for (i = 0; i < ARRAY_SIZE(ddl_groups); i++) {
			if (!strcmp(css->cgroup->kn->name, ddl_groups[i].name)) {
				group = &ddl_groups[i];
				break;
			}
		}
	}

	WRITE_ONCE(tg->ddl, group->ddl);
	WRITE_ONCE(tg->ddl_rthres, group->ddl_rthres);
}

/* A new limit applies to a waiting task from its next wait on */
u64 oplus_ddl_read_u64(struct cgroup_subsys_state *css, struct cftype *cft)
{
	return READ_ONCE(ddl_css_tg(css)->ddl);
}

int oplus_ddl_write_u64(struct cgroup_subsys_state *css, struct cftype *cft,
			u64 val)
{
	if (val > MAX_DDL_LIMIT)
		return -EINVAL;

	WRITE_ONCE(ddl_css_tg(css)->ddl, val);
	return 0;
}

u64 oplus_ddl_rthres_read_u64(struct cgroup_subsys_state *css,
			      struct cftype *cft)
{
	return READ_ONCE(ddl_css_tg(css)->ddl_rthres);
}

int oplus_ddl_rthres_write_u64(struct cgroup_subsys_state *css,
			       struct cftype *cft, u64 val)
{
	if (!val || val > MAX_DDL_RTHRES)
		return -EINVAL;

	WRITE_ONCE(ddl_css_tg(css)->ddl_rthres, val);
	return 0;
}

static void ddl_set_task(struct task_struct *p, unsigned int ddl,
			 unsigned int ddl_rthres)
{
	struct rq_flags rf;
	struct rq *rq;

	rq = task_rq_lock(p, &rf);
	p->ddl = ddl;
	p->ddl_rthres = ddl_rthres;
	if (p->ddl_queued) {
		ddl_unqueue(rq, p);
		ddl_queue(rq, p);
	}
	task_rq_unlock(rq, p, &rf);
}

static long ddl_task_ioctl(struct file *file, unsigned int cmd,
			   unsigned long arg)
{
	uid_t uid = from_kuid(&init_user_ns, current_uid());
	struct ddl_ioctl_data data;
	struct task_struct *p, *t;

	if (cmd != IOCTL_SET_THREAD_DDL && cmd != IOCTL_SET_PROCESS_DDL)
		return -ENOTTY;

	/* root and system */
	if (uid != 0 && uid != 1000)
		return -EPERM;

	if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
		return -EFAULT;

	if (data.ddl > MAX_DDL_LIMIT || data.ddl_rthres > MAX_DDL_RTHRES)
		return -EINVAL;

	rcu_read_lock();
	p = find_task_by_vpid(data.pid);
	if (!p) {
		rcu_read_unlock();
		return -ESRCH;
	}

	if (cmd == IOCTL_SET_THREAD_DDL) {
		ddl_set_task(p, data.ddl, data.ddl_rthres);
	} else {
		for_each_thread(p, t)
			ddl_set_task(t, data.ddl, data.ddl_rthres);
	}
	rcu_read_unlock();

	return 0;
}

#ifdef CONFIG_COMPAT
static long ddl_task_compat_ioctl(struct file *file, unsigned int cmd,
				  unsigned long arg)
{
	return ddl_task_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct file_operations ddl_task_fops = {
	.unlocked_ioctl	= ddl_task_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= ddl_task_compat_ioctl,
#endif
	.llseek		= noop_llseek,
};

/* How often each CPU picked a task because of its ddl */
static int ddl_sinfo_show(struct seq_file *m, void *v)
{
	int cpu;

	for_each_possible_cpu(cpu)
		seq_printf(m, "cpu%d:%lu\n", cpu,
			   READ_ONCE(cpu_rq(cpu)->nr_ddl_picked));

	return 0;
}

static int ddl_enabled_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", READ_ONCE(sched_ddl_enabled));
	return 0;
}

static int ddl_enabled_open(struct inode *inode, struct file *file)
{
	return single_open(file, ddl_enabled_show, NULL);
}

static ssize_t ddl_enabled_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *ppos)
{
	unsigned int val;
	int ret;

	ret = kstrtouint_from_user(buf, count, 0, &val);
	if (ret)
		return ret;
	if (val > 1)
		return -EINVAL;

	WRITE_ONCE(sched_ddl_enabled, val);
	return count;
}

static const struct file_operations ddl_enabled_fops = {
	.open		= ddl_enabled_open,
	.read		= seq_read,
	.write		= ddl_enabled_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

void oplus_ddl_proc_init(struct proc_dir_entry *dir)
{
	if (!proc_create("ddl_task", 0666, dir, &ddl_task_fops) ||
	    !proc_create_single("ddl_sinfo", 0444, dir, ddl_sinfo_show) ||
	    !proc_create("sched_ddl_enabled", 0644, dir, &ddl_enabled_fops))
		ux_err("failed to create the ddl proc nodes\n");
}
