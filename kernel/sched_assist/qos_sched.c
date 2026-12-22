// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025 Oplus. All rights reserved.
 */

/*
 * ColorOS 17 QoS levels: /proc/oplus_qos_sched/{qos_level,qos_lut,qos_task_*}, used by system_server
 * (QosSchedulerManager, /system_ext/lib64/qos_sched.so). Ported from OPPO's m-sm8450 qos_sched.c to 4.19:
 *  - built in (device_initcall), file_operations instead of proc_ops;
 *  - the per-task fields (qos_level, qos_recover_prio, qs_mutex) are in task_struct, not oplus_task_struct;
 *  - the latency part (SCHED_QOS_LATENCY_MAGIC) goes to the ux_state of sa_ux_task.c, write_task_ux();
 *  - android_rvh_wake_up_new_task is a direct call from wake_up_new_task() (qs_task_inherit_qos_level());
 *  - dropped: the android_vh_setscheduler_uclamp trace handler (ftrace only, and it read an
 *    uninitialised buffer), the sm8750 cgroup qos_level/qos_latency files (qos_sched.so does not use them).
 */
#include <linux/err.h>
#include <linux/types.h>
#include <linux/version.h>
#include <linux/compat.h>
#include <linux/proc_fs.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/sched/prio.h>
#include <linux/sched/rt.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched.h>
#include <../kernel/sched/sched.h>
#include <uapi/linux/sched/types.h>

#include "sched_assist_common.h"
#include "qos_sched.h"
#include "qos_sched_lut.h"

#define ROOT_UID	0
#define SYSTEM_UID	1000

/* 5.10 sa_common.h */
#define SCHED_QOS_LATENCY_MAGIC_MASK	(0xF00000000)
#define SCHED_QOS_LATENCY_MAGIC_SHIFT	32
#define SCHED_QOS_LATENCY_MAGIC	3
#define SCHED_PIDQOS_ACTIVE_MAGIC_MASK	(0x1000000)
#define SCHED_PIDQOS_ACTIVE_MAGIC_SHIFT	24
#define SCHED_PIDQOS_ACTIVE_MAGIC	1


#define INVALID_VAL (INT_MIN)

#define VERSION	"1.0"			/* Module version */

#define QOS_SCHED_DIR "oplus_qos_sched"
#define QOS_PID_LEVEL_MASK 0xFFFFFF

static struct proc_dir_entry *qos_sched_dir;
static int local_per_task_read_pid;

atomic_long_t latency_pid;
atomic_long_t uclamp_pid;
atomic_long_t prio_pid;

typedef struct qos_sched_node {
	char *name;
	umode_t mode;
	const struct file_operations *opts;
} qos_sched_node_t;

static bool qs_authorized(void)
{
	kuid_t uid = current_euid();

	return uid_eq(uid, GLOBAL_ROOT_UID) ||
		uid_eq(uid, KUIDT_INIT(SYSTEM_UID));
}

static int qs_get_task_qos_level(struct task_struct *p)
{
	return READ_ONCE(p->qos_level);
}

static int qs_set_task_uclamp(struct task_struct *task, int min, int max)
{
	u64 uclamp_flag = SCHED_FLAG_UTIL_CLAMP;
	struct sched_attr attr = { };
	int ret;

	if (QOS_SCHED_UCLAMP_DEFAULT == min)
		uclamp_flag &= ~SCHED_FLAG_UTIL_CLAMP_MIN;

	if (QOS_SCHED_UCLAMP_DEFAULT == max)
		uclamp_flag &= ~SCHED_FLAG_UTIL_CLAMP_MAX;

	if (min < QOS_SCHED_UCLAMP_DEFAULT || max < QOS_SCHED_UCLAMP_DEFAULT)
		return -EINVAL;
	if (!uclamp_flag)
		return 0;
	if (!task || !pid_alive(task))
		return -ESRCH;

	/* QOS_SCHED_UCLAMP_RESET is -1, which drops the clamp of the task */
	attr.sched_util_min = min;
	attr.sched_util_max = max;
	/* nocheck bypasses the syscall's KEEP_POLICY translation in 4.19. */
	attr.sched_policy = -1;
	if (rt_policy(task->policy))
		attr.sched_priority = task->rt_priority;
	attr.sched_flags = SCHED_FLAG_KEEP_ALL | uclamp_flag;
	ret = sched_setattr_nocheck(task, &attr);
	if (!ret)
		WRITE_ONCE(task->qos_uclamp,
			   min != QOS_SCHED_UCLAMP_RESET || max != QOS_SCHED_UCLAMP_RESET);

	return ret;
}

