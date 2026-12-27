// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cred.h>
#include <linux/ctype.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>

#include "sa_task.h"
#include "sa_trace.h"

/* A retained PID object cannot refer to a new process after PID reuse. */
static DEFINE_MUTEX(sa_impt_lock);
static struct pid *sa_top_pid;
static struct pid *sa_audio_pid;
static bool sa_launcher;

static pid_t sa_live_tgid(struct pid *pid)
{
	struct task_struct *task;
	pid_t nr = 0;

	rcu_read_lock();
	task = pid_task(pid, PIDTYPE_TGID);
	if (task && !(task->flags & PF_KTHREAD) && atomic_read(&task->signal->live))
		nr = pid_vnr(pid);
	rcu_read_unlock();
	return nr;
}

static ssize_t sa_impt_read(struct file *file, char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	char buf[64];
	pid_t top, audio;
	int len;

	if (!sa_system_caller())
		return -EPERM;
	mutex_lock(&sa_impt_lock);
	top = sa_live_tgid(sa_top_pid);
	audio = sa_live_tgid(sa_audio_pid);
	len = scnprintf(buf, sizeof(buf), "top(%d %u) au(%d)\n",
			top, top && sa_launcher, audio);
	mutex_unlock(&sa_impt_lock);
	return simple_read_from_buffer(ubuf, count, ppos, buf, len);
}

static ssize_t sa_impt_write(struct file *file, const char __user *ubuf,
			     size_t count, loff_t *ppos)
{
	struct pid *pid = NULL, *old;
	char buf[48], *cmd, *arg;
	bool launcher, audio;
	int nr, ret;

	if (!sa_system_caller())
		return -EPERM;
	if (!count || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	if (memchr(buf, '\0', count))
		return -EINVAL;
	buf[count] = '\0';
	arg = strim(buf);
	cmd = strsep(&arg, " \t");
	if (!arg)
		return -EINVAL;
	launcher = !strcmp(cmd, "fgLauncher");
	audio = !strcmp(cmd, "au");
	if (!launcher && !audio && strcmp(cmd, "fg"))
		return -EINVAL;
	arg = skip_spaces(arg);
	if (!isdigit(*arg))
		return -EINVAL;
	ret = kstrtoint(arg, 10, &nr);
	if (ret)
		return ret;

	if (nr) {
		pid = find_get_pid(nr);
		if (!sa_live_tgid(pid)) {
			put_pid(pid);
			return -ESRCH;
		}
	}

	mutex_lock(&sa_impt_lock);
	if (audio) {
		old = sa_audio_pid;
		sa_audio_pid = pid;
	} else {
		old = sa_top_pid;
		sa_top_pid = pid;
		sa_launcher = nr && launcher;
	}
	mutex_unlock(&sa_impt_lock);
	put_pid(old);
	trace_oplus_sa_marker(cmd, nr, 0, 0);
	*ppos = 0;
	return count;
}

static const struct proc_ops sa_impt_ops = {
	.proc_read = sa_impt_read,
	.proc_write = sa_impt_write,
	.proc_lseek = default_llseek,
};

int __init sa_impt_proc_init(struct proc_dir_entry *parent)
{
	struct proc_dir_entry *node;

	node = proc_create("sched_impt_task", 0660, parent, &sa_impt_ops);
	if (!node)
		return -ENOMEM;
	proc_set_user(node, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	return 0;
}
