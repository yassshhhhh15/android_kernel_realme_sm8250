// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2025 Oplus. All rights reserved.
 */
#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#define CREATE_TRACE_POINTS
#include "fdleak_trace.h"

#define FDLEAK_APPID		20120
#define FDLEAK_DCS_TAG		"CriticalLog"
#define FDLEAK_DCS_EVENTID	"oplus_fdleak"
#define FDLEAK_CHECK_LOG_TAG	"[fdleak_check] "
#define FDLEAK_COMM_LEN		24
#define THRESHOLD_LEN		10
#define MAX_SYMBOL_LEN		64
#define TASK_WHITE_LIST_MAX	128
#define MAX_REPORT_ENTRIES	128
#define FDLEAK_PROC_BUF_SIZE	2048

static char symbol[MAX_SYMBOL_LEN] = "get_unused_fd_flags";
module_param_string(symbol, symbol, sizeof(symbol), 0444);

static atomic_t fdleak_enable = ATOMIC_INIT(0);
static struct proc_dir_entry *fdleak_proc_entry;

struct fdleak_white_list_struct {
	char comm[FDLEAK_COMM_LEN];
	int load_threshold;
	int dump_threshold;
};

struct fdleak_report_entry {
	pid_t leader_pid;
	char leader_comm[FDLEAK_COMM_LEN];
	bool reported;
};

static struct fdleak_report_entry report_entries[MAX_REPORT_ENTRIES];
static DEFINE_SPINLOCK(report_lock);

static DEFINE_MUTEX(white_list_lock);
static struct fdleak_white_list_struct white_list[TASK_WHITE_LIST_MAX] = {
	{ "fdleak_example", 2048, 2560 },
	{ "composer", 19500, 20000 },
	{ "surfaceflinger", 19500, 20000 },
};

static long get_timestamp_ms(void)
{
	struct timespec64 now;

	ktime_get_real_ts64(&now);
	return (long)(timespec64_to_ns(&now) / NSEC_PER_MSEC);
}

static ssize_t fdleak_proc_read(struct file *file, char __user *buf,
				size_t count, loff_t *off)
{
	char *page;
	ssize_t ret;
	int len = 0;
	int i;

	page = kzalloc(FDLEAK_PROC_BUF_SIZE, GFP_KERNEL);
	if (!page)
		return -ENOMEM;

	len += scnprintf(page + len, FDLEAK_PROC_BUF_SIZE - len,
			 "fdleak_enable = %d\n\n", atomic_read(&fdleak_enable));

	mutex_lock(&white_list_lock);
	for (i = 0; i < ARRAY_SIZE(white_list); i++) {
		if (!white_list[i].comm[0])
			break;
		len += scnprintf(page + len, FDLEAK_PROC_BUF_SIZE - len,
				 "fdleak_detect_task = %s load_threshold = %d dump_threshold = %d\n",
				 white_list[i].comm,
				 white_list[i].load_threshold,
				 white_list[i].dump_threshold);
	}
	mutex_unlock(&white_list_lock);

	ret = simple_read_from_buffer(buf, count, off, page, len);
	kfree(page);
	return ret;
}

static ssize_t fdleak_proc_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *off)
{
	int tmp_load_threshold = 0;
	int tmp_dump_threshold = 0;
	char tmp_task[FDLEAK_COMM_LEN] = { 0 };
	char tmp_cmd[FDLEAK_COMM_LEN] = { 0 };
	int tmp_enable = 0;
	int ret;
	char buffer[64] = { 0 };
	int max_len[] = { FDLEAK_COMM_LEN, THRESHOLD_LEN, THRESHOLD_LEN };
	char delim[] = { ' ', ' ', '\n' };
	char *start, *end;
	size_t copy_len;
	int part;
	int i;

	copy_len = min(count, sizeof(buffer) - 1);
	if (copy_from_user(buffer, buf, copy_len)) {
		pr_err(FDLEAK_CHECK_LOG_TAG "%s: read proc input error\n", __func__);
		return -EFAULT;
	}

	buffer[copy_len] = '\0';
	if (sscanf(buffer, "%23s %d", tmp_cmd, &tmp_enable) == 2 &&
	    strcmp(tmp_cmd, "enable") == 0) {
		atomic_set(&fdleak_enable, tmp_enable ? 1 : 0);
		return count;
	}

	/* Validate the length of each of the 3 parts */
	start = buffer;
	for (part = 0; part < 3; part++) {
		end = strchr(start, delim[part]);
		if (!end || (end - start) > max_len[part])
			return -EINVAL;
		start = end + 1;
	}

	ret = sscanf(buffer, "%23s %d %d", tmp_task,
		     &tmp_load_threshold, &tmp_dump_threshold);
	if (ret != 3) {
		pr_err(FDLEAK_CHECK_LOG_TAG "%s: input error\n", __func__);
		return -EINVAL;
	}

	mutex_lock(&white_list_lock);
	for (i = 0; i < ARRAY_SIZE(white_list); i++) {
		if (white_list[i].comm[0] &&
		    strcmp(white_list[i].comm, tmp_task) == 0) {
			white_list[i].load_threshold = tmp_load_threshold;
			white_list[i].dump_threshold = tmp_dump_threshold;
			break;
		}
		if (!white_list[i].comm[0]) {
			strscpy(white_list[i].comm, tmp_task,
				sizeof(white_list[i].comm));
			white_list[i].load_threshold = tmp_load_threshold;
			white_list[i].dump_threshold = tmp_dump_threshold;
			break;
		}
	}
	mutex_unlock(&white_list_lock);

	return count;
}

