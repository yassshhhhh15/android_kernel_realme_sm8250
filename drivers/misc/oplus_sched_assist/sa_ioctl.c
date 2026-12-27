// SPDX-License-Identifier: GPL-2.0-only

#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/ioctl.h>
#include <linux/init.h>
#include <linux/sched/task.h>
#include <linux/proc_fs.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>

#include "sa_task.h"
#include "sa_trace.h"

#define OPLUS_SA_UX_MAGIC	0x27
#define OPLUS_SA_UX_READ	_IOR(OPLUS_SA_UX_MAGIC, 0, s32[2])
#define OPLUS_SA_UX_WRITE	_IOW(OPLUS_SA_UX_MAGIC, 1, s32[3])

static bool sa_ux_app_node __ro_after_init = true;
static bool sa_ux_system_node __ro_after_init;

static_assert(_IOC_SIZE(OPLUS_SA_UX_READ) == 8);
static_assert(_IOC_SIZE(OPLUS_SA_UX_WRITE) == 12);
#ifdef CONFIG_ARM64
static_assert(OPLUS_SA_UX_READ == 0x80082700);
static_assert(OPLUS_SA_UX_WRITE == 0x400c2701);
#endif

static long sa_ux_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	const bool *app = pde_data(file_inode(file));
	struct task_struct *task;
	s32 params[3] = {};
	long ret;

	/* A passed descriptor must not confer the opener's authority. */
	if (*app ? !sa_app_caller() : !sa_system_caller())
		return -EPERM;

	if (cmd != OPLUS_SA_UX_READ && cmd != OPLUS_SA_UX_WRITE)
		return -ENOTTY;
	if (cmd == OPLUS_SA_UX_WRITE && !(file->f_mode & FMODE_WRITE))
		return -EBADF;
	if (cmd == OPLUS_SA_UX_READ && !(file->f_mode & FMODE_READ))
		return -EBADF;

	/* Both commands take input. The resulting state is the return value. */
	if (copy_from_user(params, (void __user *)arg, _IOC_SIZE(cmd)))
		return -EFAULT;
	if (params[0] <= 0 || params[1] <= 0)
		return -EINVAL;
	if (*app && params[0] != task_tgid_vnr(current))
		return -EPERM;

	task = find_get_task_by_vpid(params[1]);
	if (!task)
		return -ESRCH;

	/* Do not reveal whether a foreign TID exists. */
	if (*app && !same_thread_group(current, task))
		ret = -ESRCH;
	else if (task_tgid_vnr(task) != params[0])
		ret = -EINVAL;
	else
		ret = sa_task_ux(task, *app, cmd == OPLUS_SA_UX_WRITE, params[2]);
	put_task_struct(task);
	trace_oplus_sa_ux(*app, cmd == OPLUS_SA_UX_WRITE, params[0], params[1],
			  params[2], ret);
	return ret;
}

#ifdef CONFIG_COMPAT
static long sa_ux_compat_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	return sa_ux_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct proc_ops sa_ux_ops = {
	.proc_ioctl = sa_ux_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = sa_ux_compat_ioctl,
#endif
};

int __init sa_ux_proc_init(struct proc_dir_entry *parent)
{
	struct proc_dir_entry *sys, *app;

	sys = proc_create_data("ux_task", 0660, parent, &sa_ux_ops,
			       &sa_ux_system_node);
	if (!sys)
		return -ENOMEM;
	proc_set_user(sys, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	/*
	 * Android clients open this ioctl-only node O_RDWR under distinct
	 * app UIDs. Check the caller and thread group on every operation.
	 */
	app = proc_create_data("ux_task_app", 0666, parent, &sa_ux_ops,
			       &sa_ux_app_node);
	if (!app) {
		proc_remove(sys);
		return -ENOMEM;
	}

	return 0;
}
