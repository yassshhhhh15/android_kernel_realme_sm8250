// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023-2025 Oplus. All rights reserved.
 *
 * workqueue record: kprobe on __queue_work to record queued work items.
 * Records work address, callback address/symbol name, and monotonic timestamp.
 *
 * Modes (enum wq_record_run_mode, proc accepts 0/1/2):
 * - WQ_RECORD_MODE_OFF (0): default on module load, kprobe disabled.
 * - WQ_RECORD_MODE_ALWAYS (1): record continuously.
 * - WQ_RECORD_MODE_SUSPEND_WINDOW (2): record from PM_SUSPEND_PREPARE until
 *   resume_stop_sec seconds after PM_POST_SUSPEND.
 *
 * Default address filter: (work_addr & 0x1ff) == 0xb0.
 * Write "mode,mask,value[,resume_sec]" to /proc/workqueue_record; mask=0 records all.
 */

#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/kallsyms.h>
#include <linux/kdebug.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/ktime.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/panic_notifier.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#define WORKQUEUE_RECORD_LOG_TAG "[workqueue_record] "
#define WQ_RECORD_PANIC_PRIO	INT_MAX
#define WQ_RECORD_ENTRIES	1024
#define WQ_RESUME_STOP_SEC_MIN	1
#define WQ_RESUME_STOP_SEC_MAX	300

enum wq_record_run_mode {
	WQ_RECORD_MODE_OFF = 0,
	WQ_RECORD_MODE_ALWAYS = 1,
	WQ_RECORD_MODE_SUSPEND_WINDOW = 2,
};

struct wq_record_entry {
	unsigned long work_addr;
	unsigned long func_addr;
	char func_name[KSYM_SYMBOL_LEN];
	u64 timestamp_ns;
};

static atomic_t wq_record_mode = ATOMIC_INIT(WQ_RECORD_MODE_OFF);
static atomic_t is_kprobe_registered = ATOMIC_INIT(0);
static atomic_t wq_window_active = ATOMIC_INIT(0);
static struct timer_list wq_stop_timer;
static bool wq_stop_timer_inited;
static struct kprobe kp___queue_work;
static bool wq_pm_notifier_registered;
static struct proc_dir_entry *wq_record_proc_entry;

/* Serializes proc writes, kprobe registration, PM notifier, and timer lifecycle. */
static DEFINE_MUTEX(wq_record_state_lock);

/* Only record when (work_addr & filter_mask) == filter_value; mask=0 disables filtering. */
static unsigned long wq_filter_mask = 0x1ff;
static unsigned long wq_filter_value = 0xb0;

/* WQ_RECORD_MODE_SUSPEND_WINDOW: seconds to keep recording after resume (1..300). */
static unsigned int wq_resume_stop_sec = 30;

static DEFINE_SPINLOCK(wq_record_lock);
static struct wq_record_entry *wq_record_log;
static unsigned int wq_record_head;
static unsigned int wq_record_count;

/*
 * Panic / die dump: lockless READ_ONCE snapshot to avoid deadlocking in oops context.
 */