static int qs_set_task_prio(struct task_struct *p, int prio, int policy)
{
	int recover = READ_ONCE(p->qos_recover_prio);
	int original, ret = 0;
	bool reset = prio == QOS_SCHED_PRIO_RESET;

	if (prio == QOS_SCHED_PRIO_DEFAULT)
		return 0;
	if (reset) {
		if (recover < 0)
			return 0;
		policy = recover % 10;
		prio = recover / 10;
	}
	if (prio < 0 || prio >= MAX_PRIO || dl_policy(p->policy))
		return -EINVAL;

	/* Never invoke scheduling-class callbacks before initial attachment. */
	if (READ_ONCE(p->state) == TASK_NEW)
		return 0;
	original = (rt_policy(p->policy) ? MAX_RT_PRIO - 1 - p->rt_priority :
		    p->static_prio) * 10 + p->policy;
	if (rt_prio(prio)) {
		struct sched_param param = {
			.sched_priority = MAX_RT_PRIO - 1 - prio,
		};

		if (!rt_policy(policy))
			return -EINVAL;
		ret = sched_setscheduler(p, policy, &param);
	} else {
		struct sched_attr attr = {
			.sched_policy = policy,
			.sched_nice = PRIO_TO_NICE(prio),
		};

		if (!fair_policy(policy) && !idle_policy(policy))
			return -EINVAL;
		if (p->policy != policy)
			ret = sched_setattr_nocheck(p, &attr);
		else
			set_user_nice(p, attr.sched_nice);
	}
	if (!ret) {
		if (reset)
			WRITE_ONCE(p->qos_recover_prio, -1);
		else if (recover < 0)
			WRITE_ONCE(p->qos_recover_prio, original);
	}
	return ret;
}

/*task qos support prio/latency/uclamp setting*/
static int qs_set_task_qos(struct task_struct *p, struct qos_lut_item *item)
{
	int prio, ret;
	s64 latency;
	u8 latency_magic;

	if (!item)
		return -EINVAL;

	prio = item->share_or_prio.prio;

	/*sched policy deafault setting*/
	ret = qs_set_task_prio(p, prio, rt_prio(prio) ? SCHED_FIFO : SCHED_NORMAL);
	if (ret)
		return ret;

	ret = qs_set_task_uclamp(p, item->uclamp_min, item->uclamp_max);
	if (ret)
		return ret;

	/*qos latency setting*/
	latency = item->latency;
	latency_magic = (latency & SCHED_QOS_LATENCY_MAGIC_MASK) >> SCHED_QOS_LATENCY_MAGIC_SHIFT;
	if (SCHED_QOS_LATENCY_MAGIC == latency_magic) {
		latency &= ~(SCHED_QOS_LATENCY_MAGIC_MASK);
		write_task_ux(p->tgid, p->pid, (int)latency, true);
	}
	return 0;
}

static int qs_set_qos_level_task(struct task_struct *p, struct qos_lut_item *item)
{
	int ret;

	mutex_lock(&p->qs_mutex);
	ret = qs_set_task_qos(p, item);
	if (!ret)
		WRITE_ONCE(p->qos_level, item->qos_level);
	mutex_unlock(&p->qs_mutex);
	return ret;
}

