// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 *
 * Observational shutdown stage monitor exposing /proc/shutdown_detect.
 * Tracks shutdown milestones strictly in memory (no raw block writes to
 * oplusreserve1/oplusreserve3, no forced BUG()/panic()). Destructive
 * shutdown_delay power-off action is opt-in via module param force_action.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/pm_wakeup.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/reboot.h>
#include <linux/rtc.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/signal.h>
#include <linux/string.h>
#include <linux/sysrq.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#include <soc/oplus/dfr/oplus_bsp_dfr_ubt.h>

#define SHUTDOWN_MAGIC			"ShutDown"
#define SHUTDOWN_MAGIC_LEN		16

#define TASK_INIT_COMM			"init"
#define SIG_SHUTDOWN			(SIGRTMIN + 0x12)

#define SHUTDOWN_STAGE_KERNEL		20
#define SHUTDOWN_STAGE_INIT		30
#define SHUTDOWN_STAGE_SYSTEMSERVER	40
#define SHUTDOWN_TIMEOUT_UMOUNT		31
#define SHUTDOWN_TIMEOUT_VOLUME		32
#define SHUTDOWN_TIMEOUT_SUBSYSTEM	43
#define SHUTDOWN_TIMEOUT_RADIOS		44
#define SHUTDOWN_TIMEOUT_PM		45
#define SHUTDOWN_TIMEOUT_AM		46
#define SHUTDOWN_TIMEOUT_BC		47
#define SHUTDOWN_STAGE_INIT_POFF	70
#define SHUTDOWN_STAGE_HARDWARE		100
#define SHUTDOWN_STAGE_UNKNOWN		101
#define SHUTDOWN_TRIGGER_RESTORE	102
#define SHUTDOWN_TRIGGER_STORE		103

#define SHUTDOWN_RUS_MIN		255
#define SHUTDOWN_TOTAL_TIME_MIN		60U
#define SHUTDOWN_TOTAL_TIME_MAX		600U
#define SHUTDOWN_DELAY_TIME_MAX		300U
#define SHUTDOWN_DEFAULT_NATIVE_TIME	60U
#define SHUTDOWN_DEFAULT_JAVA_TIME	60U
#define SHUTDOWN_DEFAULT_TOTAL_TIME	90U
#define SHUTDOWN_DELAY_ENABLE		192
#define SHUTDOWN_DELAY_DISABLE		128

#define COUNT_SHUTDOWN_STAGE		5

static bool force_action;
module_param(force_action, bool, 0644);
MODULE_PARM_DESC(force_action,
		 "Allow opt-in power-off on shutdown delay timeout (default: false, report-only)");

struct shutdown_stage_struct {
	long stage_id;
	u64 uptime;
	u64 utc;
};

struct shutdown_record_struct {
	char magic[SHUTDOWN_MAGIC_LEN];
	unsigned long action;
	struct shutdown_stage_struct stages[COUNT_SHUTDOWN_STAGE];
};

static DEFINE_MUTEX(shd_state_lock);
static DECLARE_COMPLETION(shd_abort_comp);

static struct proc_dir_entry *shd_proc_entry;
static struct wakeup_source *shutdown_ws;
static struct timer_list shutdown_timer;
static struct task_struct *shd_complete_monitor;
static struct task_struct *shutdown_task;
static bool ubt_initialized;

static unsigned int shutdown_phase;
static bool shutdown_detect_started;
static bool shutdown_detect_enable = true;
static bool is_poweroff;
static unsigned int gtotaltimeout = SHUTDOWN_DEFAULT_TOTAL_TIME;
static unsigned int gjavatimeout = SHUTDOWN_DEFAULT_JAVA_TIME;
static unsigned int gnativetimeout = SHUTDOWN_DEFAULT_NATIVE_TIME;

static u64 shutdown_systemserver_start_time;
static u64 shutdown_init_start_time;
static u64 shutdown_kernel_start_time;

unsigned int g_shutdown_flag;
EXPORT_SYMBOL_GPL(g_shutdown_flag);

static struct shutdown_record_struct current_shutdown_record = {
	.magic = SHUTDOWN_MAGIC,
	.stages = {
		{ SHUTDOWN_STAGE_SYSTEMSERVER },
		{ SHUTDOWN_STAGE_INIT },
		{ SHUTDOWN_STAGE_INIT_POFF },
		{ SHUTDOWN_STAGE_KERNEL },
		{ SHUTDOWN_STAGE_HARDWARE },
	},
};

