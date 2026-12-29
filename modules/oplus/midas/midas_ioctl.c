/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (C) 2019-2020 Oplus. All rights reserved.
 */
#include <linux/hashtable.h>
#include <linux/vmalloc.h>
#include "midas_dev.h"

#define MIDAS_DEV_VERSION 0x100
#define MIDAS_GET_TIME_IN_STATE _IOR('m', 1, unsigned int)
#define MIDAS_SET_TRACK_UID _IOR('m', 2, unsigned int)
#define MIDAS_REMOVE_TRACK_UID _IOR('m', 3, unsigned int)
#define MIDAS_CLEAR_TRACK_UID _IOR('m', 4, unsigned int)
#define MIDAS_GET_VERSION _IOR('m', 5, int)
#define TRACK_UID_NUM 10

enum { TYPE_PROCESS = 1, TYPE_APP = 2 };

struct midas_window {
	struct midas_mmap_data data;
	DECLARE_HASHTABLE(index, 10);
	struct hlist_node nodes[CNT_MAX];
};

static DEFINE_SPINLOCK(midas_data_lock);
static DEFINE_MUTEX(snapshot_lock);
static struct midas_window *active_window, *spare_window;
static unsigned int tracked[TRACK_UID_NUM];

static bool track_process(uid_t uid)
{
	int i;

	if (!uid || uid == 1000)
		return true;
	for (i = 0; i < TRACK_UID_NUM; ++i)
		if (tracked[i] == uid)
			return true;
	return false;
}

static void account_locked(struct task_struct *p, uid_t uid, unsigned int type,
			   unsigned int state, u64 elapsed_ms)
{
	struct midas_window *win = active_window;
	struct midas_mmap_data *data = &win->data;
	unsigned int field = type == TYPE_PROCESS ? ID_PID : ID_UID;
	unsigned int id = type == TYPE_PROCESS ? task_pid_nr(p) : uid;
	struct hlist_node *node;
	struct id_entry *entry;
	unsigned int i;

	hlist_for_each(node, &win->index[hash_min(id, HASH_BITS(win->index))]) {
		entry = &data->entrys[node - win->nodes];
		if (entry->type == type && entry->id[field] == id) {
			entry->time_in_state[state] += elapsed_ms;
			return;
		}
	}
	if (data->cnt == CNT_MAX)
		return;

	i = data->cnt++;
	entry = &data->entrys[i];
	entry->type = type;
	entry->id[ID_UID] = uid;
	if (type == TYPE_PROCESS) {
		entry->id[ID_PID] = id;
		entry->id[ID_TGID] = task_tgid_nr(p);
		get_task_comm(entry->pid_name, p);
		get_task_comm(entry->tgid_name, p->group_leader);
	}
	entry->time_in_state[state] = elapsed_ms;
	hash_add(win->index, &win->nodes[i], id);
}

static void midas_record_task_times(void *unused, u64 cputime,
				    struct task_struct *p, unsigned int state)
{
	unsigned long flags;
	uid_t uid;
	u64 ms;

	if (state >= STATE_MAX)
		return;
	ms = DIV_ROUND_CLOSEST_ULL(cputime, NSEC_PER_MSEC);
	uid = from_kuid_munged(&init_user_ns, task_uid(p));
	spin_lock_irqsave(&midas_data_lock, flags);
	account_locked(p, uid, TYPE_APP, state, ms);
	if (track_process(uid))
		account_locked(p, uid, TYPE_PROCESS, state, ms);
	spin_unlock_irqrestore(&midas_data_lock, flags);
}

static void midas_snapshot(struct midas_mmap_data *dest)
{
	unsigned long flags;

	/* Keep the 2.4 MiB copy and reset outside the IRQ-disabled section. */
	mutex_lock(&snapshot_lock);
	spin_lock_irqsave(&midas_data_lock, flags);
	swap(active_window, spare_window);
	spin_unlock_irqrestore(&midas_data_lock, flags);
	memcpy(dest, &spare_window->data, sizeof(*dest));
	memset(spare_window, 0, sizeof(*spare_window));
	mutex_unlock(&snapshot_lock);
}

long midas_dev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	unsigned int __user *ptr = (unsigned int __user *)arg;
	unsigned int uid;
	unsigned long flags;
	int i, free_slot = -1, ret = 0;

	switch (cmd) {
	case MIDAS_GET_VERSION:
		return put_user(MIDAS_DEV_VERSION, ptr);
	case MIDAS_GET_TIME_IN_STATE:
		if (put_user(0, ptr))
			return -EFAULT;
		midas_snapshot(file->private_data);
		return 0;
	case MIDAS_CLEAR_TRACK_UID:
		spin_lock_irqsave(&midas_data_lock, flags);
		memset(tracked, 0, sizeof(tracked));
		spin_unlock_irqrestore(&midas_data_lock, flags);
		return 0;
	case MIDAS_SET_TRACK_UID:
	case MIDAS_REMOVE_TRACK_UID:
		/* The vendor ABI encodes these input commands as _IOR. */
		if (get_user(uid, ptr))
			return -EFAULT;
		break;
	default:
		return -ENOTTY;
	}

	spin_lock_irqsave(&midas_data_lock, flags);
	for (i = 0; i < TRACK_UID_NUM; i++) {
		if (tracked[i] == uid) {
			if (cmd == MIDAS_REMOVE_TRACK_UID)
				tracked[i] = 0;
			goto out;
		}
		if (!tracked[i])
			free_slot = i;
	}
	if (cmd == MIDAS_SET_TRACK_UID) {
		if (free_slot < 0)
			ret = -ENOSPC;
		else
			tracked[free_slot] = uid;
	}
out:
	spin_unlock_irqrestore(&midas_data_lock, flags);
	return ret;
}

int __init midas_accounting_init(void)
{
	int ret = -ENOMEM;

	active_window = vzalloc(sizeof(*active_window));
	spare_window = vzalloc(sizeof(*spare_window));
	if (active_window && spare_window) {
		ret = register_trace_android_vh_cpufreq_acct_update_power(
			midas_record_task_times, NULL);
		if (!ret)
			return 0;
	}
	vfree(spare_window);
	vfree(active_window);
	return ret;
}

void midas_accounting_exit(void)
{
	unregister_trace_android_vh_cpufreq_acct_update_power(
		midas_record_task_times, NULL);
	tracepoint_synchronize_unregister();
	vfree(spare_window);
	vfree(active_window);
}
