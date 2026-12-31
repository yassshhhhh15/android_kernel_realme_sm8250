// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 4.19 SSR char-dev/sysfs ABI shim for the external SDX55M ESOC
 * remoteproc ("esoc0"), integrated into the shared /sys/bus/msm_subsys bus.
 */
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/esoc_client.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "esoc.h"

#define SHIM_SUBSYS_NAME	"esoc0"

static bool allow_boot = true;
module_param(allow_boot, bool, 0644);
MODULE_PARM_DESC(allow_boot, "Let open(/dev/subsys_esoc0) power up the modem (kill switch)");

struct esoc_subsys {
	struct device dev;
	struct platform_device *pdev;
	struct esoc_clink *esoc_clink;
	dev_t devt;
	struct cdev cdev;
	struct class *class;
	struct device *chardev;
	bool restart_level_system;
	bool system_debug;
};

static struct esoc_subsys *esoc_ss;

#define to_esoc_subsys(d) container_of(d, struct esoc_subsys, dev)

static struct rproc *esoc_ss_get_rproc(struct esoc_subsys *ss)
{
	struct rproc *rproc;

	if (!ss || !ss->esoc_clink)
		return NULL;
	rproc = ss->esoc_clink->rproc;
	if (!rproc)
		return NULL;
	get_device(&rproc->dev);
	return rproc;
}

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", SHIM_SUBSYS_NAME);
}
static DEVICE_ATTR_RO(name);

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rproc *rproc = esoc_ss_get_rproc(to_esoc_subsys(dev));
	const char *state = "OFFLINE";

	if (rproc) {
		if (rproc->state == RPROC_RUNNING)
			state = "ONLINE";
		rproc_put(rproc);
	}
	return sysfs_emit(buf, "%s\n", state);
}
static DEVICE_ATTR_RO(state);

static ssize_t crash_count_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rproc *rproc = esoc_ss_get_rproc(to_esoc_subsys(dev));
	unsigned int cnt = 0;

	if (rproc) {
		cnt = rproc->crash_cnt;
		rproc_put(rproc);
	}
	return sysfs_emit(buf, "%u\n", cnt);
}
static DEVICE_ATTR_RO(crash_count);

static ssize_t restart_level_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n",
			  to_esoc_subsys(dev)->restart_level_system ? "SYSTEM" : "RELATED");
}

static ssize_t restart_level_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct esoc_subsys *ss = to_esoc_subsys(dev);

	if (sysfs_streq(buf, "SYSTEM") || sysfs_streq(buf, "system")) {
		ss->restart_level_system = true;
		dev_info(dev, "restart_level SYSTEM recorded; AP restart is never triggered\n");
	} else if (sysfs_streq(buf, "RELATED") || sysfs_streq(buf, "related")) {
		ss->restart_level_system = false;
	} else {
		return -EPERM;
	}
	return count;
}
static DEVICE_ATTR_RW(restart_level);

static ssize_t firmware_name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", SHIM_SUBSYS_NAME);
}

static ssize_t firmware_name_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR_RW(firmware_name);

static ssize_t system_debug_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", to_esoc_subsys(dev)->system_debug ? "set" : "reset");
}

static ssize_t system_debug_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct esoc_subsys *ss = to_esoc_subsys(dev);

	if (sysfs_streq(buf, "set"))
		ss->system_debug = true;
	else if (sysfs_streq(buf, "reset"))
		ss->system_debug = false;
	else
		return -EPERM;
	return count;
}
static DEVICE_ATTR_RW(system_debug);

static ssize_t amss_ready_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", esoc_is_amss_ready(0) ? 1 : 0);
}
static DEVICE_ATTR_RO(amss_ready);

static struct attribute *esoc_subsys_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_state.attr,
	&dev_attr_amss_ready.attr,
	&dev_attr_crash_count.attr,
	&dev_attr_restart_level.attr,
	&dev_attr_firmware_name.attr,
	&dev_attr_system_debug.attr,
	NULL,
};
ATTRIBUTE_GROUPS(esoc_subsys);

static int esoc_ss_open(struct inode *inode, struct file *file)
{
	struct esoc_subsys *ss = container_of(inode->i_cdev, struct esoc_subsys, cdev);
	struct rproc *rproc;
	int ret;

	if (!READ_ONCE(allow_boot)) {
		dev_info(&ss->dev, "%s: open by %s refused (allow_boot=0)\n",
			 SHIM_SUBSYS_NAME, current->comm);
		return -EAGAIN;
	}

	rproc = esoc_ss_get_rproc(ss);
	if (!rproc) {
		dev_err(&ss->dev, "%s: remoteproc not registered\n", SHIM_SUBSYS_NAME);
		return -ENODEV;
	}

	dev_info(&ss->dev, "%s: power-up vote from %s\n", SHIM_SUBSYS_NAME, current->comm);
	ret = rproc_boot(rproc);
	if (ret) {
		dev_err(&ss->dev, "%s: rproc_boot failed: %d\n", SHIM_SUBSYS_NAME, ret);
		rproc_put(rproc);
		return ret;
	}
	esoc_claim_early_boot(0);
	file->private_data = rproc;
	return 0;
}