static struct shutdown_record_struct last_shutdown_record;

static u64 get_uptime_ms(void)
{
	struct timespec64 ts;

	ktime_get_boottime_ts64(&ts);
	return (u64)ts.tv_sec * MSEC_PER_SEC + ts.tv_nsec / NSEC_PER_MSEC;
}

static u64 current_boot_sec(void)
{
	struct timespec64 ts;

	ktime_get_boottime_ts64(&ts);
	return (u64)ts.tv_sec;
}

static void record_shutdown_stage_locked(long stage_id)
{
	struct timespec64 ts;
	size_t i;

	ktime_get_real_ts64(&ts);
	for (i = 0; i < COUNT_SHUTDOWN_STAGE; i++) {
		if (current_shutdown_record.stages[i].stage_id == stage_id) {
			current_shutdown_record.stages[i].uptime = get_uptime_ms();
			current_shutdown_record.stages[i].utc = (u64)ts.tv_sec;
			break;
		}
	}
}

static const char *get_shutdown_stage_name(long stage_id)
{
	switch (stage_id) {
	case SHUTDOWN_STAGE_KERNEL:
		return "SHUTDOWN_STAGE_KERNEL";
	case SHUTDOWN_STAGE_INIT:
		return "SHUTDOWN_STAGE_INIT";
	case SHUTDOWN_STAGE_SYSTEMSERVER:
		return "SHUTDOWN_STAGE_SYSTEMSERVER";
	case SHUTDOWN_STAGE_INIT_POFF:
		return "SHUTDOWN_STAGE_INIT_POFF";
	case SHUTDOWN_STAGE_HARDWARE:
		return "SHUTDOWN_STAGE_HARDWARE";
	default:
		return "SHUTDOWN_STAGE_UNKNOWN";
	}
}

static const char *get_action_name(unsigned long action)
{
	switch (action) {
	case SYS_RESTART:
		return "SYS_RESTART";
	case SYS_HALT:
		return "SYS_HALT";
	case SYS_POWER_OFF:
		return "SYS_POWER_OFF";
	default:
		return "SHUTDOWN_STAGE_UNKNOWN";
	}
}