static const struct proc_ops fdleak_proc_ops = {
	.proc_read = fdleak_proc_read,
	.proc_write = fdleak_proc_write,
	.proc_lseek = default_llseek,
};

static bool update_report_state(pid_t pid, const char *comm)
{
	bool should_report = false;
	unsigned long flags;
	int empty_slot = -1;
	int i;

	spin_lock_irqsave(&report_lock, flags);
	for (i = 0; i < MAX_REPORT_ENTRIES; i++) {
		if (report_entries[i].leader_pid == pid &&
		    !strncmp(report_entries[i].leader_comm, comm,
			     sizeof(report_entries[i].leader_comm))) {
			if (!report_entries[i].reported) {
				report_entries[i].reported = true;
				should_report = true;
			}
			goto unlock;
		}

		if (empty_slot == -1 && !report_entries[i].leader_pid)
			empty_slot = i;
	}

	if (empty_slot != -1) {
		report_entries[empty_slot].leader_pid = pid;
		strscpy(report_entries[empty_slot].leader_comm, comm,
			sizeof(report_entries[empty_slot].leader_comm));
		report_entries[empty_slot].reported = true;
		should_report = true;
	}

unlock:
	spin_unlock_irqrestore(&report_lock, flags);
	return should_report;
}

static int ret_handler(struct kretprobe_instance *kri, struct pt_regs *regs)
{
	char leader_comm[FDLEAK_COMM_LEN] = { 0 };
	const int fd = regs_return_value(regs);
	struct task_struct *leader;
	pid_t leader_pid = 0;

	if (!atomic_read(&fdleak_enable))
		return 0;
	if (fd != -EMFILE)
		return 0;

	rcu_read_lock();
	leader = rcu_dereference(current->group_leader);
	if (likely(leader && pid_alive(leader))) {
		leader_pid = leader->pid;
		scnprintf(leader_comm, sizeof(leader_comm), "%llu",
			  (unsigned long long)leader->start_time);
	}
	rcu_read_unlock();

	if (unlikely(!leader_pid))
		return 0;

	if (update_report_state(leader_pid, leader_comm)) {
		trace_oplus_fdleak(get_timestamp_ms(), FDLEAK_APPID,
				   FDLEAK_DCS_TAG, FDLEAK_DCS_EVENTID,
				   leader_pid, leader_comm);
		pr_info(FDLEAK_CHECK_LOG_TAG "FDLEAK[%s:%d] via [%s:%d]\n",
			leader_comm, leader_pid, current->comm, current->pid);
	}

	return 0;
}

static struct kretprobe g_krp = {
	.handler = ret_handler,
	.maxactive = 10,
};

static int __init fdleak_check_init(void)
{
	int ret;

	g_krp.kp.symbol_name = symbol;
	fdleak_proc_entry = proc_create("fdleak_detect", 0664, NULL,
					&fdleak_proc_ops);
	if (!fdleak_proc_entry) {
		pr_err(FDLEAK_CHECK_LOG_TAG "proc node fdleak_detect create failed\n");
		return -ENOMEM;
	}

	ret = register_kretprobe(&g_krp);
	if (ret < 0) {
		pr_err(FDLEAK_CHECK_LOG_TAG "register_kretprobe(%s) failed: %d\n",
		       symbol, ret);
		proc_remove(fdleak_proc_entry);
		fdleak_proc_entry = NULL;
		return ret;
	}

	pr_info(FDLEAK_CHECK_LOG_TAG "planted kretprobe at %pS\n", g_krp.kp.addr);
	return 0;
}

static void __exit fdleak_check_exit(void)
{
	unregister_kretprobe(&g_krp);
	proc_remove(fdleak_proc_entry);
	fdleak_proc_entry = NULL;
	pr_info(FDLEAK_CHECK_LOG_TAG "kretprobe at %pS unregistered\n",
		g_krp.kp.addr);
}

MODULE_DESCRIPTION("OPLUS fdleak check diagnostic driver");
MODULE_AUTHOR("Wei.Li");
MODULE_LICENSE("GPL");

module_init(fdleak_check_init);
module_exit(fdleak_check_exit);