static void wq_record_emit_log_dump(const char *reason)
{
	struct wq_record_entry *log;
	unsigned int cnt, head, i, idx;

	log = READ_ONCE(wq_record_log);
	if (!log) {
		pr_emerg(WORKQUEUE_RECORD_LOG_TAG "dump (%s): no buffer\n", reason);
		return;
	}

	cnt = READ_ONCE(wq_record_count);
	head = READ_ONCE(wq_record_head);
	if (cnt > WQ_RECORD_ENTRIES)
		cnt = WQ_RECORD_ENTRIES;

	pr_emerg(WORKQUEUE_RECORD_LOG_TAG
		 "dump (%s): count=%u head=%u run_mode=%d\n",
		 reason, cnt, head, atomic_read(&wq_record_mode));

	if (cnt == 0) {
		pr_emerg(WORKQUEUE_RECORD_LOG_TAG "dump (%s): empty ring\n", reason);
		return;
	}

	pr_emerg(WORKQUEUE_RECORD_LOG_TAG
		 "fmt: timestamp_ns work_addr func_addr func_name\n");

	if (cnt < WQ_RECORD_ENTRIES) {
		for (i = 0; i < cnt; i++) {
			struct wq_record_entry *e = &log[i];

			pr_emerg(WORKQUEUE_RECORD_LOG_TAG " %llu 0x%lx 0x%lx %s\n",
				 e->timestamp_ns, e->work_addr, e->func_addr,
				 e->func_name);
		}
	} else {
		idx = head;
		for (i = 0; i < WQ_RECORD_ENTRIES; i++) {
			struct wq_record_entry *e = &log[idx];

			pr_emerg(WORKQUEUE_RECORD_LOG_TAG " %llu 0x%lx 0x%lx %s\n",
				 e->timestamp_ns, e->work_addr, e->func_addr,
				 e->func_name);
			idx = (idx + 1) % WQ_RECORD_ENTRIES;
		}
	}
}

static int wq_record_panic_handler(struct notifier_block *self,
				   unsigned long v, void *ptr)
{
	wq_record_emit_log_dump("panic");
	return NOTIFY_DONE;
}

static int wq_record_die_handler(struct notifier_block *self,
				 unsigned long val, void *data)
{
	if (val != DIE_OOPS)
		return NOTIFY_DONE;

	wq_record_emit_log_dump("die_oops");
	return NOTIFY_DONE;
}

static struct notifier_block wq_record_panic_nb = {
	.notifier_call = wq_record_panic_handler,
	.priority = WQ_RECORD_PANIC_PRIO,
};

static struct notifier_block wq_record_die_nb = {
	.notifier_call = wq_record_die_handler,
	.priority = WQ_RECORD_PANIC_PRIO,
};

static void get_func_name(unsigned long addr, char *buf, size_t len)
{
	if (!addr || !buf || len == 0) {
		if (buf && len > 0)
			buf[0] = '\0';
		return;
	}
	if (len < KSYM_SYMBOL_LEN) {
		scnprintf(buf, len, "0x%lx", addr);
		return;
	}
	sprint_symbol(buf, addr);
	if (buf[0] == '\0')
		scnprintf(buf, len, "0x%lx", addr);
}

static bool wq_record_mode_allows_sample(int mode)
{
	if (mode == WQ_RECORD_MODE_OFF)
		return false;
	if (mode == WQ_RECORD_MODE_SUSPEND_WINDOW &&
	    !atomic_read(&wq_window_active))
		return false;
	return true;
}

/* __queue_work(int cpu, wq, work) - 3rd argument is work in x2 on arm64. */
static struct work_struct *wq_record_work_from_regs(struct pt_regs *regs)
{
#if defined(CONFIG_ARM64)
	return (struct work_struct *)regs->regs[2];
#else
	return NULL;
#endif
}

static bool wq_record_addr_allowed(unsigned long work_addr)
{
	unsigned long mask = READ_ONCE(wq_filter_mask);
	unsigned long val = READ_ONCE(wq_filter_value);

	if (mask == 0)
		return true;
	return (work_addr & mask) == val;
}

static bool wq_record_is_duplicate_addr(unsigned long addr)
{
	struct wq_record_entry *log;
	unsigned long flags;
	unsigned int i, n;
	bool dup = false;

	spin_lock_irqsave(&wq_record_lock, flags);
	log = wq_record_log;
	n = wq_record_count;
	if (log) {
		if (n > WQ_RECORD_ENTRIES)
			n = WQ_RECORD_ENTRIES;
		for (i = 0; i < n; i++) {
			if (log[i].work_addr == addr) {
				dup = true;
				break;
			}
		}
	}
	spin_unlock_irqrestore(&wq_record_lock, flags);
	return dup;
}