static int qs_set_qos_level_by_tid(int tid, struct qos_lut_item *item)
{
	struct task_struct *p;
	int ret;

	if (IS_ERR_OR_NULL(item))
		return -ESRCH;

	rcu_read_lock();
	p = find_task_by_vpid(tid);
	if (IS_ERR_OR_NULL(p)) {
		rcu_read_unlock();
		return -ESRCH;
	}
	get_task_struct(p);
	rcu_read_unlock();

	ret = qs_set_qos_level_task(p, item);
	put_task_struct(p);
	return ret;
}

static int qs_set_qos_level_by_pid(int pid, struct qos_lut_item *item, bool pid_qos_active)
{
	struct task_struct *p, *t;
	struct task_struct **tasks;
	int n, cnt, i, ret = 0;

	rcu_read_lock();
	p = find_task_by_vpid(pid);
	if (IS_ERR_OR_NULL(p)) {
		rcu_read_unlock();
		return -ESRCH;
	}
	get_task_struct(p);
	rcu_read_unlock();

	/*
	 * Hold references across the sleeping scheduler operations. Reject a
	 * snapshot overflow rather than silently skipping existing threads.
	 * Activation still races forks between this snapshot and publication.
	 */
	n = get_nr_threads(p) + 8;
	tasks = kmalloc_array(n, sizeof(*tasks), GFP_KERNEL);
	if (!tasks) {
		put_task_struct(p);
		return -ENOMEM;
	}
	cnt = 0;
	rcu_read_lock();
	for_each_thread(p, t) {
		if (cnt < n) {
			get_task_struct(t);
			tasks[cnt++] = t;
		} else {
			ret = -EAGAIN;
			break;
		}
	}
	rcu_read_unlock();
	for (i = 0; i < cnt; i++) {
		if (!ret)
			ret = qs_set_qos_level_task(tasks[i], item);
		put_task_struct(tasks[i]);
	}
	kfree(tasks);

	if (!ret) {
		mutex_lock(&p->qs_mutex);
		WRITE_ONCE(p->qos_level, (item->qos_level & QOS_PID_LEVEL_MASK) |
			   (pid_qos_active << SCHED_PIDQOS_ACTIVE_MAGIC_SHIFT));
		mutex_unlock(&p->qs_mutex);
	}
	put_task_struct(p);

	return ret;
}

static long qs_ctrl_ioctl(struct file *file, unsigned int cmd,
			  unsigned long __arg)
{
	struct qos_sched_ioctl_data data;
	void __user *arg = (void __user *) __arg;
	long ret = 0;
	int i = 0;
	int qos_level_pid;
	bool pid_qos_active;
	struct qos_lut_item item;


	if (!qs_authorized())
		return -EPERM;

	if (_IOC_TYPE(cmd) != QOS_SCHED_MAGIC ||
		_IOC_NR(cmd) >= SET_LEVEL_MAX) {
		return -EINVAL;
	}

	if (copy_from_user(&data, (void __user *)arg, sizeof(data))) {
		pr_err("Invalid address!!!");
		return -EFAULT;
	}

	switch (cmd) {
	case IOCTL_SET_TID_LEVEL:
		if (!qs_get_lut_item(data.level, QOS_LUT_TASK, &item)) {
			pr_err("No lut item\n");
			return -EINVAL;
		}
		pr_debug("IOCTL: Set TID: %d with level: %d\n",
			data.info.tid, data.level);
		ret = qs_set_qos_level_by_tid(data.info.tid, &item);
		break;

	case IOCTL_SET_PID_LEVEL:
		qos_level_pid = data.level & QOS_PID_LEVEL_MASK;
		pid_qos_active = data.level >> SCHED_PIDQOS_ACTIVE_MAGIC_SHIFT ? 1 : 0;
		if (!qs_get_lut_item(qos_level_pid, QOS_LUT_PROCESS, &item)) {
			pr_err("No lut item\n");
			return -EINVAL;
		}
		pr_debug("IOCTL: Set PID: %d with level: %d\n",
		       data.info.pid, data.level);
		ret = qs_set_qos_level_by_pid(data.info.pid, &item, pid_qos_active);
		break;

	case IOCTL_SET_TID_ARRAY_LEVEL:
		if (!qs_get_lut_item(data.level, QOS_LUT_TASK, &item)) {
			pr_err("No lut item\n");
			return -EINVAL;
		}
		pr_debug("IOCTL: Set TID Array with level: %d, count: %d\n",
			data.level, data.info.tarray.count);
		/* count is a user value, tids[] holds MAX_TIDS */
		if (data.info.tarray.count < 0 || data.info.tarray.count > MAX_TIDS)
			return -EINVAL;
		for (i = 0; i < data.info.tarray.count; i++) {
			ret = qs_set_qos_level_by_tid(data.info.tarray.tids[i], &item);
			if (ret)
				break;
		}
		break;
	default:
		/* ret = -EINVAL; */
		break;
	}

	return ret;
}

