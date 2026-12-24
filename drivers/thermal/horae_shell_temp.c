// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2019-2021 Oplus. All rights reserved.
 *
 * OPlus Horae shell temperature virtual thermal zones and /proc/shell-temp
 * interface, ported to Linux 6.18 thermal_zone_device_register_with_trips().
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/err.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/thermal.h>
#include <linux/types.h>
#include <linux/uaccess.h>

enum {
	SHELL_FRONT = 0,
	SHELL_FRAME,
	SHELL_BACK,
	SHELL_MAX,
};

static DEFINE_IDA(shell_temp_ida);
static DEFINE_SPINLOCK(horae_lock);
static int shell_temp[SHELL_MAX] = { 25000, 25000, 25000 };

struct horae_shell_temp {
	struct thermal_zone_device *tzd;
	int shell_id;
};

static const struct of_device_id horae_shell_of_match[] = {
	{ .compatible = "oplus,shell-temp" },
	{ },
};
MODULE_DEVICE_TABLE(of, horae_shell_of_match);

static int horae_get_shell_temp(struct thermal_zone_device *tz, int *temp)
{
	struct horae_shell_temp *hst;
	unsigned long flags;

	if (!temp || !tz)
		return -EINVAL;

	hst = thermal_zone_device_priv(tz);
	if (!hst || hst->shell_id < 0 || hst->shell_id >= SHELL_MAX)
		return -EINVAL;

	spin_lock_irqsave(&horae_lock, flags);
	*temp = shell_temp[hst->shell_id];
	spin_unlock_irqrestore(&horae_lock, flags);
	return 0;
}

static const struct thermal_zone_device_ops shell_thermal_zone_ops = {
	.get_temp = horae_get_shell_temp,
};

static const struct thermal_trip horae_shell_trips[] = {
	{
		.temperature = 125000,
		.hysteresis = 1000,
		.type = THERMAL_TRIP_PASSIVE,
		.flags = THERMAL_TRIP_FLAG_RW,
	},
	{
		.temperature = 125000,
		.hysteresis = 1000,
		.type = THERMAL_TRIP_PASSIVE,
		.flags = THERMAL_TRIP_FLAG_RW,
	},
};

static int horae_shell_id_from_node(struct device_node *dev_node)
{
	if (!strcmp(dev_node->name, "shell_front"))
		return SHELL_FRONT;
	if (!strcmp(dev_node->name, "shell_frame"))
		return SHELL_FRAME;
	if (!strcmp(dev_node->name, "shell_back"))
		return SHELL_BACK;
	return -ENOENT;
}

static int horae_shell_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *dev_node = dev->of_node;
	struct thermal_zone_device *tz_dev;
	struct horae_shell_temp *hst;
	int ret;
	int result;

	if (!of_device_is_available(dev_node)) {
		pr_err("shell-temp dev not found\n");
		return -ENODEV;
	}

	hst = kzalloc(sizeof(*hst), GFP_KERNEL);
	if (!hst)
		return -ENOMEM;

	result = horae_shell_id_from_node(dev_node);
	if (result >= 0)
		result = ida_alloc_range(&shell_temp_ida, result, result, GFP_KERNEL);
	else
		result = ida_alloc_range(&shell_temp_ida, 0, SHELL_MAX - 1, GFP_KERNEL);

	if (result < 0 || result >= SHELL_MAX) {
		pr_err("generate horae id failed for %s (%d)\n", dev_node->name, result);
		ret = -EINVAL;
		goto err_free_mem;
	}

	hst->shell_id = result;

	tz_dev = thermal_zone_device_register_with_trips(dev_node->name,
			horae_shell_trips, ARRAY_SIZE(horae_shell_trips),
			hst, &shell_thermal_zone_ops, NULL, 0, 0);
	if (IS_ERR(tz_dev)) {
		ret = PTR_ERR(tz_dev);
		pr_err("register thermal zone %s failed (%d)\n", dev_node->name, ret);
		goto err_remove_id;
	}

	ret = thermal_zone_device_enable(tz_dev);
	if (ret) {
		pr_err("enable thermal zone %s failed (%d)\n", dev_node->name, ret);
		thermal_zone_device_unregister(tz_dev);
		goto err_remove_id;
	}

	hst->tzd = tz_dev;
	platform_set_drvdata(pdev, hst);
	pr_info("registered %s as shell_id=%d\n", dev_node->name, hst->shell_id);
	return 0;

