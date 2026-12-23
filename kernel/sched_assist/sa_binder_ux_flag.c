// SPDX-License-Identifier: GPL-2.0-only
/*
 * /proc/oplus_binder/ux_flag for ColorOS 16+ user space.
 *
 * libSchedAssistExtImpl.so of ColorOS 17 opens this node once per process and marks threads with
 * ioctl(fd, CMD_SET_ASYNC_BINDER_UX, { tid, flag }) (binderSetThreadUxFlagByIoctl). The oneway binder
 * calls a marked thread sends are UX: the thread that receives one inherits UX until the buffer is
 * freed, see async_ux in binder.c.
 *
 * The flags are those of binder_sched.h in OPPO's kernels. ASYNC_UX_ENABLE_INSERT_QUEUE also moves the
 * call ahead of others that wait for a thread there. Here it is the same as ASYNC_UX_ENABLE_ENQUEUE,
 * the order of the calls does not change.
 *
 * all_tasks_ux_sts lists the marked threads, for debugging.
 *
 * Built only when CONFIG_OPLUS_FEATURE_ASYNC_BINDER_INHERIT_UX is off (binder_sysfs.c makes the node then).
 */
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#define ASYNC_UX_MAGIC		0x7A69
#define CMD_SET_ASYNC_BINDER_UX	_IOW(ASYNC_UX_MAGIC, 0, int[2])

#define CURRENT_TASK_PID	-1
#define UX_FLAG_SYSTEM_UID	1000

enum {
	ASYNC_UX_DISABLE,
	ASYNC_UX_ENABLE_ENQUEUE,
	ASYNC_UX_ENABLE_INSERT_QUEUE,
	ASYNC_UX_ENABLE_MAX,
};

/* root and system may mark any thread, others only their own */
static bool ux_flag_allowed(struct task_struct *task)
{
	uid_t uid = current_uid().val;

	return uid == 0 || uid == UX_FLAG_SYSTEM_UID || same_thread_group(task, current);
}

/* Like in OPPO's kernels, a thread that is gone or a bad flag is not an error for the caller */
static long ux_flag_set(pid_t tid, int flag)
{
	struct task_struct *task;
	long ret = 0;

	if (flag < ASYNC_UX_DISABLE || flag >= ASYNC_UX_ENABLE_MAX)
		return 0;

	rcu_read_lock();
	task = tid == CURRENT_TASK_PID ? current : find_task_by_vpid(tid);
	if (task) {
		if (ux_flag_allowed(task))
			WRITE_ONCE(task->binder_async_ux_enable, flag);
		else
			ret = -EPERM;
	}
	rcu_read_unlock();

	return ret;
}

static long ux_flag_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	int param[2];

	if (cmd != CMD_SET_ASYNC_BINDER_UX)
		return -ENOTTY;
	if (copy_from_user(param, (void __user *)arg, sizeof(param)))
		return -EFAULT;

	return ux_flag_set(param[0], param[1]);
}

#ifdef CONFIG_COMPAT
static long ux_flag_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return ux_flag_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

/* echo "p <tid> <flag>" > ux_flag */
static ssize_t ux_flag_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	char buffer[64];
	int tid, flag;
	size_t len = min(count, sizeof(buffer) - 1);
	long ret;

	if (copy_from_user(buffer, buf, len))
		return -EFAULT;
	buffer[len] = '\0';

	if (sscanf(buffer, "p %d %d", &tid, &flag) != 2)
		return -EINVAL;

	ret = ux_flag_set(tid, flag);
	return ret ? ret : count;
}

static const struct file_operations ux_flag_fops = {
	.owner		= THIS_MODULE,
	.write		= ux_flag_write,
	.unlocked_ioctl	= ux_flag_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= ux_flag_compat_ioctl,
#endif
	.llseek		= noop_llseek,
};

static int all_tasks_ux_sts_show(struct seq_file *m, void *v)
{
	struct task_struct *p, *t;

	rcu_read_lock();
	for_each_process_thread(p, t) {
		int flag = READ_ONCE(t->binder_async_ux_enable);

		if (flag)
			seq_printf(m, "pid=%d tgid=%d comm=%s enable=%d\n",
				   t->pid, t->tgid, t->comm, flag);
	}
	rcu_read_unlock();

	return 0;
}

static int __init sa_binder_ux_flag_init(void)
{
	struct proc_dir_entry *dir = proc_mkdir("oplus_binder", NULL);

	if (!dir)
		return -ENOMEM;
	if (!proc_create("ux_flag", 0666, dir, &ux_flag_fops) ||
	    !proc_create_single("all_tasks_ux_sts", 0400, dir, all_tasks_ux_sts_show)) {
		remove_proc_subtree("oplus_binder", NULL);
		return -ENOMEM;
	}
	return 0;
}
late_initcall(sa_binder_ux_flag_init);
