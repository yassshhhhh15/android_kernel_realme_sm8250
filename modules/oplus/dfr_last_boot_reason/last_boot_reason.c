// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, OPLUS Technologies Inc. All rights reserved.
 *
 * Observational last_boot_reason and shutdown_recorder proc interfaces.
 * Pre-populates /proc/last_boot_reason from /chosen bootargs when available
 * and keeps reboot notifier traces strictly in memory and kmsg (no raw block
 * writes to oplusreserve1 or unverified MMIO reads).
 */

#define pr_fmt(fmt) "last_boot_reason: " fmt

#include <linux/ftrace.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "last_boot_reason.h"

#define SHUTDOWN_KERNEL_MAGIC	"KERNEL_SHD:"
#define MAX_SHUTDOWN_FRAMES	12

static DEFINE_MUTEX(reason_lock);
static DEFINE_MUTEX(recorder_lock);

static char global_buffer[LAST_BOOT_REASON_MAX_SIZE];
static char shutdown_log_buf[SHUTDOWN_RECORD_MAX_SIZE];
static bool shutdown_recorder_enable;

static struct proc_dir_entry *last_boot_reason_entry;
static struct proc_dir_entry *shutdown_recorder_entry;

static bool extract_cmdline_value(const char *bootargs, const char *key,
				  char *out, size_t out_len)
{
	size_t key_len = strlen(key);
	const char *p = bootargs;

	while ((p = strstr(p, key)) != NULL) {
		if (p == bootargs || p[-1] == ' ') {
			const char *val = p + key_len;
			size_t len = strcspn(val, " \t\r\n");

			if (len > 0) {
				if (len >= out_len)
					len = out_len - 1;
				memcpy(out, val, len);
				out[len] = '\0';
				return true;
			}
		}
		p += key_len;
	}

	return false;
}

static void init_boot_reason_from_dt(void)
{
	struct device_node *of_chosen;
	const char *bootargs;
	char reason[LAST_BOOT_REASON_MAX_SIZE];

	of_chosen = of_find_node_by_path("/chosen");
	if (!of_chosen)
		return;

	bootargs = of_get_property(of_chosen, "bootargs", NULL);
	if (bootargs &&
	    (extract_cmdline_value(bootargs, "androidboot.bootreason=",
				   reason, sizeof(reason)) ||
	     extract_cmdline_value(bootargs, "bootreason=",
				   reason, sizeof(reason)))) {
		mutex_lock(&reason_lock);
		strscpy(global_buffer, reason, sizeof(global_buffer));
		mutex_unlock(&reason_lock);
		pr_info("detected boot reason from DT: %s\n", reason);
	}

	of_node_put(of_chosen);
}

static const char *reboot_mode_str(unsigned long mode)
{
	switch (mode) {
	case SYS_RESTART:
		return "restart";
	case SYS_HALT:
		return "halt";
	case SYS_POWER_OFF:
		return "power_off";
	default:
		return "unknown";
	}
}

static int reboot_callback_func(struct notifier_block *nb,
				unsigned long mode, void *cmd)
{
	char local_buf[SHUTDOWN_RECORD_MAX_SIZE];
	int pos, i;
	void *call;

	if (current->pid == 1)
		return NOTIFY_DONE;

	pos = scnprintf(local_buf, sizeof(local_buf),
			current->mm ? "%s\n%d:%s mode=%s cmd=%s\n" :
				      "%s\n%d:[%s] mode=%s cmd=%s\n",
			SHUTDOWN_KERNEL_MAGIC, current->pid, current->comm,
			reboot_mode_str(mode), cmd ? (const char *)cmd : "");

	for (i = 0; i < MAX_SHUTDOWN_FRAMES && pos < sizeof(local_buf) - 1; i++) {
		call = return_address(i);
		if (!call)
			break;
		pos += scnprintf(local_buf + pos, sizeof(local_buf) - pos,
				 "%pS\n", call);
	}

	mutex_lock(&recorder_lock);
	strscpy(shutdown_log_buf, local_buf, sizeof(shutdown_log_buf));
	mutex_unlock(&recorder_lock);

	pr_info("recorded shutdown caller pid=%d comm=%s mode=%s cmd=%s\n",
		current->pid, current->comm, reboot_mode_str(mode),
		cmd ? (const char *)cmd : "");

	return NOTIFY_DONE;
}

static struct notifier_block monitor_reboot_nb = {
	.notifier_call = reboot_callback_func,
};