err_remove_id:
	ida_free(&shell_temp_ida, result);
err_free_mem:
	kfree(hst);
	return ret;
}

static void horae_shell_remove(struct platform_device *pdev)
{
	struct horae_shell_temp *hst = platform_get_drvdata(pdev);

	if (hst) {
		platform_set_drvdata(pdev, NULL);
		thermal_zone_device_unregister(hst->tzd);
		ida_free(&shell_temp_ida, hst->shell_id);
		kfree(hst);
	}
}

static struct platform_driver horae_shell_platdrv = {
	.driver = {
		.name		= "horae-shell-temp",
		.of_match_table = horae_shell_of_match,
	},
	.probe	= horae_shell_probe,
	.remove = horae_shell_remove,
};

#define BUF_LEN 256
static ssize_t proc_shell_write(struct file *filp, const char __user *buf,
				size_t count, loff_t *pos)
{
	int ret, temp, len;
	unsigned int index = 0;
	char tmp[BUF_LEN + 1];
	unsigned long flags;

	if (count == 0)
		return 0;

	len = count > BUF_LEN ? BUF_LEN : count;

	ret = copy_from_user(tmp, buf, len);
	if (ret) {
		pr_err("copy_from_user failed, ret=%d\n", ret);
		return count;
	}

	if (tmp[len - 1] == '\n')
		tmp[len - 1] = '\0';
	else
		tmp[len] = '\0';

	ret = sscanf(tmp, "%u %d", &index, &temp);
	if (ret < 2) {
		pr_err("write failed, ret=%d\n", ret);
		return count;
	}

	if (index >= SHELL_MAX) {
		pr_err("write invalid para\n");
		return count;
	}

	spin_lock_irqsave(&horae_lock, flags);
	shell_temp[index] = temp;
	spin_unlock_irqrestore(&horae_lock, flags);

	return count;
}

static int proc_shell_show(struct seq_file *m, void *v)
{
	int temp = INT_MIN;
	int index;
	unsigned long flags;

	spin_lock_irqsave(&horae_lock, flags);
	for (index = 0; index < SHELL_MAX; index++) {
		if (shell_temp[index] > temp)
			temp = shell_temp[index];
	}
	spin_unlock_irqrestore(&horae_lock, flags);
	seq_printf(m, "%d", temp);
	return 0;
}

int get_current_shell_temp(void);
int get_current_temp(void);

int get_current_shell_temp(void)
{
	int temp = INT_MIN;
	int index;
	unsigned long flags;

	spin_lock_irqsave(&horae_lock, flags);
	for (index = 0; index < SHELL_MAX; index++) {
		if (shell_temp[index] > temp)
			temp = shell_temp[index];
	}
	spin_unlock_irqrestore(&horae_lock, flags);
	return temp;
}
EXPORT_SYMBOL_GPL(get_current_shell_temp);

int get_current_temp(void)
{
	return get_current_shell_temp();
}
EXPORT_SYMBOL_GPL(get_current_temp);

static int proc_shell_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_shell_show, NULL);
}

static const struct proc_ops proc_shell_fops = {
	.proc_open = proc_shell_open,
	.proc_write = proc_shell_write,
	.proc_read = seq_read,
	.proc_release = single_release,
	.proc_lseek = default_llseek,
};

static int __init horae_shell_init(void)
{
	struct proc_dir_entry *shell_proc_entry;

	shell_proc_entry = proc_create("shell-temp", 0666, NULL, &proc_shell_fops);
	if (!shell_proc_entry) {
		pr_err("shell-temp proc create failed\n");
		return -EINVAL;
	}

	return platform_driver_register(&horae_shell_platdrv);
}

static void __exit horae_shell_exit(void)
{
	platform_driver_unregister(&horae_shell_platdrv);
	remove_proc_entry("shell-temp", NULL);
}

module_init(horae_shell_init);
module_exit(horae_shell_exit);
MODULE_DESCRIPTION("OPlus Horae shell temperature driver");
MODULE_LICENSE("GPL");
