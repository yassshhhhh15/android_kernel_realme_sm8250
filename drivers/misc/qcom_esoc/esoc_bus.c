// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013-2015, 2017-2018, 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/idr.h>
#include <linux/slab.h>
#include "esoc.h"

static DEFINE_IDA(esoc_ida);

/*
 * SM8250 safety: stock msm ESOC panics the AP on MDM err-fatal and on
 * modem boot failure. Default to never panic; only an explicit boot/module
 * parameter (read-only afterwards) restores the stock behaviour.
 */
bool esoc_allow_panic;
module_param_named(allow_panic, esoc_allow_panic, bool, 0444);
MODULE_PARM_DESC(allow_panic, "Allow AP panic on SDX err-fatal/boot failure (default N)");

/* SYSFS */
static ssize_t esoc_name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, ESOC_NAME_LEN, "%s", to_esoc_clink(dev)->name);
}

static ssize_t esoc_link_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, ESOC_LINK_LEN, "%s", to_esoc_clink(dev)->link_name);
}

static ssize_t esoc_link_info_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, ESOC_LINK_LEN, "%s", to_esoc_clink(dev)->link_info ?: "");
}

static DEVICE_ATTR_RO(esoc_name);
static DEVICE_ATTR_RO(esoc_link);
static DEVICE_ATTR_RO(esoc_link_info);

static struct attribute *esoc_clink_attrs[] = {
	&dev_attr_esoc_name.attr,
	&dev_attr_esoc_link.attr,
	&dev_attr_esoc_link_info.attr,
	NULL
};

static const struct attribute_group esoc_clink_attr_group = {
	.attrs = esoc_clink_attrs,
};

static const struct attribute_group *esoc_clink_attr_groups[] = {
	&esoc_clink_attr_group,
	NULL,
};

static int esoc_bus_match(struct device *dev, const struct device_driver *drv)
{
	int i = 0;
	struct esoc_clink *esoc_clink = to_esoc_clink(dev);
	const struct esoc_drv *esoc_drv = to_esoc_drv_const(drv);
	int entries = esoc_drv->compat_entries;
	struct esoc_compat *table = esoc_drv->compat_table;

	for (i = 0; i < entries; i++) {
		if (strcasecmp(esoc_clink->name, table[i].name) == 0)
			return 1;
	}
	return 0;
}

void *esoc_device_get_match_data(struct device *dev)
{
	int i = 0;
	struct esoc_clink *esoc_clink = to_esoc_clink(dev);
	struct esoc_drv *esoc_drv = to_esoc_drv(dev->driver);
	int entries = esoc_drv->compat_entries;
	struct esoc_compat *table = esoc_drv->compat_table;

	for (i = 0; i < entries; i++) {
		if (strcasecmp(esoc_clink->name, table[i].name) == 0)
			return table[i].data;
	}

	return ERR_PTR(-EINVAL);
}

static int esoc_bus_probe(struct device *dev)
{
	int ret;
	struct esoc_clink *esoc_clink = to_esoc_clink(dev);
	struct esoc_drv *esoc_drv = to_esoc_drv(dev->driver);

	ret = esoc_drv->probe(esoc_clink, esoc_drv);
	if (ret)
		pr_err("failed to probe %s dev\n", esoc_clink->name);
	return ret;
}

static int esoc_bus_remove(struct device *dev)
{
	int ret;
	struct esoc_clink *esoc_clink = to_esoc_clink(dev);
	struct esoc_drv *esoc_drv = to_esoc_drv(dev->driver);

	ret = esoc_drv->remove(esoc_clink, esoc_drv);
	if (ret)
		pr_err("failed to remove %s dev\n", esoc_clink->name);
	return ret;
}

const struct bus_type esoc_bus_type = {
	.name = "esoc",
	.match = esoc_bus_match,
	.dev_groups = esoc_clink_attr_groups,
};

static void esoc_bus_dev_release(struct device *dev)
{
}

static struct device esoc_bus = {
	.init_name = "esoc-bus",
	.release = esoc_bus_dev_release,
};