static ssize_t last_boot_reason_write(struct file *file,
				      const char __user *buf,
				      size_t count, loff_t *off)
{
	char tmp[LAST_BOOT_REASON_MAX_SIZE];
	size_t to_copy;

	to_copy = min_t(size_t, count, sizeof(tmp) - 1);
	if (copy_from_user(tmp, buf, to_copy))
		return -EFAULT;
	tmp[to_copy] = '\0';

	mutex_lock(&reason_lock);
	strscpy(global_buffer, tmp, sizeof(global_buffer));
	mutex_unlock(&reason_lock);

	return count;
}

static ssize_t last_boot_reason_read(struct file *file, char __user *buf,
				     size_t count, loff_t *off)
{
	char page[LAST_BOOT_REASON_MAX_SIZE + 2];
	int len;

	mutex_lock(&reason_lock);
	len = scnprintf(page, sizeof(page), "%s\n", global_buffer);
	mutex_unlock(&reason_lock);

	return simple_read_from_buffer(buf, count, off, page, len);
}

static ssize_t shutdown_recorder_trigger(struct file *filp,
					 const char __user *ubuf,
					 size_t cnt, loff_t *data)
{
	char buf[32];
	int val = 0;
	int ret;

	if (cnt >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, cnt))
		return -EFAULT;

	buf[cnt] = '\0';
	ret = kstrtoint(buf, 0, &val);
	if (ret < 0)
		return ret;

	mutex_lock(&recorder_lock);
	if (val && !shutdown_recorder_enable) {
		ret = register_reboot_notifier(&monitor_reboot_nb);
		if (ret) {
			pr_err("register_reboot_notifier failed: %d\n", ret);
			mutex_unlock(&recorder_lock);
			return ret;
		}
		shutdown_recorder_enable = true;
		pr_info("shutdown_recorder enabled (in-memory only)\n");
	} else if (!val && shutdown_recorder_enable) {
		unregister_reboot_notifier(&monitor_reboot_nb);
		shutdown_recorder_enable = false;
		pr_info("shutdown_recorder disabled\n");
	}
	mutex_unlock(&recorder_lock);

	return cnt;
}

static ssize_t shutdown_recorder_show(struct file *file, char __user *buf,
				      size_t count, loff_t *off)
{
	char page[SHUTDOWN_RECORD_MAX_SIZE + 64];
	int len;

	mutex_lock(&recorder_lock);
	if (shutdown_log_buf[0])
		len = scnprintf(page, sizeof(page),
				"=== shutdown_recorder_enable:%d ===\n%s",
				shutdown_recorder_enable, shutdown_log_buf);
	else
		len = scnprintf(page, sizeof(page),
				"=== shutdown_recorder_enable:%d ===\n",
				shutdown_recorder_enable);
	mutex_unlock(&recorder_lock);

	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops last_boot_reason_fops = {
	.proc_read	= last_boot_reason_read,
	.proc_write	= last_boot_reason_write,
	.proc_lseek	= default_llseek,
};

static const struct proc_ops shutdown_recorder_fops = {
	.proc_read	= shutdown_recorder_show,
	.proc_write	= shutdown_recorder_trigger,
	.proc_lseek	= default_llseek,
};

static int __init init_last_boot_reason(void)
{
	init_boot_reason_from_dt();

	last_boot_reason_entry = proc_create("last_boot_reason", 0664, NULL,
					     &last_boot_reason_fops);
	if (!last_boot_reason_entry) {
		pr_err("failed to create /proc/last_boot_reason\n");
		return -ENOMEM;
	}

	shutdown_recorder_entry = proc_create("shutdown_recorder", 0664, NULL,
					      &shutdown_recorder_fops);
	if (!shutdown_recorder_entry) {
		pr_err("failed to create /proc/shutdown_recorder\n");
		proc_remove(last_boot_reason_entry);
		last_boot_reason_entry = NULL;
		return -ENOMEM;
	}

	pr_info("initialized\n");
	return 0;
}

static void __exit exit_last_boot_reason(void)
{
	proc_remove(shutdown_recorder_entry);
	shutdown_recorder_entry = NULL;

	proc_remove(last_boot_reason_entry);
	last_boot_reason_entry = NULL;

	mutex_lock(&recorder_lock);
	if (shutdown_recorder_enable) {
		unregister_reboot_notifier(&monitor_reboot_nb);
		shutdown_recorder_enable = false;
	}
	mutex_unlock(&recorder_lock);
}

module_init(init_last_boot_reason);
module_exit(exit_last_boot_reason);

MODULE_DESCRIPTION("OPLUS last boot reason and shutdown recorder observer");
MODULE_LICENSE("GPL");