static int handler_pre_queue_work(struct kprobe *p, struct pt_regs *regs)
{
	char func_name_buf[KSYM_SYMBOL_LEN];
	struct work_struct *work;
	unsigned long func_addr;
	unsigned long flags;
	unsigned long waddr;
	int mode;

	mode = atomic_read(&wq_record_mode);
	if (!wq_record_mode_allows_sample(mode))
		return 0;

	work = wq_record_work_from_regs(regs);
	if (!work || !READ_ONCE(wq_record_log))
		return 0;

	waddr = (unsigned long)work;
	if (!wq_record_addr_allowed(waddr))
		return 0;
	if (wq_record_is_duplicate_addr(waddr))
		return 0;

	func_addr = (unsigned long)READ_ONCE(work->func);
	get_func_name(func_addr, func_name_buf, sizeof(func_name_buf));

	spin_lock_irqsave(&wq_record_lock, flags);
	if (wq_record_log) {
		wq_record_log[wq_record_head].work_addr = waddr;
		wq_record_log[wq_record_head].func_addr = func_addr;
		strscpy(wq_record_log[wq_record_head].func_name,
			func_name_buf, KSYM_SYMBOL_LEN);
		wq_record_log[wq_record_head].timestamp_ns = ktime_get_ns();
		wq_record_head = (wq_record_head + 1) % WQ_RECORD_ENTRIES;
		if (wq_record_count < WQ_RECORD_ENTRIES)
			wq_record_count++;
	}
	spin_unlock_irqrestore(&wq_record_lock, flags);

	return 0;
}

static int register_workqueue_kprobe(void)
{
	int ret;

	if (atomic_cmpxchg(&is_kprobe_registered, 0, 1) != 0)
		return 0;

	kp___queue_work.pre_handler = handler_pre_queue_work;
	kp___queue_work.symbol_name = "__queue_work";

	ret = register_kprobe(&kp___queue_work);
	if (ret < 0) {
		pr_info(WORKQUEUE_RECORD_LOG_TAG
			"register kprobe failed: %d\n", ret);
		atomic_set(&is_kprobe_registered, 0);
		return ret;
	}

	pr_info(WORKQUEUE_RECORD_LOG_TAG "kprobe __queue_work registered at %pS\n",
		kp___queue_work.addr);
	return 0;
}

static void unregister_workqueue_kprobe(void)
{
	if (atomic_cmpxchg(&is_kprobe_registered, 1, 0) == 1)
		unregister_kprobe(&kp___queue_work);
}

static void wq_stop_timer_fn(struct timer_list *t)
{
	atomic_set(&wq_window_active, 0);
	pr_info(WORKQUEUE_RECORD_LOG_TAG
		"suspend window closed (%us after resume)\n",
		READ_ONCE(wq_resume_stop_sec));
}