static int esoc_ss_release(struct inode *inode, struct file *file)
{
	struct esoc_subsys *ss = container_of(inode->i_cdev, struct esoc_subsys, cdev);
	struct rproc *rproc = file->private_data;

	dev_info(&ss->dev, "%s: power-up vote dropped by %s\n", SHIM_SUBSYS_NAME, current->comm);
	rproc_shutdown(rproc);
	rproc_put(rproc);
	return 0;
}

static const struct file_operations esoc_ss_fops = {
	.owner		= THIS_MODULE,
	.open		= esoc_ss_open,
	.release	= esoc_ss_release,
	.llseek		= noop_llseek,
};

static void esoc_ss_dev_release(struct device *dev)
{
	kfree(to_esoc_subsys(dev));
}

int sm8250_esoc_subsys_register(struct platform_device *pdev,
				struct esoc_clink *esoc_clink)
{
	const struct bus_type *subsys_bus;
	struct esoc_subsys *ss;
	int id, ret;

	if (esoc_ss)
		return 0;

	if (!pdev || !esoc_clink)
		return -EINVAL;

	subsys_bus = sm8250_get_msm_subsys_bus();
	if (!subsys_bus) {
		dev_err(&pdev->dev, "msm_subsys bus unavailable\n");
		return -ENODEV;
	}

	ss = kzalloc(sizeof(*ss), GFP_KERNEL);
	if (!ss)
		return -ENOMEM;

	get_device(&pdev->dev);
	ss->pdev = pdev;
	ss->esoc_clink = esoc_clink;

	ss->class = class_create("subsys");
	if (IS_ERR(ss->class)) {
		ret = PTR_ERR(ss->class);
		goto err_free;
	}

	ret = alloc_chrdev_region(&ss->devt, 0, 1, "subsys");
	if (ret)
		goto err_class;

	id = sm8250_msm_subsys_alloc_id();
	device_initialize(&ss->dev);
	ss->dev.bus = subsys_bus;
	ss->dev.parent = &ss->pdev->dev;
	ss->dev.groups = esoc_subsys_groups;
	ss->dev.release = esoc_ss_dev_release;
	ret = dev_set_name(&ss->dev, "subsys%d", id);
	if (ret)
		goto err_put_dev;
	ret = device_add(&ss->dev);
	if (ret)
		goto err_put_dev;

	cdev_init(&ss->cdev, &esoc_ss_fops);
	ss->cdev.owner = THIS_MODULE;
	ret = cdev_add(&ss->cdev, ss->devt, 1);
	if (ret)
		goto err_del_dev;

	ss->chardev = device_create(ss->class, &ss->pdev->dev, ss->devt, NULL,
				    "subsys_%s", SHIM_SUBSYS_NAME);
	if (IS_ERR(ss->chardev)) {
		ret = PTR_ERR(ss->chardev);
		goto err_cdev;
	}

	esoc_ss = ss;
	dev_info(&ss->dev, "SSR shim ready: name=%s /dev/subsys_%s (parent %s)\n",
		 SHIM_SUBSYS_NAME, SHIM_SUBSYS_NAME, dev_name(&ss->pdev->dev));
	return 0;

err_cdev:
	cdev_del(&ss->cdev);
err_del_dev:
	device_del(&ss->dev);
err_put_dev:
	unregister_chrdev_region(ss->devt, 1);
	class_destroy(ss->class);
	put_device(&pdev->dev);
	put_device(&ss->dev);
	return ret;
err_class:
	class_destroy(ss->class);
err_free:
	put_device(&pdev->dev);
	kfree(ss);
	return ret;
}

void sm8250_esoc_subsys_unregister(void)
{
	struct esoc_subsys *ss = esoc_ss;
	struct platform_device *pdev;

	if (!ss)
		return;
	esoc_ss = NULL;
	pdev = ss->pdev;
	device_destroy(ss->class, ss->devt);
	cdev_del(&ss->cdev);
	unregister_chrdev_region(ss->devt, 1);
	class_destroy(ss->class);
	device_unregister(&ss->dev);
	put_device(&pdev->dev);
}

/*
 * The ramdump service of the vendor reads this parameter of the vendor kernel, and
 * init restarts it again and again if it does not exist. Ramdumps stay off.
 */
#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "subsystem_restart."
static int enable_ramdumps;
module_param(enable_ramdumps, int, 0644);
