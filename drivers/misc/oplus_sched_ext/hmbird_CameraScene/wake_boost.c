// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Oplus. All rights reserved.
 */
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/sched/rt.h>
#include <linux/rwlock.h>
#include <linux/slab.h>
#include <linux/sysctl.h>

#include "../hmbird_II/hmbird_II.h"
#include "../hmbird_common.h"
#include "wake_boost.h"

#define WAKE_BOOST_MAX_HANDLE		10
#define WAKE_BOOST_PURGE_INTERVAL_MS	100

struct wake_boost_session {
	int              handle;
	pid_t            waker_tid;
	pid_t            filter_tgid;
	u32              duration_ms;
	u32              max_boost_cnt;
	u32              boost_cnt;
	unsigned long    expire_jiffies;
	struct list_head list;
};

static LIST_HEAD(wake_boost_session_list);
static DEFINE_RWLOCK(wake_boost_session_lock);
static int wake_boost_handle_next = 1;
static atomic_t wake_boost_global_enable = ATOMIC_INIT(0);
static atomic_t wake_boost_session_count = ATOMIC_INIT(0);
static unsigned long wake_boost_last_scan_jiffies;
static unsigned long wake_boost_expire_jiffies;

static bool wake_boost_session_expired(struct wake_boost_session *s)
{
	return time_after(jiffies, s->expire_jiffies) ||
	       s->boost_cnt >= s->max_boost_cnt;
}

static void wake_boost_remove_session_locked(struct wake_boost_session *s)
{
	list_del(&s->list);
	kfree(s);
	atomic_dec(&wake_boost_session_count);
	if (!atomic_read(&wake_boost_session_count))
		atomic_set(&wake_boost_global_enable, 0);
}

static void wake_boost_purge_expired_locked(void)
{
	struct wake_boost_session *s, *tmp;

	list_for_each_entry_safe(s, tmp, &wake_boost_session_list, list) {
		if (wake_boost_session_expired(s))
			wake_boost_remove_session_locked(s);
	}
}

static void wake_boost_purge_all_locked(void)
{
	struct wake_boost_session *s, *tmp;

	list_for_each_entry_safe(s, tmp, &wake_boost_session_list, list)
		wake_boost_remove_session_locked(s);
}

static void wake_boost_global_disable(void)
{
	write_lock(&wake_boost_session_lock);
	wake_boost_purge_all_locked();
	atomic_set(&wake_boost_global_enable, 0);
	WRITE_ONCE(wake_boost_expire_jiffies, 0);
	write_unlock(&wake_boost_session_lock);

	if (unlikely(hmbird_debug & HMBIRD_DEBUG_PRINTK))
		pr_info("wake_boost: globally disabled\n");
}

static void wake_boost_maybe_purge_expired_locked(void)
{
	unsigned long now = jiffies;

	if (time_before(now, wake_boost_last_scan_jiffies +
			msecs_to_jiffies(WAKE_BOOST_PURGE_INTERVAL_MS)))
		return;

	wake_boost_last_scan_jiffies = now;
	wake_boost_purge_expired_locked();
}

static int wake_boost_session_remove_matched(pid_t waker_tid,
					     pid_t filter_tgid)
{
	struct wake_boost_session *s, *tmp;
	bool found = false;

	write_lock(&wake_boost_session_lock);
	list_for_each_entry_safe(s, tmp, &wake_boost_session_list, list) {
		if (s->waker_tid != waker_tid)
			continue;
		if (filter_tgid && s->filter_tgid != filter_tgid)
			continue;
		wake_boost_remove_session_locked(s);
		found = true;
	}
	write_unlock(&wake_boost_session_lock);

	return found ? 0 : -ENOENT;
}

static void wake_boost_apply_match(struct task_struct *wakee,
				   struct wake_boost_session *s)
{
	oplus_task_cs_flag_update(wakee, OPLUS_TASK_CS_FLAG_WAKE_BOOST, true);
	WRITE_ONCE(wake_boost_expire_jiffies,
		    jiffies + msecs_to_jiffies(s->duration_ms));
}

