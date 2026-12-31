// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/oplus_sa_eas.h>
#include <linux/oplus_sched_assist.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>

#include "sa_task.h"
#include "sa_im.h"
#include "sa_ux.h"

/* Check every operation, including those on inherited descriptors. */
bool sa_system_caller(void)
{
	return uid_eq(current_euid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_euid(), KUIDT_INIT(1000));
}

bool sa_app_caller(void)
{
	uid_t appid = __kuid_val(current_euid()) % 100000;

	return appid == 1000 || (appid >= 10000 && appid <= 19999);
}

static_assert(ARRAY_SIZE(((struct task_struct *)0)->android_oem_data1) > SA_EXEC_ID);

int global_sched_assist_enabled = 1;
EXPORT_SYMBOL_GPL(global_sched_assist_enabled);
static int (*hmbird_update_ux_state_cb)(struct task_struct *p, int ux_state);

void hmbird_update_ux_state_cb_init(
	int (*func)(struct task_struct *p, int ux_state))
{
	WRITE_ONCE(hmbird_update_ux_state_cb, func);
}

u32 sa_task_static_system_ux(struct task_struct *task)
{
	u64 *data;
	u64 exec_id;
	u32 state;

	if (!task)
		return 0;
	data = task->android_oem_data1;
	/* Pair with smp_store_release() in sa_task_lock() on exec reset. */
	exec_id = smp_load_acquire(&data[SA_EXEC_ID]);
	state = READ_ONCE(data[SA_UX_STATE]);
	if (exec_id != READ_ONCE(task->self_exec_id))
		return 0;
	return state & SA_UX_TYPE_MASK;
}

bool sa_task_has_static_ux(struct task_struct *task)
{
	u64 *data;
	u64 exec_id;
	u32 state;

	if (!task)
		return false;
	data = task->android_oem_data1;
	/* Pair with smp_store_release() in sa_task_lock() on exec reset. */
	exec_id = smp_load_acquire(&data[SA_EXEC_ID]);
	state = READ_ONCE(data[SA_UX_STATE]);
	if (exec_id != READ_ONCE(task->self_exec_id))
		return false;
	return !!(state & (SA_UX_TYPE_MASK | SA_UX_APP_MASK));
}

/*
 * Safe under binder locks (node->lock -> proc->inner_lock -> pi_lock -> rq->lock).
 * Pre-filter sleeping and on-CPU tasks to avoid unnecessary rq lock traffic.
 */
bool sa_notify_hmbird_ux(struct task_struct *task, int ux_state)
{
	int (*cb)(struct task_struct *p, int ux_state);

	if (!task || task == current)
		return false;
	if (READ_ONCE(task->on_rq) != 1)
		return false;
#ifdef CONFIG_SMP
	if (READ_ONCE(task->on_cpu))
		return false;
#endif
	cb = READ_ONCE(hmbird_update_ux_state_cb);
	if (!cb)
		return false;
	cb(task, ux_state);
	return true;
}

int oplus_sa_get_ux_state(struct task_struct *task)
{
	u64 *data;
	u64 exec_id;
	u32 state = 0;

	if (!task)
		return 0;
	data = task->android_oem_data1;
	/* Pair with smp_store_release() in sa_task_lock() on exec reset. */
	exec_id = smp_load_acquire(&data[SA_EXEC_ID]);
	if (exec_id == READ_ONCE(task->self_exec_id))
		state = READ_ONCE(data[SA_UX_STATE]);
	state |= sa_binder_task_ux(task);
	return (int)state;
}
EXPORT_SYMBOL_GPL(oplus_sa_get_ux_state);

/* Return only the system-trusted low 32 bits; ignore app-writable high bits. */
unsigned long oplus_sa_get_im_flag(struct task_struct *task)
{
	u64 *data;
	u64 exec_id;
	u64 state;

	if (!task)
		return 0;
	data = task->android_oem_data1;
	/* Pair with smp_store_release() in sa_task_lock() on exec reset. */
	exec_id = smp_load_acquire(&data[SA_EXEC_ID]);
	state = READ_ONCE(data[SA_IM_STATE]);
	if (exec_id != READ_ONCE(task->self_exec_id))
		return 0;
	return lower_32_bits(state);
}
EXPORT_SYMBOL_GPL(oplus_sa_get_im_flag);

/* The caller holds a task reference. Never carry either mask across exec. */
static int sa_task_lock(struct task_struct *task)
{
	u64 *data = task->android_oem_data1;
	int ret;

	ret = down_read_killable(&task->signal->exec_update_lock);
	if (ret)
		return ret;

	task_lock(task);
	if (!pid_alive(task) || !task->mm ||
	    (task->flags & (PF_KTHREAD | PF_EXITING))) {
		task_unlock(task);
		up_read(&task->signal->exec_update_lock);
		return -ESRCH;
	}
	if (data[SA_EXEC_ID] != task->self_exec_id) {
		WRITE_ONCE(data[SA_IM_STATE], 0);
		WRITE_ONCE(data[SA_UX_STATE], 0);
		/* Publish both cleared masks before the new exec ID. */
		smp_store_release(&data[SA_EXEC_ID], task->self_exec_id);
	}
	return 0;
}

static void sa_task_unlock(struct task_struct *task)
{
	task_unlock(task);
	up_read(&task->signal->exec_update_lock);
}

long sa_task_ux(struct task_struct *task, bool app, bool write, u32 value)
{
	u64 *data = task->android_oem_data1;
	u32 state;
	int ret;

	ret = sa_task_lock(task);
	if (ret)
		return ret;

	state = data[SA_UX_STATE];
	if (write) {
		ret = sa_ux_update(state, value, app, &state);
		if (!ret)
			WRITE_ONCE(data[SA_UX_STATE], state);
	}
	sa_task_unlock(task);
	if (ret)
		return ret;
	if (write) {
		int (*cb)(struct task_struct *p, int ux_state);

		cb = READ_ONCE(hmbird_update_ux_state_cb);
		if (cb)
			cb(task, (int)state);
	}
	return state;
}

int sa_task_im(struct task_struct *task, bool app, bool write, u32 flag, u64 *result)
{
	u64 *data = task->android_oem_data1;
	u64 state;
	int ret;

	ret = sa_task_lock(task);
	if (ret)
		return ret;

	state = data[SA_IM_STATE];
	if (write) {
		ret = sa_im_update(state, app, flag, &state);
		if (!ret)
			WRITE_ONCE(data[SA_IM_STATE], state);
	}
	sa_task_unlock(task);
	if (!ret)
		*result = lower_32_bits(state) | upper_32_bits(state);
	return ret;
}

#ifdef CONFIG_OPLUS_SCHED_ASSIST_EAS
u32 oplus_sa_system_ux(struct task_struct *task)
{
	u64 *data = task->android_oem_data1;
	/* Pair with reset publication before sampling system UX bits. */
	u64 exec_id = smp_load_acquire(&data[SA_EXEC_ID]);
	u32 state = READ_ONCE(data[SA_UX_STATE]);

	if (exec_id != READ_ONCE(task->self_exec_id))
		return 0;
	return state & SA_UX_TYPE_MASK;
}
#endif