/* bus accessor */
static void esoc_clink_release(struct device *dev)
{
	struct esoc_clink *esoc_clink = to_esoc_clink(dev);

	ida_free(&esoc_ida, esoc_clink->id);
}

static int esoc_clink_match_id(struct device *dev, const void *id)
{
	struct esoc_clink *esoc_clink = to_esoc_clink(dev);
	const int *esoc_id = id;

	if (esoc_clink->id == *esoc_id) {
		if (!try_module_get(esoc_clink->owner))
			return 0;
		return 1;
	}
	return 0;
}

static int esoc_clink_match_node(struct device *dev, const void *id)
{
	struct esoc_clink *esoc_clink = to_esoc_clink(dev);

	if (esoc_clink->np == id) {
		if (!try_module_get(esoc_clink->owner))
			return 0;
		return 1;
	}
	return 0;
}

void esoc_for_each_dev(void *data, esoc_func_t fn)
{
	bus_for_each_dev(&esoc_bus_type, NULL, data, fn);
}

struct esoc_clink *get_esoc_clink(int id)
{
	struct device *dev;

	dev = bus_find_device(&esoc_bus_type, NULL, &id, esoc_clink_match_id);
	if (IS_ERR_OR_NULL(dev))
		return NULL;
	return to_esoc_clink(dev);
}

struct esoc_clink *get_esoc_clink_by_node(struct device_node *node)
{
	struct device *dev;

	dev = bus_find_device(&esoc_bus_type, NULL, node, esoc_clink_match_node);
	if (IS_ERR_OR_NULL(dev))
		return NULL;
	return to_esoc_clink(dev);
}

void put_esoc_clink(struct esoc_clink *esoc_clink)
{
	module_put(esoc_clink->owner);
	put_device(&esoc_clink->dev);
}

bool esoc_req_eng_enabled(struct esoc_clink *esoc_clink)
{
	return esoc_clink->req_eng != NULL;
}

bool esoc_cmd_eng_enabled(struct esoc_clink *esoc_clink)
{
	return esoc_clink->cmd_eng != NULL;
}

/* ssr operations */
int esoc_clink_register_rproc(struct esoc_clink *esoc_clink)
{
	int ret;
	char rproc_name[16];

	snprintf(rproc_name, sizeof(rproc_name), "esoc%u", esoc_clink->id);
	esoc_clink->dev.of_node = esoc_clink->np;
	esoc_clink->rproc = rproc_alloc(&esoc_clink->dev, rproc_name,
					&esoc_clink->ops, esoc_clink->fw, 0);
	if (!esoc_clink->rproc) {
		dev_err(&esoc_clink->dev, "unable to allocate remoteproc\n");
		return -ENOMEM;
	}

	/*
	 * Start with remoteproc auto-recovery off; mdm_ssr_fn() enables it
	 * strictly per-attempt when ssr_max_retries budget and cooldown pass,
	 * then immediately re-arms recovery_disabled after recovery finishes.
	 */
	esoc_clink->rproc->recovery_disabled = true;
	esoc_clink->rproc->auto_boot = false;
	/*
	 * Pass ssctl_instance=0 so sysmon_stop() does NOT send
	 * SSCTL_SHUTDOWN_REQ to SDX55M before mdm_rproc_shutdown() tears down
	 * MHI and suspends PCIe RC2 (otherwise SDX55M drops PCIe while MHI is
	 * live, causing an AP AXI hard lock). Other subsystems (adsp/slpi/cdsp)
	 * still receive BEFORE/AFTER_SHUTDOWN notifications.
	 */
	esoc_clink->rproc_sysmon = qcom_add_sysmon_subdev(esoc_clink->rproc,
							  esoc_clink->sysmon_name,
							  0);
	if (IS_ERR(esoc_clink->rproc_sysmon)) {
		dev_err(&esoc_clink->dev, "Failed to register sysmon\n");
		ret = PTR_ERR(esoc_clink->rproc_sysmon);
		goto free_rproc;
	}

	ret = rproc_add(esoc_clink->rproc);
	if (ret) {
		dev_err(&esoc_clink->dev, "unable to add remoteproc\n");
		goto remove_subdev;
	}

	return 0;

remove_subdev:
	qcom_remove_sysmon_subdev(esoc_clink->rproc_sysmon);
free_rproc:
	rproc_free(esoc_clink->rproc);
	esoc_clink->rproc = NULL;
	return ret;
}

