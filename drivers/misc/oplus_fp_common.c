// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 multi-device oplus_fp_common + OFP notifier bridge.
 * Exposes /proc/fp_id, /proc/lcd_type, /proc/tee_bind_core, /proc/fp_kernel_event
 * and bridges display OFP UI_READY/blank and touch events to goodix_optical_fp.
 */

#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/sm8250_oplus_ofp.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

static char g_fp_manu[FP_ID_MAX_LENGTH] = "unknown";
static char g_lcd_manu[FP_ID_MAX_LENGTH] = "samsung";
static enum fp_vendor g_fpsensor_type = FP_UNKNOWN;

static DEFINE_MUTEX(g_opticalfp_lock);
static opticalfp_handler g_opticalfp_handler;
static BLOCKING_NOTIFIER_HEAD(g_sm8250_ofp_chain);

static struct fingerprint_message_t g_fp_msg;
static int g_fp_event_type = FP_DIRVER_NETLINK;
static int g_fp_event_ready;
static DECLARE_WAIT_QUEUE_HEAD(g_fp_waitq);
static DEFINE_MUTEX(g_fp_msg_lock);

enum fp_vendor get_fpsensor_type(void)
{
	return g_fpsensor_type;
}
EXPORT_SYMBOL_GPL(get_fpsensor_type);

void opticalfp_irq_handler_register(opticalfp_handler handler)
{
	mutex_lock(&g_opticalfp_lock);
	g_opticalfp_handler = handler;
	mutex_unlock(&g_opticalfp_lock);
}
EXPORT_SYMBOL_GPL(opticalfp_irq_handler_register);

int opticalfp_irq_handler(struct fp_underscreen_info *tp_info)
{
	opticalfp_handler fn;

	mutex_lock(&g_opticalfp_lock);
	fn = g_opticalfp_handler;
	mutex_unlock(&g_opticalfp_lock);

	if (fn)
		return fn(tp_info);
	return FP_UNKNOWN;
}
EXPORT_SYMBOL_GPL(opticalfp_irq_handler);

int sm8250_ofp_register_client(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&g_sm8250_ofp_chain, nb);
}
EXPORT_SYMBOL_GPL(sm8250_ofp_register_client);

int sm8250_ofp_unregister_client(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&g_sm8250_ofp_chain, nb);
}
EXPORT_SYMBOL_GPL(sm8250_ofp_unregister_client);

void sm8250_ofp_notify(unsigned long event)
{
	blocking_notifier_call_chain(&g_sm8250_ofp_chain, event, NULL);
}
EXPORT_SYMBOL_GPL(sm8250_ofp_notify);

int get_fp_driver_event_type(void)
{
	return READ_ONCE(g_fp_event_type);
}
EXPORT_SYMBOL_GPL(get_fp_driver_event_type);

void set_fp_driver_event_type(int type)
{
	WRITE_ONCE(g_fp_event_type, type);
}
EXPORT_SYMBOL_GPL(set_fp_driver_event_type);

int send_fingerprint_message(int module, int event, void *data, unsigned int size)
{
	if (get_fp_driver_event_type() != FP_DRIVER_INTERRUPT)
		return 0;

	mutex_lock(&g_fp_msg_lock);
	memset(&g_fp_msg, 0, sizeof(g_fp_msg));
	g_fp_msg.module = module;
	switch (module) {
	case E_FP_TP:
		g_fp_msg.event = event == 1 ? E_FP_EVENT_TP_TOUCHDOWN : E_FP_EVENT_TP_TOUCHUP;
		if (data && size) {
			g_fp_msg.out_size = min_t(unsigned int, size, MAX_MESSAGE_SIZE);
			memcpy(g_fp_msg.out_buf, data, g_fp_msg.out_size);
		}
		break;
	case E_FP_LCD:
		g_fp_msg.event = event == 1 ? E_FP_EVENT_UI_READY : E_FP_EVENT_UI_DISAPPEAR;
		break;
	case E_FP_HAL:
		g_fp_msg.event = E_FP_EVENT_STOP_INTERRUPT;
		break;
	default:
		g_fp_msg.event = event;
		break;
	}
	WRITE_ONCE(g_fp_event_ready, 1);
	mutex_unlock(&g_fp_msg_lock);
	wake_up_interruptible(&g_fp_waitq);
	return 0;
}
EXPORT_SYMBOL_GPL(send_fingerprint_message);

int wait_fingerprint_event(void *data, unsigned int size,
			   struct fingerprint_message_t **msg)
{
	int ret;

	ret = wait_event_interruptible(g_fp_waitq, READ_ONCE(g_fp_event_ready) == 1);
	if (msg)
		*msg = &g_fp_msg;
	WRITE_ONCE(g_fp_event_ready, 0);
	return ret;
}
EXPORT_SYMBOL_GPL(wait_fingerprint_event);

static ssize_t fp_id_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	return simple_read_from_buffer(buf, count, pos, g_fp_manu, strlen(g_fp_manu));
}

