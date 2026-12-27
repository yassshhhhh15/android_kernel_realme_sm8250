// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/ctype.h>
#include <linux/sched/task.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "sa_task.h"
#include "sa_trace.h"

#define OPLUS_SA_IM_MAX_INPUT 32
#define OPLUS_SA_SYSTEM_UID 1000

struct sa_im_file {
	struct mutex lock;
	struct pid *selected;
	bool app;
};

static int sa_im_open(struct inode *inode, struct file *file)
{
	const bool *app = pde_data(inode);
	struct sa_im_file *ctx;

	if (!app)
		return -EINVAL;
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	mutex_init(&ctx->lock);
	ctx->app = *app;
	file->private_data = ctx;
	return 0;
}

static int sa_im_release(struct inode *inode, struct file *file)
{
	struct sa_im_file *ctx = file->private_data;

	if (ctx) {
		put_pid(ctx->selected);
		kfree(ctx);
	}
	return 0;
}

static int sa_im_parse(char *buf, size_t count, char *op, pid_t *tid,
		       u32 *flag)
{
	char *p = buf, *end = buf + count;
	char *tokens[3];
	unsigned int nr = 0;
	int ret;

	while (p < end) {
		while (p < end && *p == ' ')
			p++;
		if (p == end)
			break;
		if (nr == ARRAY_SIZE(tokens))
			return -EINVAL;
		tokens[nr++] = p;
		while (p < end && *p != ' ')
			p++;
		if (p < end)
			*p++ = '\0';
	}
	if ((nr != 2 && nr != 3) || strlen(tokens[0]) != 1 ||
	    (tokens[0][0] != 'p' && tokens[0][0] != 'r'))
		return -EINVAL;
	if ((tokens[0][0] == 'p' && nr != 3) ||
	    (tokens[0][0] == 'r' && nr != 2))
		return -EINVAL;

	if (!isdigit(tokens[1][0]))
		return -EINVAL;
	ret = kstrtoint(tokens[1], 10, tid);
	if (ret)
		return ret;
	if (*tid <= 0)
		return -EINVAL;
	*op = tokens[0][0];
	if (nr == 3) {
		if (!isdigit(tokens[2][0]))
			return -EINVAL;
		return kstrtou32(tokens[2], 10, flag);
	}
	return 0;
}

static struct task_struct *sa_im_get_task(struct pid *pid)
{
	struct task_struct *task;

	task = get_pid_task(pid, PIDTYPE_PID);
	if (!task)
		return NULL;
	if (task->flags & PF_KTHREAD) {
		put_task_struct(task);
		return NULL;
	}
	return task;
}

static ssize_t sa_im_write(struct file *file, const char __user *ubuf,
			   size_t count, loff_t *ppos)
{
	struct sa_im_file *ctx = file->private_data;
	size_t written = count;
	char buf[OPLUS_SA_IM_MAX_INPUT + 1], op;
	struct task_struct *task;
	struct pid *pid;
	pid_t tid;
	u32 flag = 0;
	int ret;
	u64 result;

	if (!ctx)
		return -EINVAL;
	if (ctx->app ? !sa_app_caller() : !sa_system_caller())
		return -EPERM;
	if (!count || count > OPLUS_SA_IM_MAX_INPUT)
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	if (memchr(buf, '\0', count))
		return -EINVAL;
	if (buf[count - 1] == '\n')
		count--;
	if (!count || memchr(buf, '\n', count))
		return -EINVAL;
	buf[count] = '\0';
	ret = sa_im_parse(buf, count, &op, &tid, &flag);
	if (ret)
		return ret;

	task = find_get_task_by_vpid(tid);
	if (!task)
		return -ESRCH;
	if (ctx->app && !same_thread_group(current, task)) {
		ret = -ESRCH;
		goto out_task;
	}
	if (op == 'r') {
		pid = get_task_pid(task, PIDTYPE_PID);
		if (!pid) {
			ret = -ESRCH;
			goto out_task;
		}
		mutex_lock(&ctx->lock);
		put_pid(ctx->selected);
		ctx->selected = pid;
		*ppos = 0;
		mutex_unlock(&ctx->lock);
		ret = 0;
	} else {
		ret = sa_task_im(task, ctx->app, true, flag, &result);
		trace_oplus_sa_marker(ctx->app ? "im_flag_app" : "im_flag",
				      tid, flag, ret);
	}
out_task:
	put_task_struct(task);
	if (ret)
		return ret;
	return written;
}

static ssize_t sa_im_read(struct file *file, char __user *ubuf,
			  size_t count, loff_t *ppos)
{
	struct sa_im_file *ctx = file->private_data;
	struct task_struct *task;
	struct pid *pid;
	char buf[128], comm[TASK_COMM_LEN];
	u64 im_flag;
	int len, ret;

	if (!ctx)
		return -EINVAL;
	if (ctx->app ? !sa_app_caller() : !sa_system_caller())
		return -EPERM;
	mutex_lock(&ctx->lock);
	pid = get_pid(ctx->selected);
	mutex_unlock(&ctx->lock);
	if (!pid)
		return -ESRCH;
	task = sa_im_get_task(pid);
	put_pid(pid);
	if (!task)
		return -ESRCH;
	if (ctx->app && !same_thread_group(current, task)) {
		ret = -ESRCH;
		goto out_task;
	}
	ret = sa_task_im(task, ctx->app, false, 0, &im_flag);
	if (ret)
		goto out_task;
	get_task_comm(comm, task);
	len = scnprintf(buf, sizeof(buf), "comm=%s pid=%d tgid=%d im_flag=0x%08llx\n",
			comm, task_pid_vnr(task), task_tgid_vnr(task), im_flag);
	ret = simple_read_from_buffer(ubuf, count, ppos, buf, len);
out_task:
	put_task_struct(task);
	return ret;
}

static const struct proc_ops sa_im_ops = {
	.proc_open = sa_im_open,
	.proc_read = sa_im_read,
	.proc_write = sa_im_write,
	.proc_lseek = default_llseek,
	.proc_release = sa_im_release,
};

static bool sa_im_system_node __ro_after_init;
static bool sa_im_app_node __ro_after_init = true;

int __init sa_im_proc_init(struct proc_dir_entry *parent)
{
	struct proc_dir_entry *system_node, *app_node;

	system_node = proc_create_data("im_flag", 0660, parent, &sa_im_ops,
				       &sa_im_system_node);
	if (!system_node)
		return -ENOMEM;
	proc_set_user(system_node, GLOBAL_ROOT_UID, KGIDT_INIT(OPLUS_SA_SYSTEM_UID));

	/* App UIDs use O_RDWR. Check the caller and thread group on every operation. */
	app_node = proc_create_data("im_flag_app", 0666, parent, &sa_im_ops,
				    &sa_im_app_node);
	if (!app_node) {
		proc_remove(system_node);
		return -ENOMEM;
	}
	return 0;
}