void esoc_clink_unregister_rproc(struct esoc_clink *esoc_clink)
{
	if (!esoc_clink->rproc)
		return;
	rproc_del(esoc_clink->rproc);
	qcom_remove_sysmon_subdev(esoc_clink->rproc_sysmon);
	rproc_free(esoc_clink->rproc);
	esoc_clink->rproc = NULL;
}

int esoc_clink_request_ssr(struct esoc_clink *esoc_clink)
{
	if (!esoc_clink || !esoc_clink->rproc)
		return -ENODEV;

	if (esoc_clink->rproc->recovery_disabled && esoc_allow_panic)
		panic("Panicking, remoteproc %s crashed\n", esoc_clink->rproc->name);

	esoc_mdm_log("%s crashed; reporting crash to remoteproc (recovery_disabled=%d allow_panic=%d)\n",
		     esoc_clink->rproc->name,
		     esoc_clink->rproc->recovery_disabled,
		     esoc_allow_panic);
	dev_warn(&esoc_clink->dev,
		 "%s crashed; reporting crash to remoteproc (recovery_disabled=%d allow_panic=%d)\n",
		 esoc_clink->rproc->name,
		 esoc_clink->rproc->recovery_disabled,
		 esoc_allow_panic);
	rproc_report_crash(esoc_clink->rproc, RPROC_FATAL_ERROR);
	return 0;
}

/* bus operations */
void esoc_clink_evt_notify(enum esoc_evt evt, struct esoc_clink *esoc_clink)
{
	unsigned long flags;

	spin_lock_irqsave(&esoc_clink->notify_lock, flags);
	notify_esoc_clients(esoc_clink, evt);
	if (esoc_clink->req_eng && esoc_clink->req_eng->handle_clink_evt)
		esoc_clink->req_eng->handle_clink_evt(evt, esoc_clink->req_eng);
	if (esoc_clink->cmd_eng && esoc_clink->cmd_eng->handle_clink_evt)
		esoc_clink->cmd_eng->handle_clink_evt(evt, esoc_clink->cmd_eng);
	spin_unlock_irqrestore(&esoc_clink->notify_lock, flags);
}

void *get_esoc_clink_data(struct esoc_clink *esoc)
{
	return esoc->clink_data;
}

void set_esoc_clink_data(struct esoc_clink *esoc, void *data)
{
	esoc->clink_data = data;
}

void esoc_clink_queue_request(enum esoc_req req, struct esoc_clink *esoc_clink)
{
	unsigned long flags;
	struct esoc_eng *req_eng;

	spin_lock_irqsave(&esoc_clink->notify_lock, flags);
	if (esoc_clink->req_eng != NULL) {
		req_eng = esoc_clink->req_eng;
		req_eng->handle_clink_req(req, req_eng);
	}
	spin_unlock_irqrestore(&esoc_clink->notify_lock, flags);
}

void esoc_set_drv_data(struct esoc_clink *esoc_clink, void *data)
{
	dev_set_drvdata(&esoc_clink->dev, data);
}

void *esoc_get_drv_data(struct esoc_clink *esoc_clink)
{
	return dev_get_drvdata(&esoc_clink->dev);
}

/* bus registration functions */
void esoc_clink_unregister(struct esoc_clink *esoc_clink)
{
	if (get_device(&esoc_clink->dev) != NULL) {
		esoc_clink_del_device(&esoc_clink->dev, NULL);
		device_unregister(&esoc_clink->dev);
		put_device(&esoc_clink->dev);
	}
}

