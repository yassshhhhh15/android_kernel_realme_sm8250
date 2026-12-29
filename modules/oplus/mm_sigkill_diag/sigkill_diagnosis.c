// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2030 Oplus. All rights reserved.
 *
 * Read-only SIGKILL origin ring buffer exposed at /proc/oplus_mem/sigkill_reason
 * to help userspace classify self-kill vs system-initiated kills.
 */

#define pr_fmt(fmt) "oplus_sigkill_diag: " fmt

#include <linux/cred.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/signal.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/tracepoint.h>
#include <linux/types.h>
#include <trace/hooks/signal.h>

#define SIGKILL_RECORD_SIZE	20
#define SYSTEM_UID		1000
#define APP_UID			10000
#define SIGKILL_REASON_BUF_LEN	1024
#define BUF_RESERVED_LEN	30

struct sigkill_record {
	u32 caller_pid;
	u32 caller_uid;
	u32 killer_pid;
	u32 killer_uid;
};

struct sigkill_records {
	struct sigkill_record array[SIGKILL_RECORD_SIZE];
	int index;
	int count;
	spinlock_t lock;
};

static struct sigkill_records *g_sigkill_records;
static struct proc_dir_entry *g_sigkill_reason_entry;

static ssize_t sigkill_reason_read(struct file *file, char __user *buf,
				   size_t count, loff_t *ppos)
{
	char kbuf[SIGKILL_REASON_BUF_LEN];
	int len = 0;
	int i, j;
	int start_index;
	unsigned long flags;

	spin_lock_irqsave(&g_sigkill_records->lock, flags);
	start_index = g_sigkill_records->index - 1;
	for (i = 0; i < g_sigkill_records->count; i++) {
		if (len >= SIGKILL_REASON_BUF_LEN - BUF_RESERVED_LEN) {
			pr_err("kbuf overflow\n");
			break;
		}
		j = start_index - i;
		if (j < 0)
			j += SIGKILL_RECORD_SIZE;
		len += scnprintf(kbuf + len, SIGKILL_REASON_BUF_LEN - 1 - len,
				 "%u,%u,%u,%u\n",
				 g_sigkill_records->array[j].killer_pid,
				 g_sigkill_records->array[j].killer_uid,
				 g_sigkill_records->array[j].caller_pid,
				 g_sigkill_records->array[j].caller_uid);
	}
	spin_unlock_irqrestore(&g_sigkill_records->lock, flags);

	return simple_read_from_buffer(buf, count, ppos, kbuf, len);
}

static const struct proc_ops proc_sigkill_reason_ops = {
	.proc_read	= sigkill_reason_read,
	.proc_lseek	= default_llseek,
};

/*
 * Self-kill filter:
 * 1) For uid >= 10000: killer_uid == caller_uid or killer_pid == caller_pid
 * 2) For 1000 <= uid < 10000: killer_pid == caller_pid
 */
static void record_sigkill_reason(void *unused, int sig,
				  struct task_struct *curr,
				  struct task_struct *p)
{
	const struct cred *curr_cred;
	const struct cred *p_cred;
	uid_t caller_uid;
	uid_t killer_uid;
	u32 caller_pid;
	u32 killer_pid;
	int index;
	unsigned long flags;

	if (sig != SIGKILL || !curr || !p)
		return;

	rcu_read_lock();
	curr_cred = __task_cred(curr);
	p_cred = __task_cred(p);
	if (!curr_cred || !p_cred) {
		rcu_read_unlock();
		return;
	}

	caller_uid = __kuid_val(curr_cred->uid);
	killer_uid = __kuid_val(p_cred->uid);
	rcu_read_unlock();

	caller_pid = curr->tgid;
	killer_pid = p->tgid;

	if (killer_uid < SYSTEM_UID)
		return;

	if (killer_uid < APP_UID && killer_pid != caller_pid)
		return;

	if (killer_uid >= APP_UID && killer_uid != caller_uid &&
	    killer_pid != caller_pid)
		return;

	spin_lock_irqsave(&g_sigkill_records->lock, flags);

	index = g_sigkill_records->index++;
	g_sigkill_records->array[index].caller_pid = caller_pid;
	g_sigkill_records->array[index].caller_uid = caller_uid;
	g_sigkill_records->array[index].killer_pid = killer_pid;
	g_sigkill_records->array[index].killer_uid = killer_uid;

	if (g_sigkill_records->index >= SIGKILL_RECORD_SIZE)
		g_sigkill_records->index = 0;

	if (g_sigkill_records->count < SIGKILL_RECORD_SIZE)
		g_sigkill_records->count++;

	spin_unlock_irqrestore(&g_sigkill_records->lock, flags);
}

static int __init sigkill_diagnosis_init(void)
{
	int ret;

	g_sigkill_records = kzalloc(sizeof(*g_sigkill_records), GFP_KERNEL);
	if (!g_sigkill_records)
		return -ENOMEM;

	spin_lock_init(&g_sigkill_records->lock);

	/* ZRAM owns the shared /proc/oplus_mem parent on SM8250. */
	g_sigkill_reason_entry = proc_create("oplus_mem/sigkill_reason", 0444,
					     NULL, &proc_sigkill_reason_ops);
	if (!g_sigkill_reason_entry) {
		pr_err("proc_create failed\n");
		ret = -ENOMEM;
		goto err_free_records;
	}

	ret = register_trace_android_vh_do_send_sig_info(record_sigkill_reason,
							 NULL);
	if (ret) {
		pr_err("register_trace_android_vh_do_send_sig_info failed: %d\n",
		       ret);
		goto err_remove_proc;
	}

	return 0;

err_remove_proc:
	proc_remove(g_sigkill_reason_entry);
	g_sigkill_reason_entry = NULL;
err_free_records:
	kfree(g_sigkill_records);
	g_sigkill_records = NULL;
	return ret;
}

static void __exit sigkill_diagnosis_exit(void)
{
	unregister_trace_android_vh_do_send_sig_info(record_sigkill_reason,
						   NULL);
	tracepoint_synchronize_unregister();

	proc_remove(g_sigkill_reason_entry);
	g_sigkill_reason_entry = NULL;

	kfree(g_sigkill_records);
	g_sigkill_records = NULL;
}

module_init(sigkill_diagnosis_init);
module_exit(sigkill_diagnosis_exit);

MODULE_DESCRIPTION("OPLUS read-only SIGKILL origin diagnosis");
MODULE_VERSION("1.0");
MODULE_LICENSE("GPL");
