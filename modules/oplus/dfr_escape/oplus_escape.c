// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 *
 * Read-only escape mode observer exposing /proc/escape_mode based on the
 * device-tree /chosen bootargs property.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>

static bool escape_mode_enable;
static struct proc_dir_entry *escape_mode_entry;

static bool bootargs_has_flag(const char *bootargs, const char *flag)
{
	size_t flag_len = strlen(flag);
	const char *p = bootargs;

	while ((p = strstr(p, flag)) != NULL) {
		bool start_ok = (p == bootargs) || (p[-1] == ' ');
		char end = p[flag_len];
		bool end_ok = (end == '\0') || (end == ' ');

		if (start_ok && end_ok)
			return true;
		p += flag_len;
	}

	return false;
}

static void check_escape_mode(void)
{
	struct device_node *of_chosen;
	const char *bootargs;

	of_chosen = of_find_node_by_path("/chosen");
	if (!of_chosen)
		return;

	bootargs = of_get_property(of_chosen, "bootargs", NULL);
	if (bootargs && bootargs_has_flag(bootargs, "escape_mode=1"))
		escape_mode_enable = true;

	of_node_put(of_chosen);
}

static int escape_mode_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%x\n", escape_mode_enable ? 1 : 0);
	return 0;
}

static int escape_mode_open(struct inode *inode, struct file *file)
{
	return single_open(file, escape_mode_show, inode->i_private);
}

static const struct proc_ops escape_mode_fops = {
	.proc_open	= escape_mode_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_escape_mode_init(void)
{
	check_escape_mode();

	escape_mode_entry = proc_create("escape_mode", 0444, NULL,
					&escape_mode_fops);
	if (!escape_mode_entry) {
		pr_err("failed to create /proc/escape_mode\n");
		return -ENOMEM;
	}

	return 0;
}

static void __exit oplus_escape_mode_exit(void)
{
	proc_remove(escape_mode_entry);
	escape_mode_entry = NULL;
}

module_init(oplus_escape_mode_init);
module_exit(oplus_escape_mode_exit);

MODULE_DESCRIPTION("OPLUS escape mode observer");
MODULE_LICENSE("GPL");