#ifdef CONFIG_COMPAT
static long qs_ctrl_compat_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	return qs_ctrl_ioctl(file, cmd, (unsigned long)(compat_ptr(arg)));
}

#endif

static int qs_ctrl_open(struct inode *inode, struct file *file)
{
	return 0;
}

static int qs_ctrl_release(struct inode *inode, struct file *file)
{
	return 0;
}

static ssize_t task_qos_level_write(struct file *file, const char __user *buf,
				    size_t count, loff_t *ppos)
{
	char buffer[8];
	int err, val;

	memset(buffer, 0, sizeof(buffer));

	if (count > sizeof(buffer) - 1)
		count = sizeof(buffer) - 1;

	if (copy_from_user(buffer, buf, count))
		return -EFAULT;

	buffer[count] = '\0';
	err = kstrtoint(strstrip(buffer), 10, &val);
	if (err)
		return err;

	WRITE_ONCE(local_per_task_read_pid, val);

	return count;
}

static ssize_t task_qos_level_read(struct file *file, char __user *buf,
				   size_t count, loff_t *ppos)
{
	char buffer[64];
	size_t len = 0;
	struct task_struct *task;
	int level = -1;
	int pid = READ_ONCE(local_per_task_read_pid);

	rcu_read_lock();
	task = find_task_by_vpid(pid);
	if (task) {
		level = qs_get_task_qos_level(task);
	}
	rcu_read_unlock();
	len = snprintf(buffer, sizeof(buffer), "pid: %d, level: %d\n",
			pid, level);

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static int write_qos_pid(const char __user *buf, size_t count,
			 atomic_long_t *qos_pid)
{
	char buffer[MAX_OUTPUT];
	char *str, *token;
	char opt_str[OPT_STR_MAX][13] = {"0", "0", "0"};
	int cnt = 0, err = 0, pid;
	bool process = false;
	struct task_struct *task;
	uid_t uid = task_uid(current).val;
	/* only accept qos from system server or performance binder */
	if (SYSTEM_UID != uid && ROOT_UID != uid) {
		return -EFAULT;
	}
	memset(buffer, 0, sizeof(buffer));

	if (count > sizeof(buffer) - 1)
		count = sizeof(buffer) - 1;

	if (copy_from_user(buffer, buf, count))
		return -EFAULT;

	buffer[count] = '\0';
	str = strstrip(buffer);
	while ((token = strsep(&str, " ")) && *token && (cnt < OPT_STR_MAX)) {
		strlcpy(opt_str[cnt], token, sizeof(opt_str[cnt]));
		cnt += 1;
	}

	if (cnt == OPT_STR_MAX) {
		err = kstrtoint(strstrip(opt_str[OPT_STR_VAL]), 10, &pid);
		if (err)
			return err;

		if (pid < 0 || pid > PID_MAX_DEFAULT)
			return -EFAULT;

		rcu_read_lock();
		task = find_task_by_vpid(pid);
		if (task)
			get_task_struct(task);
		rcu_read_unlock();

		if (!strncmp(opt_str[OPT_STR_PID], "p", 1)
			&& task && !thread_group_leader(task)) {
			put_task_struct(task);
			return -EFAULT;
		}
		if (task)
			put_task_struct(task);

		if (!strncmp(opt_str[OPT_STR_TYPE], "r", 1)) {
			if (!strncmp(opt_str[OPT_STR_PID], "p", 1))
				process = true;
			else if (strncmp(opt_str[OPT_STR_PID], "t", 1))
				return -EFAULT;

			atomic_long_set(qos_pid, (pid << QOS_TASK_PID_FLAG_BITS) | process);

			return 0;
		}
	}

	return -EFAULT;
}

static pid_t read_qos_pid(atomic_long_t *qos_pid, bool *group_leader)
{
	unsigned long pid = atomic_long_read(qos_pid);
	*group_leader = pid & QOS_TASK_PID_FLAG_MASK;

	return (pid_t)(pid >> QOS_TASK_PID_FLAG_BITS);
}

static bool qos_task_latency(struct task_struct *task)
{
	return test_task_ux(task);
}

static int qos_task_prio(struct task_struct *task)
{
	return task->prio;
}

static int qos_task_uclamp(struct task_struct *task)
{
	int uclamp = 0;
	uclamp += uclamp_eff_value(task, UCLAMP_MIN);
	uclamp += uclamp_eff_value(task, UCLAMP_MAX) * 1000;
	return uclamp;
}

#define QOS_SCHED_TASK_FILE(name) \
static ssize_t proc_task_##name##_write(struct file *file, \
		const char __user *buf, size_t count, loff_t *ppos) \
{ \
	int err; \
	err = write_qos_pid(buf, count, &name ## _pid); \
	if (err) \
		return err; \
	return count; \
} \
static ssize_t proc_task_##name##_read(struct file *file, \
			char __user *buf, size_t count, loff_t *ppos) \
{ \
	char buffer[MAX_OUTPUT]; \
	size_t len = 0; \
	bool group_leader = false; \
	struct task_struct *task, *t; \
	pid_t pid; \
\
	pid = read_qos_pid(& name ## _pid, &group_leader); \
\
	if (pid < 0 || pid > PID_MAX_DEFAULT) \
		return -EFAULT; \
\
	rcu_read_lock(); \
	task = find_task_by_vpid(pid); \
	if (task) \
		get_task_struct(task); \
	rcu_read_unlock(); \
\
	if (task) { \
		rcu_read_lock(); \
		if (group_leader) { \
			for_each_thread(task, t) { \
				len += snprintf(buffer + len, sizeof(buffer) - len, \
				"(%d %d) ", t->pid, qos_task_##name(t)); \
				if (len > MAX_GUARD_SIZE) { \
					len += snprintf(buffer + len, \
						sizeof(buffer) - len, "... "); \
					break; \
				} \
			} \
		} else { \
			len = snprintf(buffer, sizeof(buffer),  "(%d %d) ", \
					task->pid, qos_task_##name(task)); \
		} \
		put_task_struct(task); \
		rcu_read_unlock(); \
		buffer[len-1] = '\n'; \
	} \
\
	return simple_read_from_buffer(buf, count, ppos, buffer, len); \
} \
\
static const struct file_operations qos_task_##name##_proc_fops = { \
	.read	= proc_task_##name##_read, \
	.write	= proc_task_##name##_write, \
	.llseek	= default_llseek, \
}

QOS_SCHED_TASK_FILE(latency);
QOS_SCHED_TASK_FILE(prio);
QOS_SCHED_TASK_FILE(uclamp);

static const struct file_operations qos_sched_ctrl_fops = {
	.unlocked_ioctl = qs_ctrl_ioctl,
	.open = qs_ctrl_open,
	.release = qs_ctrl_release,
	.read = task_qos_level_read,
	.write = task_qos_level_write,
#ifdef CONFIG_COMPAT
	.compat_ioctl = qs_ctrl_compat_ioctl,
#endif
	.llseek = default_llseek,
};

static long qs_lut_ioctl(struct file *file, unsigned int cmd,
			 unsigned long __arg)
{
	int ret = 0;
	struct qos_lut_file *state = file->private_data;
	struct qos_lut_ioctl_request request;
	void __user *uarg = (void __user *)__arg;

	if (!qs_authorized())
		return -EPERM;

	if (_IOC_TYPE(cmd) != LUT_CTRL_MAGIC || _IOC_NR(cmd) > CTRL_LUT_MAX)
		return -EINVAL;
	if (copy_from_user(&request, uarg, sizeof(struct qos_lut_ioctl_request)))
		return -EFAULT;

	if (unlikely(request.type != QOS_LUT_TASK &&
		request.type != QOS_LUT_PROCESS &&
		request.type != QOS_LUT_GROUP)) {
		pr_err("invalid lut type %d\n", request.type);
		return -EINVAL;
	}
	pr_debug("%s: lut_size = %d, type = %d, version = %lld\n", __func__,
			request.lut_size, request.type, request.version);

	mutex_lock(&qs_lut_mutex);
	switch (cmd) {
	case IOCTL_GET_LUT_VERSION:
		request.version = qs_get_lut_version(request.type);
		if (copy_to_user(uarg, &request, sizeof(request)))
			ret = -EFAULT;
		break;
	case IOCTL_UPDATE_LUT_REQUEST:
		ret = qs_update_lut_request(&request, state);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&qs_lut_mutex);
	return ret;
}

static int qs_lut_open(struct inode *inode, struct file *file)
{
	file->private_data = kzalloc(sizeof(struct qos_lut_file), GFP_KERNEL);
	return file->private_data ? 0 : -ENOMEM;
}

static ssize_t qs_lut_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	return 0;
}

static int qs_lut_release(struct inode *inode, struct file *file)
{
	struct qos_lut_file *state = file->private_data;

	qs_put_lut(state->info);
	kfree(state);
	return 0;
}

static ssize_t qs_lut_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	return 0;
}