static int wq_record_pm_notifier(struct notifier_block *nb,
				 unsigned long event, void *unused)
{
	unsigned int delay_sec;

	switch (event) {
	case PM_SUSPEND_PREPARE:
		atomic_set(&wq_window_active, 1);
		pr_info(WORKQUEUE_RECORD_LOG_TAG
			"suspend window open (recording)\n");
		break;
	case PM_POST_SUSPEND:
		delay_sec = READ_ONCE(wq_resume_stop_sec);
		mod_timer(&wq_stop_timer,
			  jiffies + msecs_to_jiffies((unsigned long)delay_sec * 1000));
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block wq_record_pm_nb = {
	.notifier_call = wq_record_pm_notifier,
};

static bool wq_record_escape_mode_active(void)
{
	struct device_node *of_chosen;
	const char *bootargs;
	bool enabled = false;

	of_chosen = of_find_node_by_path("/chosen");
	if (!of_chosen)
		return false;

	bootargs = of_get_property(of_chosen, "bootargs", NULL);
	if (bootargs && strstr(bootargs, "escape_mode=1"))
		enabled = true;

	of_node_put(of_chosen);
	return enabled;
}

static int wq_record_alloc_ring_buffer(void)
{
	struct wq_record_entry *buf;
	unsigned long flags;
	size_t bufsz;

	if (READ_ONCE(wq_record_log))
		return 0;

	bufsz = (size_t)WQ_RECORD_ENTRIES * sizeof(struct wq_record_entry);
	buf = vzalloc(bufsz);
	if (!buf)
		return -ENOMEM;

	spin_lock_irqsave(&wq_record_lock, flags);
	wq_record_log = buf;
	wq_record_head = 0;
	wq_record_count = 0;
	spin_unlock_irqrestore(&wq_record_lock, flags);
	return 0;
}

static int wq_record_suspend_window_attach(void)
{
	if (!wq_stop_timer_inited) {
		timer_setup(&wq_stop_timer, wq_stop_timer_fn, 0);
		wq_stop_timer_inited = true;
	}
	if (!wq_pm_notifier_registered) {
		if (register_pm_notifier(&wq_record_pm_nb) != 0)
			return -EINVAL;
		wq_pm_notifier_registered = true;
	}
	return 0;
}

static void wq_record_suspend_window_detach(void)
{
	if (wq_pm_notifier_registered) {
		unregister_pm_notifier(&wq_record_pm_nb);
		wq_pm_notifier_registered = false;
	}
	atomic_set(&wq_window_active, 0);
	if (wq_stop_timer_inited) {
		timer_delete_sync(&wq_stop_timer);
		wq_stop_timer_inited = false;
	}
}

static int wq_record_enable_resources(int mode)
{
	int ret;

	if (wq_record_escape_mode_active())
		return -EPERM;

	ret = wq_record_alloc_ring_buffer();
	if (ret < 0)
		return ret;

	if (mode == WQ_RECORD_MODE_SUSPEND_WINDOW) {
		ret = wq_record_suspend_window_attach();
		if (ret < 0)
			return ret;
	} else {
		wq_record_suspend_window_detach();
	}

	ret = register_workqueue_kprobe();
	if (ret < 0) {
		wq_record_suspend_window_detach();
		return ret;
	}
	return 0;
}

static bool wq_record_mode_valid(int mode)
{
	return mode >= WQ_RECORD_MODE_OFF &&
	       mode <= WQ_RECORD_MODE_SUSPEND_WINDOW;
}

static void wq_record_set_resume_stop_sec(unsigned int resume_sec)
{
	if (resume_sec < WQ_RESUME_STOP_SEC_MIN)
		WRITE_ONCE(wq_resume_stop_sec, WQ_RESUME_STOP_SEC_MIN);
	else if (resume_sec > WQ_RESUME_STOP_SEC_MAX)
		WRITE_ONCE(wq_resume_stop_sec, WQ_RESUME_STOP_SEC_MAX);
	else
		WRITE_ONCE(wq_resume_stop_sec, resume_sec);
}

static int wq_record_parse_proc_input(char *kbuf, int *mode)
{
	unsigned long mask = 0, value = 0;
	unsigned int resume_sec = 0;
	int n;

	n = sscanf(kbuf, "%d , %lx , %lx , %u", mode, &mask, &value, &resume_sec);
	if (n < 1) {
		if (kstrtoint(kbuf, 0, mode) < 0 || !wq_record_mode_valid(*mode))
			return -EINVAL;
		return 0;
	}

	if (!wq_record_mode_valid(*mode))
		return -EINVAL;

	if (n >= 3) {
		WRITE_ONCE(wq_filter_mask, mask);
		WRITE_ONCE(wq_filter_value, value);
	}
	if (n >= 4)
		wq_record_set_resume_stop_sec(resume_sec);

	return 0;
}

static int wq_record_apply_proc_mode(int mode)
{
	unsigned long flags;
	int ret;

	if (mode != WQ_RECORD_MODE_OFF && wq_record_escape_mode_active()) {
		pr_warn(WORKQUEUE_RECORD_LOG_TAG
			"escape_mode=1 active, reject enabling hook via /proc/workqueue_record\n");
		atomic_set(&wq_record_mode, WQ_RECORD_MODE_OFF);
		return -EPERM;
	}

	if (mode != WQ_RECORD_MODE_OFF) {
		ret = wq_record_enable_resources(mode);
		if (ret < 0) {
			atomic_set(&wq_record_mode, WQ_RECORD_MODE_OFF);
			return ret;
		}
		atomic_set(&wq_record_mode, mode);
		return 0;
	}

	atomic_set(&wq_record_mode, WQ_RECORD_MODE_OFF);
	unregister_workqueue_kprobe();
	wq_record_suspend_window_detach();

	/* Keep wq_record_log allocated for panic/die dumps; reset indices only. */
	spin_lock_irqsave(&wq_record_lock, flags);
	wq_record_head = 0;
	wq_record_count = 0;
	spin_unlock_irqrestore(&wq_record_lock, flags);
	return 0;
}

static ssize_t wq_record_proc_write(struct file *file, const char __user *buf,
				    size_t count, loff_t *ppos)
{
	char kbuf[64];
	int mode;
	int ret;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (kbuf[count - 1] == '\n')
		kbuf[count - 1] = '\0';

	mutex_lock(&wq_record_state_lock);
	ret = wq_record_parse_proc_input(kbuf, &mode);
	if (ret == 0)
		ret = wq_record_apply_proc_mode(mode);
	mutex_unlock(&wq_record_state_lock);

	if (ret < 0)
		return ret;
	return count;
}

static void wq_record_seq_print_empty_hint(struct seq_file *m, int mode)
{
	if (mode == WQ_RECORD_MODE_SUSPEND_WINDOW &&
	    !atomic_read(&wq_window_active))
		seq_puts(m, "mode 2: window_active=0 (waiting for PM_SUSPEND_PREPARE)\n");
	else if (mode == WQ_RECORD_MODE_SUSPEND_WINDOW)
		seq_puts(m, "mode 2: window active but no entries yet\n");
	else if (mode == WQ_RECORD_MODE_ALWAYS)
		seq_puts(m, "mode 1: no entries yet (check filter or wait for work)\n");
	seq_puts(m, "(echo mode,mask,value[,resume_sec]; mask=0 disables filter)\n");
}

static void wq_record_seq_emit_table(struct seq_file *m,
				     struct wq_record_entry *log,
				     unsigned int cnt, unsigned int head)
{
	unsigned int i, idx;

	if (cnt < WQ_RECORD_ENTRIES) {
		for (i = 0; i < cnt; i++) {
			struct wq_record_entry *e = &log[i];

			seq_printf(m, "%-20llu 0x%-16lx 0x%-16lx %s\n",
				   e->timestamp_ns, e->work_addr,
				   e->func_addr, e->func_name);
		}
	} else {
		idx = head;
		for (i = 0; i < WQ_RECORD_ENTRIES; i++) {
			struct wq_record_entry *e = &log[idx];

			seq_printf(m, "%-20llu 0x%-16lx 0x%-16lx %s\n",
				   e->timestamp_ns, e->work_addr,
				   e->func_addr, e->func_name);
			idx = (idx + 1) % WQ_RECORD_ENTRIES;
		}
	}
}

static int wq_record_seq_show(struct seq_file *m, void *v)
{
	unsigned int cnt, head;
	unsigned long flags;
	unsigned long mask = READ_ONCE(wq_filter_mask);
	unsigned long val = READ_ONCE(wq_filter_value);
	int mode = atomic_read(&wq_record_mode);
	bool escape_active = wq_record_escape_mode_active();

	seq_printf(m, "record_mode=%d (%d=off %d=always %d=suspend_window)\n",
		   mode, WQ_RECORD_MODE_OFF, WQ_RECORD_MODE_ALWAYS,
		   WQ_RECORD_MODE_SUSPEND_WINDOW);
	if (escape_active)
		seq_puts(m, "escape_mode=1 detected: hook force-disabled\n");

	if (!READ_ONCE(wq_record_log)) {
		if (escape_active)
			seq_puts(m, "status: no buffer (escape mode active)\n");
		else
			seq_puts(m, "status: no buffer (not enabled yet)\n");
		seq_puts(m, "(echo mode[,mask,value[,resume_sec]] to enable)\n");
		return 0;
	}

	if (mode == WQ_RECORD_MODE_SUSPEND_WINDOW) {
		seq_printf(m, "window_active=%d\n",
			   atomic_read(&wq_window_active));
		seq_printf(m, "resume_stop_sec=%u (1~300)\n",
			   READ_ONCE(wq_resume_stop_sec));
	}
	if (mask != 0)
		seq_printf(m, "filter: (work_addr & 0x%lx) == 0x%lx\n",
			   mask, val);
	else
		seq_puts(m, "filter: off (record all)\n");

	spin_lock_irqsave(&wq_record_lock, flags);
	cnt = wq_record_count;
	head = wq_record_head;
	if (!wq_record_log || cnt == 0) {
		spin_unlock_irqrestore(&wq_record_lock, flags);
		wq_record_seq_print_empty_hint(m, mode);
		return 0;
	}
	if (cnt > WQ_RECORD_ENTRIES)
		cnt = WQ_RECORD_ENTRIES;

	seq_printf(m, "%-20s %-18s %-18s %s\n",
		   "timestamp_ns", "work_addr", "func_addr", "func_name");
	seq_puts(m, "--------------------------------------------------------------------------------\n");
	wq_record_seq_emit_table(m, wq_record_log, cnt, head);
	spin_unlock_irqrestore(&wq_record_lock, flags);

	return 0;
}

static int wq_record_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, wq_record_seq_show, NULL);
}