static bool wake_boost_match_session(struct wake_boost_session *s,
				     struct task_struct *wakee)
{
	if (current->pid != s->waker_tid)
		return false;
	if (s->filter_tgid && wakee->tgid != s->filter_tgid)
		return false;
	if (wake_boost_session_expired(s))
		return false;
	return true;
}

static void wake_boost_ttwu_handler(struct task_struct *wakee)
{
	struct wake_boost_session *s, *tmp;

	if (!atomic_read(&wake_boost_global_enable) || !wakee)
		return;

	if (!atomic_read(&wake_boost_session_count))
		return;

	if (rt_prio(wakee->prio) || test_task_ux(wakee))
		return;

	if (!write_trylock(&wake_boost_session_lock))
		return;

	wake_boost_maybe_purge_expired_locked();

	list_for_each_entry_safe(s, tmp, &wake_boost_session_list, list) {
		if (!wake_boost_match_session(s, wakee))
			continue;

		wake_boost_apply_match(wakee, s);
		s->boost_cnt++;

		if (wake_boost_session_expired(s))
			wake_boost_remove_session_locked(s);
	}
	write_unlock(&wake_boost_session_lock);
}

static int wake_boost_validate_params(pid_t waker_tid, u32 duration_ms,
				      u32 max_boost_cnt)
{
	if (waker_tid <= 0)
		return -EINVAL;
	if (!duration_ms && !max_boost_cnt)
		return 0;
	if (duration_ms < WAKE_BOOST_DURATION_MIN_MS ||
	    duration_ms > WAKE_BOOST_DURATION_MAX_MS)
		return -EINVAL;
	if (!max_boost_cnt)
		return -EINVAL;
	return 0;
}

static int wake_boost_session_add(pid_t waker_tid, u32 duration_ms,
				  u32 max_boost_cnt, pid_t filter_tgid)
{
	struct wake_boost_session *s;
	struct task_struct *task;
	int handle, ret;

	ret = wake_boost_validate_params(waker_tid, duration_ms, max_boost_cnt);
	if (ret)
		return ret;

	if (!duration_ms && !max_boost_cnt)
		return wake_boost_session_remove_matched(waker_tid, filter_tgid);

	rcu_read_lock();
	task = find_task_by_vpid(waker_tid);
	if (!task) {
		rcu_read_unlock();
		return -ESRCH;
	}
	get_task_struct(task);
	rcu_read_unlock();

	s = kzalloc(sizeof(*s), GFP_KERNEL);
	put_task_struct(task);
	if (!s)
		return -ENOMEM;

	write_lock(&wake_boost_session_lock);
	wake_boost_purge_expired_locked();

	if (atomic_read(&wake_boost_session_count) >= WAKE_BOOST_MAX_HANDLE &&
	    !list_empty(&wake_boost_session_list)) {
		struct wake_boost_session *oldest;

		oldest = list_first_entry(&wake_boost_session_list,
					  struct wake_boost_session, list);
		wake_boost_remove_session_locked(oldest);
	}

	if (wake_boost_handle_next >= WAKE_BOOST_MAX_HANDLE)
		wake_boost_handle_next = 1;
	handle = wake_boost_handle_next++;

	s->handle = handle;
	s->waker_tid = waker_tid;
	s->filter_tgid = filter_tgid;
	s->duration_ms = duration_ms;
	s->max_boost_cnt = max_boost_cnt;
	s->boost_cnt = 0;
	s->expire_jiffies = jiffies + msecs_to_jiffies(duration_ms);

	list_add_tail(&s->list, &wake_boost_session_list);
	atomic_inc(&wake_boost_session_count);
	atomic_set(&wake_boost_global_enable, 1);
	write_unlock(&wake_boost_session_lock);

	if (unlikely(hmbird_debug & HMBIRD_DEBUG_PRINTK))
		pr_info("wake_boost: add handle=%d waker=%d filter=%d dur=%u max=%u\n",
			handle, waker_tid, filter_tgid, duration_ms,
			max_boost_cnt);

	return handle;
}