static void qs_lut_vma_open(struct vm_area_struct *vma)
{
	struct qos_lut_info *info = vma->vm_private_data;

	refcount_inc(&info->refs);
}

static void qs_lut_vma_close(struct vm_area_struct *vma)
{
	qs_put_lut(vma->vm_private_data);
}

static const struct vm_operations_struct qs_lut_vm_ops = {
	.open = qs_lut_vma_open,
	.close = qs_lut_vma_close,
};

static int qs_lut_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct qos_lut_file *state = file->private_data;
	struct qos_lut_info *info;
	unsigned long size = vma->vm_end - vma->vm_start;
	int ret = -EINVAL;

	if (!qs_authorized())
		return -EPERM;
	mutex_lock(&qs_lut_mutex);
	if (!qs_get_lut_ctl(state->type) || !state->info)
		goto out;
	info = state->info;
	if (vma->vm_pgoff || size > PAGE_SIZE << get_order(info->lut_size))
		goto out;
	ret = remap_pfn_range(vma, vma->vm_start, virt_to_pfn(info->mem),
			      size, vma->vm_page_prot);
	if (!ret) {
		vma->vm_ops = &qs_lut_vm_ops;
		vma->vm_private_data = info;
		/* mmap does not call open for the initial VMA. */
		qs_lut_vma_open(vma);
	}
 out:
	mutex_unlock(&qs_lut_mutex);
	return ret;
}
#ifdef CONFIG_COMPAT
static long qs_lut_table_compat_ioctl(struct file *file, unsigned int cmd,
				      unsigned long arg)
{
	return qs_lut_ioctl(file, cmd, (unsigned long)(compat_ptr(arg)));
}
#endif