static ssize_t fp_id_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	size_t n = min_t(size_t, count, FP_ID_MAX_LENGTH - 1);

	if (!n)
		return 0;
	if (copy_from_user(g_fp_manu, buf, n))
		return -EFAULT;
	g_fp_manu[n] = '\0';
	return count;
}

static const struct proc_ops fp_id_fops = {
	.proc_read = fp_id_read,
	.proc_write = fp_id_write,
};

static ssize_t lcd_type_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	return simple_read_from_buffer(buf, count, pos, g_lcd_manu, strlen(g_lcd_manu));
}

static const struct proc_ops lcd_type_fops = {
	.proc_read = lcd_type_read,
};

static ssize_t tee_bind_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	char tmp[32];
	size_t n = min_t(size_t, count, sizeof(tmp) - 1);

	if (copy_from_user(tmp, buf, n))
		return -EFAULT;
	tmp[n] = '\0';
	return count;
}

static const struct proc_ops tee_bind_fops = {
	.proc_write = tee_bind_write,
};

static ssize_t fp_event_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	int val = get_fp_driver_event_type();

	if (count != sizeof(val))
		return -EINVAL;
	if (copy_to_user(buf, &val, sizeof(val)))
		return -EFAULT;
	return count;
}

static const struct proc_ops fp_event_fops = {
	.proc_read = fp_event_read,
};

static int oplus_fp_common_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct device_node *child;
	struct gpio_desc *id_gpio;
	u32 fp_id_num = 1;
	u32 fp_id[MAX_ID_AMOUNT] = { 0 };
	bool matched = false;
	u32 i;

	of_property_read_u32(np, "oplus,fp_gpio_num", &fp_id_num);
	if (fp_id_num > MAX_ID_AMOUNT)
		return -EINVAL;

	for (i = 0; i < fp_id_num; i++) {
		char prop[32];

		snprintf(prop, sizeof(prop), "oplus,fp-id%u", i);
		id_gpio = devm_gpiod_get_optional(dev, prop, GPIOD_IN);
		if (IS_ERR(id_gpio))
			return dev_err_probe(dev, PTR_ERR(id_gpio), "failed to get %s-gpios\n", prop);
		if (id_gpio) {
			fp_id[i] = gpiod_get_value_cansleep(id_gpio) ? 1 : 0;
			dev_info(dev, "fp_id[%u] = %u\n", i, fp_id[i]);
		}
	}

	for_each_available_child_of_node(np, child) {
		u32 cid[MAX_ID_AMOUNT] = { 0 };
		u32 vendor_chip = FP_UNKNOWN;
		const char *chip_name = NULL;
		bool ok = true;

		for (i = 0; i < fp_id_num; i++) {
			if (of_property_read_u32_index(child, "oplus,fp-id", i, &cid[i]) ||
			    cid[i] != fp_id[i]) {
				ok = false;
				break;
			}
		}
		if (!ok)
			continue;

		if (of_property_read_u32(child, "vendor-chip", &vendor_chip) ||
		    of_property_read_string(child, "chip-name", &chip_name))
			continue;

		g_fpsensor_type = (enum fp_vendor)vendor_chip;
		strscpy(g_fp_manu, chip_name, sizeof(g_fp_manu));
		matched = true;
		dev_info(dev, "matched sensor: vendor_chip=%u chip_name=%s\n",
			 vendor_chip, g_fp_manu);
		of_node_put(child);
		break;
	}

	if (!matched) {
		const char *fallback_name = NULL;
		u32 fallback_chip = FP_UNKNOWN;

		if (!of_property_read_string(np, "oplus,default-chip-name", &fallback_name)) {
			of_property_read_u32(np, "oplus,default-vendor-chip", &fallback_chip);
			g_fpsensor_type = (enum fp_vendor)fallback_chip;
			strscpy(g_fp_manu, fallback_name, sizeof(g_fp_manu));
			dev_warn(dev, "no matching fp_id child; using DT fallback %s\n", g_fp_manu);
		} else {
			dev_warn(dev, "no matching fp_id child; leaving sensor unknown\n");
		}
	}

	proc_create("fp_id", 0666, NULL, &fp_id_fops);
	proc_create("lcd_type", 0444, NULL, &lcd_type_fops);
	proc_create("tee_bind_core", 0666, NULL, &tee_bind_fops);
	proc_create("fp_kernel_event", 0666, NULL, &fp_event_fops);

	set_fp_driver_event_type(FP_DIRVER_NETLINK);
	return 0;
}

static const struct of_device_id oplus_fp_common_of_match[] = {
	{ .compatible = "oplus,fp_common" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_fp_common_of_match);

static struct platform_driver oplus_fp_common_driver = {
	.probe = oplus_fp_common_probe,
	.driver = {
		.name = "oplus_fp_common",
		.of_match_table = oplus_fp_common_of_match,
	},
};

static int __init oplus_fp_common_init(void)
{
	return platform_driver_register(&oplus_fp_common_driver);
}
subsys_initcall(oplus_fp_common_init);

MODULE_DESCRIPTION("SM8250 OPLUS fingerprint common ID and OFP event bridge");
MODULE_LICENSE("GPL");