static const struct proc_ops wq_record_proc_ops = {
	.proc_open = wq_record_proc_open,
	.proc_read = seq_read,
	.proc_write = wq_record_proc_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init workqueue_record_init(void)
{
	int ret;

	ret = atomic_notifier_chain_register(&panic_notifier_list,
					     &wq_record_panic_nb);
	if (ret) {
		pr_warn(WORKQUEUE_RECORD_LOG_TAG
			"panic_notifier register failed: %d\n", ret);
		return ret;
	}

	ret = register_die_notifier(&wq_record_die_nb);
	if (ret) {
		pr_warn(WORKQUEUE_RECORD_LOG_TAG
			"die_notifier register failed: %d\n", ret);
		goto err_unreg_panic;
	}

	wq_record_proc_entry = proc_create("workqueue_record", 0644, NULL,
					   &wq_record_proc_ops);
	if (!wq_record_proc_entry) {
		ret = -ENOMEM;
		goto err_unreg_die;
	}

	pr_info(WORKQUEUE_RECORD_LOG_TAG
		"loaded, mode=0 off (echo 1/2 > /proc/workqueue_record to enable)\n");
	return 0;

err_unreg_die:
	unregister_die_notifier(&wq_record_die_nb);
err_unreg_panic:
	atomic_notifier_chain_unregister(&panic_notifier_list,
					 &wq_record_panic_nb);
	return ret;
}

static void __exit workqueue_record_exit(void)
{
	mutex_lock(&wq_record_state_lock);
	proc_remove(wq_record_proc_entry);
	wq_record_proc_entry = NULL;
	unregister_die_notifier(&wq_record_die_nb);
	atomic_notifier_chain_unregister(&panic_notifier_list,
					 &wq_record_panic_nb);
	atomic_set(&wq_record_mode, WQ_RECORD_MODE_OFF);
	unregister_workqueue_kprobe();
	wq_record_suspend_window_detach();
	if (wq_record_log) {
		vfree(wq_record_log);
		wq_record_log = NULL;
	}
	mutex_unlock(&wq_record_state_lock);
	pr_info(WORKQUEUE_RECORD_LOG_TAG "workqueue_record exit\n");
}

module_init(workqueue_record_init);
module_exit(workqueue_record_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS workqueue __queue_work diagnostic recorder");