static const struct file_operations qos_sched_lut_table_fops = {
	.unlocked_ioctl = qs_lut_ioctl,
	.open = qs_lut_open,
	.release = qs_lut_release,
	.read = qs_lut_read,
	.write = qs_lut_write,
	.mmap = qs_lut_mmap,
#ifdef CONFIG_COMPAT
	.compat_ioctl = qs_lut_table_compat_ioctl,
#endif
	.llseek = default_llseek,
};

static qos_sched_node_t qos_sched_entries[] = {
	{ "qos_level",	0660,	&qos_sched_ctrl_fops },
	{ "qos_lut", 		0660,	&qos_sched_lut_table_fops },
	{ "qos_task_latency",	0660,	&qos_task_latency_proc_fops },
	{ "qos_task_prio",	0660,	&qos_task_prio_proc_fops },
	{ "qos_task_uclamp",	0660,	&qos_task_uclamp_proc_fops },
	{ NULL,		0		},
};

static bool pid_qos_active(struct task_struct *p)
{
	int qs_lvl = READ_ONCE(p->qos_level);
	int active_magic;
	if (qs_lvl < 0)
		return false;

	active_magic = (qs_lvl & SCHED_PIDQOS_ACTIVE_MAGIC_MASK) >> SCHED_PIDQOS_ACTIVE_MAGIC_SHIFT;
	if (SCHED_PIDQOS_ACTIVE_MAGIC == active_magic)
		return true;

	return false;
}