u8 wake_boost_consume(struct task_struct *p)
{
	unsigned long expire;

	if (!p)
		return 0;

	if (!oplus_task_cs_flag_test(p, OPLUS_TASK_CS_FLAG_WAKE_BOOST))
		return 0;
	oplus_task_cs_flag_update(p, OPLUS_TASK_CS_FLAG_WAKE_BOOST, false);

	expire = READ_ONCE(wake_boost_expire_jiffies);
	if (!expire || time_after(jiffies, expire))
		return 0;

	return 1;
}

static int wake_boost_format_read(char *buf, size_t size)
{
	struct wake_boost_session *s;
	int len = 0;

	read_lock(&wake_boost_session_lock);
	if (list_empty(&wake_boost_session_list)) {
		len = scnprintf(buf, size, "0\n");
		read_unlock(&wake_boost_session_lock);
		return len;
	}

	list_for_each_entry(s, &wake_boost_session_list, list) {
		len += scnprintf(buf + len, size - len,
				 "%d %d:%u:%u:%d\n",
				 s->handle, s->waker_tid, s->duration_ms,
				 s->max_boost_cnt, s->filter_tgid);
		if (len >= size)
			break;
	}
	read_unlock(&wake_boost_session_lock);

	return len;
}

int wake_boost_cfg_handler(const struct ctl_table *table,
			   int write, void *buffer, size_t *lenp,
			   loff_t *ppos)
{
	int ret;
	char buf[WAKE_BOOST_READ_BUF_SIZE];
	static DEFINE_MUTEX(mutex);

	struct ctl_table tmp = {
		.data = buf,
		.maxlen = sizeof(buf),
		.mode = table->mode,
	};

	mutex_lock(&mutex);
	if (!write) {
		ret = wake_boost_format_read(buf, sizeof(buf));
		if (ret < 0)
			goto unlock;
		tmp.maxlen = ret + 1;
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
	} else {
		u32 duration_ms, max_boost_cnt;
		pid_t waker_tid, filter_tgid;
		int n, handle, consumed = 0;

		tmp.maxlen = sizeof(buf);
		ret = proc_dostring(&tmp, write, buffer, lenp, ppos);
		if (ret)
			goto unlock;

		n = sscanf(buf, "%d%n", &waker_tid, &consumed);
		if (n == 1) {
			while (buf[consumed] == ' ' || buf[consumed] == '\t')
				consumed++;
			if (!buf[consumed] || buf[consumed] == '\n') {
				if (waker_tid == 0) {
					wake_boost_global_disable();
					ret = 0;
				} else {
					ret = -EINVAL;
				}
				goto unlock;
			}
		}

		n = sscanf(buf, "%d %u %u %d", &waker_tid, &duration_ms,
			   &max_boost_cnt, &filter_tgid);
		if (n != 4) {
			ret = -EINVAL;
			goto unlock;
		}

		handle = wake_boost(waker_tid, duration_ms, max_boost_cnt,
				    filter_tgid);
		if (handle < 0) {
			ret = handle;
			goto unlock;
		}
	}
unlock:
	mutex_unlock(&mutex);
	return ret;
}

int wake_boost(pid_t waker_tid, u32 duration_ms, u32 max_boost_cnt,
	       pid_t filter_tgid)
{
	return wake_boost_session_add(waker_tid, duration_ms, max_boost_cnt,
				      filter_tgid);
}

int wake_boost_init(void)
{
	int ret;

	ret = set_ttwu_callback(wake_boost_ttwu_handler);
	if (ret)
		return ret;

	pr_info("wake_boost: initialized\n");
	return 0;
}

void wake_boost_exit(void)
{
	set_ttwu_callback(NULL);

	write_lock(&wake_boost_session_lock);
	wake_boost_purge_all_locked();
	atomic_set(&wake_boost_global_enable, 0);
	WRITE_ONCE(wake_boost_expire_jiffies, 0);
	write_unlock(&wake_boost_session_lock);

	pr_info("wake_boost: exited\n");
}