int esoc_clink_register(struct esoc_clink *esoc_clink)
{
	int id, err;
	struct device *dev;

	if (!esoc_clink->name || !esoc_clink->link_name || !esoc_clink->clink_ops) {
		dev_err(esoc_clink->parent, "invalid esoc arguments\n");
		return -EINVAL;
	}
	id = ida_alloc_max(&esoc_ida, ESOC_DEV_MAX - 1, GFP_KERNEL);
	if (id < 0) {
		err = id;
		goto exit_err;
	}
	esoc_clink->id = id;
	dev = &esoc_clink->dev;
	dev->bus = &esoc_bus_type;
	dev->release = esoc_clink_release;
	spin_lock_init(&esoc_clink->notify_lock);
	if (!esoc_clink->parent)
		dev->parent = &esoc_bus;
	else
		dev->parent = esoc_clink->parent;
	dev_set_name(dev, "esoc%d", id);
	err = device_register(dev);
	if (err) {
		dev_err(esoc_clink->parent, "esoc device register failed\n");
		put_device(dev);
		goto exit_err;
	}

	err = esoc_clink_add_device(&esoc_clink->dev, NULL);
	if (err) {
		device_unregister(dev);
		goto exit_err;
	}

	return 0;
exit_err:
	pr_err("unable to register %s, err = %d\n", esoc_clink->name, err);
	return err;
}

int esoc_clink_register_req_eng(struct esoc_clink *esoc_clink,
				struct esoc_eng *eng)
{
	if (esoc_clink->req_eng)
		return -EBUSY;
	if (!eng->handle_clink_req)
		return -EINVAL;
	esoc_clink->req_eng = eng;
	eng->esoc_clink = esoc_clink;
	esoc_clink_evt_notify(ESOC_REQ_ENG_ON, esoc_clink);
	return 0;
}

int esoc_clink_register_cmd_eng(struct esoc_clink *esoc_clink,
				struct esoc_eng *eng)
{
	if (esoc_clink->cmd_eng)
		return -EBUSY;
	esoc_clink->cmd_eng = eng;
	eng->esoc_clink = esoc_clink;
	esoc_clink_evt_notify(ESOC_CMD_ENG_ON, esoc_clink);
	return 0;
}

void esoc_clink_unregister_req_eng(struct esoc_clink *esoc_clink,
				   struct esoc_eng *eng)
{
	esoc_clink->req_eng = NULL;
	esoc_clink_evt_notify(ESOC_REQ_ENG_OFF, esoc_clink);
}

void esoc_clink_unregister_cmd_eng(struct esoc_clink *esoc_clink,
				   struct esoc_eng *eng)
{
	esoc_clink->cmd_eng = NULL;
	esoc_clink_evt_notify(ESOC_CMD_ENG_OFF, esoc_clink);
}

int esoc_driver_register(struct esoc_drv *driver)
{
	driver->driver.bus = &esoc_bus_type;
	driver->driver.owner = driver->owner;
	driver->driver.probe = esoc_bus_probe;
	driver->driver.remove = esoc_bus_remove;
	return driver_register(&driver->driver);
}

void esoc_driver_unregister(struct esoc_drv *driver)
{
	driver_unregister(&driver->driver);
}

int __init esoc_bus_init(void)
{
	int ret;

	ret = device_register(&esoc_bus);
	if (ret) {
		pr_err("esoc bus device register fail\n");
		put_device(&esoc_bus);
		return ret;
	}
	ret = bus_register(&esoc_bus_type);
	if (ret) {
		pr_err("esoc bus register fail\n");
		goto err_bus;
	}
	pr_debug("esoc bus registration done\n");
	ret = esoc_dev_init();
	if (ret) {
		pr_err("esoc userspace driver initialization failed\n");
		goto err_dev;
	}
	ret = mdm_drv_init();
	if (ret) {
		pr_err("esoc failed to initialize ssr driver\n");
		goto err_drv;
	}
	return 0;
err_drv:
	esoc_dev_exit();
err_dev:
	bus_unregister(&esoc_bus_type);
err_bus:
	device_unregister(&esoc_bus);
	return ret;
}

void esoc_bus_exit(void)
{
	mdm_drv_exit();
	esoc_dev_exit();
	bus_unregister(&esoc_bus_type);
	device_unregister(&esoc_bus);
}