static int shutdown_kthread(void *data)
{
	while (!kthread_should_stop()) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (kthread_should_stop())
			break;
		schedule();
		if (kthread_should_stop())
			break;
		if (READ_ONCE(force_action)) {
			pr_err("shutdown delay timeout expired, force_action=1 -> power off\n");
			kernel_power_off();
		} else {
			pr_err("shutdown delay timeout expired (report-only, force_action=0)\n");
		}
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

static void shutdown_timer_func(struct timer_list *t)
{
	struct task_struct *task = READ_ONCE(shutdown_task);

	if (task)
		wake_up_process(task);
}

static int store_current_shutdown_record(struct notifier_block *nb,
					 unsigned long action, void *data)
{
	mutex_lock(&shd_state_lock);
	record_shutdown_stage_locked(SHUTDOWN_STAGE_HARDWARE);
	current_shutdown_record.action = action;
	last_shutdown_record = current_shutdown_record;
	mutex_unlock(&shd_state_lock);

	pr_info("captured in-memory shutdown record action=%s\n",
		get_action_name(action));
	return NOTIFY_DONE;
}

static struct notifier_block reboot_nb = {
	.notifier_call = store_current_shutdown_record,
	.priority = INT_MIN,
};

static struct task_struct *find_task_by_comm_ref(const char *comm)
{
	struct task_struct *p;
	struct task_struct *found = NULL;

	rcu_read_lock();
	for_each_process(p) {
		if (!strncmp(p->comm, comm, TASK_COMM_LEN)) {
			get_task_struct(p);
			found = p;
			break;
		}
	}
	rcu_read_unlock();

	return found;
}

static void shutdown_dump_ubt(void)
{
	static const char *const key_processes[] = {
		"surfaceflinger",
		"Binder:vold",
		"init",
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(key_processes); i++) {
		struct task_struct *target =
			find_task_by_comm_ref(key_processes[i]);

		if (target) {
			dump_userspace_bt(target);
			put_task_struct(target);
		}
	}
}

static void shutdown_dump_android_log(void)
{
	struct task_struct *sd_init = find_task_by_comm_ref(TASK_INIT_COMM);

	if (!sd_init)
		return;

	pr_info("sending signal %d to init for shutdown diagnostics\n",
		SIG_SHUTDOWN);
	send_sig_info(SIG_SHUTDOWN, SEND_SIG_NOINFO, sd_init);
	put_task_struct(sd_init);
}

static int shutdown_detect_func(void *dummy)
{
	unsigned int phase;
	unsigned int total_sec;
	unsigned long rem;

	mutex_lock(&shd_state_lock);
	total_sec = gtotaltimeout;
	mutex_unlock(&shd_state_lock);

	rem = wait_for_completion_timeout(&shd_abort_comp,
					  msecs_to_jiffies(total_sec * MSEC_PER_SEC));
	if (rem || kthread_should_stop())
		goto out;

	mutex_lock(&shd_state_lock);
	phase = shutdown_phase;
	mutex_unlock(&shd_state_lock);

	pr_err("shutdown timeout reached (%us) at phase=%u (report-only)\n",
	       total_sec, phase);
	handle_sysrq('w');
	handle_sysrq('l');

	if (phase == SHUTDOWN_STAGE_INIT ||
	    phase == SHUTDOWN_TIMEOUT_UMOUNT ||
	    phase == SHUTDOWN_TIMEOUT_VOLUME)
		shutdown_dump_ubt();

	if (phase >= SHUTDOWN_STAGE_INIT && READ_ONCE(force_action))
		shutdown_dump_android_log();

out:
	mutex_lock(&shd_state_lock);
	if (shd_complete_monitor == current) {
		shd_complete_monitor = NULL;
		shutdown_detect_started = false;
	}
	mutex_unlock(&shd_state_lock);
	while (!kthread_should_stop()) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (kthread_should_stop())
			break;
		schedule();
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

static void start_monitor_thread_locked(void)
{
	struct task_struct *t;

	if (shd_complete_monitor)
		return;

	reinit_completion(&shd_abort_comp);
	t = kthread_run(shutdown_detect_func, NULL, "shutdown_detect_thread");
	if (IS_ERR(t)) {
		pr_err("cannot start shutdown_detect_thread: %ld\n",
		       PTR_ERR(t));
		return;
	}

	get_task_struct(t);
	shd_complete_monitor = t;
	shutdown_detect_started = true;
}

static void ensure_shutdown_kthread_locked(void)
{
	struct task_struct *t;

	if (READ_ONCE(shutdown_task))
		return;

	t = kthread_run(shutdown_kthread, NULL, "shutdown_kthread");
	if (IS_ERR(t)) {
		pr_err("cannot create shutdown_kthread: %ld\n", PTR_ERR(t));
		return;
	}

	WRITE_ONCE(shutdown_task, t);
}

static ssize_t shutdown_detect_trigger(struct file *filp,
				       const char __user *ubuf,
				       size_t cnt, loff_t *data)
{
	char buf[64];
	unsigned long val = 0;
	unsigned int delay_sec;
	unsigned int temp;
	u64 now_sec;
	int ret;

	if (cnt >= sizeof(buf))
		return -EINVAL;

	if (copy_from_user(buf, ubuf, cnt))
		return -EFAULT;
	buf[cnt] = '\0';

	ret = kstrtoul(buf, 0, &val);
	if (ret < 0)
		return ret;

	now_sec = current_boot_sec();

	mutex_lock(&shd_state_lock);
	if (!shutdown_detect_enable && val != 0) {
		mutex_unlock(&shd_state_lock);
		return -EPERM;
	}

	record_shutdown_stage_locked((long)val);

	if (val == SHUTDOWN_STAGE_INIT_POFF) {
		is_poweroff = true;
		val = SHUTDOWN_STAGE_INIT;
	}

	if (val > SHUTDOWN_RUS_MIN) {
		gnativetimeout = val % 16;
		gjavatimeout = ((val - gnativetimeout) % 256) / 16;
		temp = val / 256;
		gtotaltimeout = clamp(temp, SHUTDOWN_TOTAL_TIME_MIN,
				      SHUTDOWN_TOTAL_TIME_MAX);
		pr_info("rus config native=%u java=%u total=%u\n",
			gnativetimeout, gjavatimeout, gtotaltimeout);
		mutex_unlock(&shd_state_lock);
		return cnt;
	}

	if (val >= SHUTDOWN_DELAY_ENABLE) {
		delay_sec = min_t(unsigned int,
				  (val - SHUTDOWN_DELAY_ENABLE) * 5,
				  SHUTDOWN_DELAY_TIME_MAX);
		ensure_shutdown_kthread_locked();
		if (shutdown_ws)
			__pm_stay_awake(shutdown_ws);
		mod_timer(&shutdown_timer, jiffies + msecs_to_jiffies(delay_sec * MSEC_PER_SEC));
		pr_info("shutdown delay armed: %us (force_action=%d)\n",
			delay_sec, READ_ONCE(force_action));
		mutex_unlock(&shd_state_lock);
		return cnt;
	}

	if (val == SHUTDOWN_DELAY_DISABLE) {
		timer_delete_sync(&shutdown_timer);
		if (shutdown_ws)
			__pm_relax(shutdown_ws);
		pr_info("shutdown delay disabled\n");
		mutex_unlock(&shd_state_lock);
		return cnt;
	}

	switch (val) {
	case 0:
		shutdown_detect_enable = false;
		shutdown_detect_started = false;
		shutdown_phase = 0;
		complete_all(&shd_abort_comp);
		timer_delete_sync(&shutdown_timer);
		if (shutdown_ws)
			__pm_relax(shutdown_ws);
		pr_info("shutdown detect aborted\n");
		break;
	case SHUTDOWN_STAGE_KERNEL:
		shutdown_kernel_start_time = now_sec;
		if (shutdown_init_start_time &&
		    (now_sec - shutdown_init_start_time) > gnativetimeout)
			pr_err("shutdown timeout in native init stage\n");
		else if (shutdown_systemserver_start_time &&
			 shutdown_init_start_time > shutdown_systemserver_start_time &&
			 (shutdown_init_start_time - shutdown_systemserver_start_time) > gjavatimeout)
			pr_err("shutdown timeout in system_server stage\n");
		shutdown_phase = val;
		break;
	case SHUTDOWN_STAGE_INIT:
		if (!shutdown_detect_started) {
			shutdown_init_start_time = now_sec;
			start_monitor_thread_locked();
		} else {
			shutdown_init_start_time = now_sec;
			if (shutdown_systemserver_start_time &&
			    (now_sec - shutdown_systemserver_start_time) > gjavatimeout)
				pr_err("shutdown timeout in system_server stage\n");
		}
		shutdown_phase = val;
		timer_delete_sync(&shutdown_timer);
		break;
	case SHUTDOWN_TIMEOUT_UMOUNT:
		pr_err("shutdown timeout: umount\n");
		break;
	case SHUTDOWN_TIMEOUT_VOLUME:
		pr_err("shutdown timeout: volume\n");
		break;
	case SHUTDOWN_STAGE_SYSTEMSERVER:
		shutdown_systemserver_start_time = now_sec;
		if (!shutdown_detect_started)
			start_monitor_thread_locked();
		shutdown_phase = val;
		WRITE_ONCE(g_shutdown_flag, 1);
		break;
	case SHUTDOWN_TIMEOUT_SUBSYSTEM:
		pr_err("shutdown timeout: ShutdownSubSystem\n");
		break;
	case SHUTDOWN_TIMEOUT_RADIOS:
		pr_err("shutdown timeout: ShutdownRadios\n");
		break;
	case SHUTDOWN_TIMEOUT_PM:
		pr_err("shutdown timeout: ShutdownPackageManager\n");
		break;
	case SHUTDOWN_TIMEOUT_AM:
		pr_err("shutdown timeout: ShutdownActivityManager\n");
		break;
	case SHUTDOWN_TIMEOUT_BC:
		pr_err("shutdown timeout: SendShutdownBroadcast\n");
		break;
	case SHUTDOWN_TRIGGER_RESTORE:
		pr_debug("raw partition restore disabled; using in-memory record\n");
		break;
	case SHUTDOWN_TRIGGER_STORE:
		record_shutdown_stage_locked(SHUTDOWN_STAGE_HARDWARE);
		last_shutdown_record = current_shutdown_record;
		break;
	default:
		break;
	}

	if (is_poweroff)
		ensure_shutdown_kthread_locked();

	mutex_unlock(&shd_state_lock);
	return cnt;
}

static int shutdown_detect_show(struct seq_file *m, void *v)
{
	struct shutdown_record_struct snap;
	unsigned int phase;
	struct rtc_time tm;
	size_t i;

	mutex_lock(&shd_state_lock);
	snap = last_shutdown_record;
	phase = shutdown_phase;
	mutex_unlock(&shd_state_lock);

	seq_puts(m, "=== Last shutdown record (in-memory) ===\n");
	if (!strncmp(snap.magic, SHUTDOWN_MAGIC, sizeof(SHUTDOWN_MAGIC) - 1)) {
		seq_printf(m, "SHUTDOWN_ACTION | %lu:%s\n",
			   snap.action, get_action_name(snap.action));
		for (i = 0; i < COUNT_SHUTDOWN_STAGE; i++) {
			if (snap.stages[i].uptime) {
				rtc_time64_to_tm((time64_t)snap.stages[i].utc,
						 &tm);
				seq_printf(m, "%s | %llu | %04d/%02d/%02d %02d:%02d:%02d UTC\n",
					   get_shutdown_stage_name(snap.stages[i].stage_id),
					   snap.stages[i].uptime,
					   tm.tm_year + 1900, tm.tm_mon + 1,
					   tm.tm_mday, tm.tm_hour, tm.tm_min,
					   tm.tm_sec);
			}
		}
	} else {
		seq_puts(m, "SHUTDOWN_MAGIC_INVALID\n");
	}
	seq_puts(m, "=== Last shutdown record ===\n\n");
	seq_printf(m, "shutdown_detect: phase=%u force_action=%d\n",
		   phase, READ_ONCE(force_action));
	return 0;
}

static int shutdown_detect_open(struct inode *inode, struct file *file)
{
	return single_open(file, shutdown_detect_show, inode->i_private);
}

static const struct proc_ops shutdown_detect_fops = {
	.proc_open	= shutdown_detect_open,
	.proc_read	= seq_read,
	.proc_write	= shutdown_detect_trigger,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init init_shutdown_detect_ctrl(void)
{
	int ret;

	shd_proc_entry = proc_create("shutdown_detect", 0664, NULL,
				     &shutdown_detect_fops);
	if (!shd_proc_entry) {
		pr_err("failed to create /proc/shutdown_detect\n");
		return -ENOMEM;
	}

	shutdown_ws = wakeup_source_register(NULL, "shutdown_wakelock");
	timer_setup(&shutdown_timer, shutdown_timer_func, TIMER_DEFERRABLE);

	ret = dump_userspace_init("ubt,shutdown");
	if (ret)
		pr_warn("ubt platform device register failed: %d\n", ret);
	else
		ubt_initialized = true;

	ret = register_reboot_notifier(&reboot_nb);
	if (ret) {
		pr_err("register_reboot_notifier failed: %d\n", ret);
		if (ubt_initialized) {
			dump_userspace_exit();
			ubt_initialized = false;
		}
		timer_delete_sync(&shutdown_timer);
		wakeup_source_unregister(shutdown_ws);
		shutdown_ws = NULL;
		proc_remove(shd_proc_entry);
		shd_proc_entry = NULL;
		return ret;
	}

	pr_info("initialized (in-memory only, force_action=%d)\n",
		READ_ONCE(force_action));
	return 0;
}

static void __exit exit_shutdown_detect_ctrl(void)
{
	struct task_struct *shd_t;
	struct task_struct *mon_t;

	unregister_reboot_notifier(&reboot_nb);
	proc_remove(shd_proc_entry);
	shd_proc_entry = NULL;

	complete_all(&shd_abort_comp);
	timer_delete_sync(&shutdown_timer);

	mutex_lock(&shd_state_lock);
	mon_t = shd_complete_monitor;
	shd_complete_monitor = NULL;
	shd_t = READ_ONCE(shutdown_task);
	WRITE_ONCE(shutdown_task, NULL);
	mutex_unlock(&shd_state_lock);

	if (mon_t) {
		kthread_stop(mon_t);
		put_task_struct(mon_t);
	}
	if (shd_t)
		kthread_stop(shd_t);

	if (ubt_initialized) {
		dump_userspace_exit();
		ubt_initialized = false;
	}

	wakeup_source_unregister(shutdown_ws);
	shutdown_ws = NULL;
	pr_info("exit\n");
}

module_init(init_shutdown_detect_ctrl);
module_exit(exit_shutdown_detect_ctrl);

MODULE_DESCRIPTION("OPLUS shutdown detect monitor (in-memory, safe default)");
MODULE_VERSION("1.0");
MODULE_LICENSE("GPL");