/* called from wake_up_new_task() (was android_rvh_wake_up_new_task), before any scheduler lock is taken */
void qs_task_inherit_qos_level(struct task_struct *p)
{
	struct task_struct *leader = NULL;
	int qs_lvl = 0;
	struct qos_lut_item item;

	/* group leader's qos will be set successfully, ignore it*/
	if (thread_group_leader(p))
		return;

	rcu_read_lock();
	leader = p->group_leader;
	if (leader && pid_alive(leader)) {
		if (pid_qos_active(leader)) {
			qs_lvl = READ_ONCE(leader->qos_level);
			rcu_read_unlock();
			qs_lvl &= ~(SCHED_PIDQOS_ACTIVE_MAGIC_MASK);
			if (!qs_get_lut_item(qs_lvl, QOS_LUT_PROCESS, &item)) {
				pr_err("No lut item\n");
				return;
			}
			qs_set_qos_level_task(p, &item);
			return;
		}
	}
	rcu_read_unlock();
}

static int __init qos_sched_init(void)
{
	int ret = 0;
	qos_sched_node_t *entry;
	struct proc_dir_entry *node;

	BUILD_BUG_ON(sizeof(struct qos_lut_ioctl_request) != 16);
	BUILD_BUG_ON(sizeof(struct qos_sched_ioctl_data) != 264);
	BUILD_BUG_ON(sizeof(struct qos_lut_item) != 32);
	BUILD_BUG_ON(IOCTL_UPDATE_LUT_REQUEST != 0x40107001);
	BUILD_BUG_ON(IOCTL_SET_TID_LEVEL != 0x41087101);
	BUILD_BUG_ON(IOCTL_SET_PID_LEVEL != 0x41087102);
	BUILD_BUG_ON(IOCTL_SET_TID_ARRAY_LEVEL != 0x41087103);

	qos_sched_dir = proc_mkdir(QOS_SCHED_DIR, NULL);
	if (!qos_sched_dir) {
		pr_err("Couldn't create dir /proc/%s!", QOS_SCHED_DIR);
		ret = -ENOMEM;
		goto err_create_dir;
	}

	entry = qos_sched_entries;
	while (entry->name) {
		node = proc_create(entry->name, entry->mode,
				   qos_sched_dir, entry->opts);
		if (!node) {
			pr_err("Couldn't create node %s!", entry->name);
			ret = -ENOMEM;
			goto err_create_qos_attr;
		}
		proc_set_user(node, KUIDT_INIT(SYSTEM_UID), KGIDT_INIT(SYSTEM_UID));
		entry++;
	}
	pr_info("version %s init successfully.", VERSION);

	return ret;

err_create_qos_attr:
	remove_proc_subtree(QOS_SCHED_DIR, NULL);
err_create_dir:
	return ret;
}

device_initcall(qos_sched_init);
