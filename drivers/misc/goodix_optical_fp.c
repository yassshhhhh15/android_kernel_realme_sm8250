// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix optical in-display fingerprint driver for SM8250 OPLUS devices
 * Ported cleanly to Linux 6.18 (gpiod, wakeup_source, miscdevice /dev/goodix_fp,
 * Netlink protocol 25, and sm8250_ofp display notifier).
 */

#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/sm8250_oplus_ofp.h>
#include <linux/uaccess.h>
#include <net/netlink.h>
#include <net/sock.h>

#define GF_IOC_MAGIC			'g'
#define GF_IOC_INIT			_IOR(GF_IOC_MAGIC, 0, u8)
#define GF_IOC_EXIT			_IO(GF_IOC_MAGIC, 1)
#define GF_IOC_RESET			_IO(GF_IOC_MAGIC, 2)
#define GF_IOC_ENABLE_IRQ		_IO(GF_IOC_MAGIC, 3)
#define GF_IOC_DISABLE_IRQ		_IO(GF_IOC_MAGIC, 4)
#define GF_IOC_ENABLE_SPI_CLK		_IOW(GF_IOC_MAGIC, 5, u32)
#define GF_IOC_DISABLE_SPI_CLK		_IO(GF_IOC_MAGIC, 6)
#define GF_IOC_ENABLE_POWER		_IO(GF_IOC_MAGIC, 7)
#define GF_IOC_DISABLE_POWER		_IO(GF_IOC_MAGIC, 8)
#define GF_IOC_INPUT_KEY_EVENT		_IOW(GF_IOC_MAGIC, 9, struct gf_key)
#define GF_IOC_ENTER_SLEEP_MODE		_IO(GF_IOC_MAGIC, 10)
#define GF_IOC_GET_FW_INFO		_IOR(GF_IOC_MAGIC, 11, u8)
#define GF_IOC_REMOVE			_IO(GF_IOC_MAGIC, 12)
#define GF_IOC_CHIP_INFO		_IOW(GF_IOC_MAGIC, 13, struct gf_ioc_chip_info)
#define GF_IOC_NAV_EVENT		_IOW(GF_IOC_MAGIC, 14, u32)
#define GF_IOC_POWER_RESET		_IO(GF_IOC_MAGIC, 17)
#define GF_IOC_WAKELOCK_TIMEOUT_ENABLE	_IO(GF_IOC_MAGIC, 18)
#define GF_IOC_WAKELOCK_TIMEOUT_DISABLE	_IO(GF_IOC_MAGIC, 19)
#define GF_IOC_CLEAN_TOUCH_FLAG		_IO(GF_IOC_MAGIC, 20)
#define GF_IOC_AUTO_SEND_TOUCHDOWN	_IO(GF_IOC_MAGIC, 21)
#define GF_IOC_AUTO_SEND_TOUCHUP	_IO(GF_IOC_MAGIC, 22)
#define GF_IOC_STOP_WAIT_INTERRUPT_EVENT _IO(GF_IOC_MAGIC, 23)

#define NETLINK_GOODIX			25
#define GF_NL_MAX_MSGSIZE		32

#define GF_NET_EVENT_TEST		0
#define GF_NET_EVENT_IRQ		1
#define GF_NET_EVENT_SCR_OFF		2
#define GF_NET_EVENT_SCR_ON		3
#define GF_NET_EVENT_TP_TOUCHDOWN	4
#define GF_NET_EVENT_TP_TOUCHUP		5
#define GF_NET_EVENT_UI_READY		6
#define GF_NET_EVENT_UI_DISAPPEAR	7

enum gf_key_event {
	GF_KEY_NONE = 0,
	GF_KEY_HOME,
	GF_KEY_POWER,
	GF_KEY_MENU,
	GF_KEY_BACK,
	GF_KEY_CAMERA,
};

struct gf_key {
	u32 key;
	u32 value;
};

struct gf_ioc_chip_info {
	u8 vendor_id;
	u8 mode;
	u8 operation;
	u8 reserved[5];
};

struct gf_dev {
	struct device *dev;
	struct miscdevice miscdev;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *irq_gpio;
	struct regulator *vdd;
	u32 vdd_min_uv;
	u32 vdd_max_uv;
	u32 vdd_load_ua;
	u32 notify_tpinfo_flag;
	int irq;
	bool irq_requested;
	bool irq_enabled;
	bool power_on;
	bool device_available;
	unsigned int users;
	unsigned int last_touch_state;
	struct fp_underscreen_info tp_info;
	struct mutex lock;
	struct wakeup_source *fp_ws;
	struct wakeup_source *cmd_ws;
	struct notifier_block ofp_nb;
	struct sock *nl_sk;
	u32 nl_pid;
};

static struct gf_dev *g_gf;

static void gf_sendnlmsg(struct gf_dev *gf, u8 cmd)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	struct netlink_msg_info msg_info;
	u32 pid;
	int ret;

	if (!gf || !gf->nl_sk || get_fp_driver_event_type() != FP_DIRVER_NETLINK)
		return;

	pid = READ_ONCE(gf->nl_pid);
	if (!pid)
		return;

	skb = nlmsg_new(GF_NL_MAX_MSGSIZE, GFP_KERNEL);
	if (!skb)
		return;

	nlh = nlmsg_put(skb, 0, 0, 0, GF_NL_MAX_MSGSIZE, 0);
	if (!nlh) {
		kfree_skb(skb);
		return;
	}
	NETLINK_CB(skb).portid = 0;
	NETLINK_CB(skb).dst_group = 0;

	if (gf->notify_tpinfo_flag &&
	    (cmd == GF_NET_EVENT_TP_TOUCHDOWN || cmd == GF_NET_EVENT_TP_TOUCHUP)) {
		msg_info.netlink_cmd = cmd;
		msg_info.tp_info = gf->tp_info;
		memcpy(nlmsg_data(nlh), &msg_info, sizeof(msg_info));
	} else {
		memcpy(nlmsg_data(nlh), &cmd, sizeof(cmd));
	}

	ret = netlink_unicast(gf->nl_sk, skb, pid, MSG_DONTWAIT);
	if (ret < 0)
		dev_dbg(gf->dev, "netlink_unicast(cmd=%u, pid=%u) failed: %d\n", cmd, pid, ret);
}

static void gf_nl_recv(struct sk_buff *skb)
{
	struct nlmsghdr *nlh;

	if (!g_gf || skb->len < NLMSG_HDRLEN)
		return;
	nlh = nlmsg_hdr(skb);
	if (nlh->nlmsg_pid)
		WRITE_ONCE(g_gf->nl_pid, nlh->nlmsg_pid);
}

static int gf_power_on(struct gf_dev *gf)
{
	int rc;

	if (gf->power_on)
		return 0;

	if (gf->vdd) {
		if (regulator_count_voltages(gf->vdd) > 0 && gf->vdd_min_uv && gf->vdd_max_uv) {
			rc = regulator_set_voltage(gf->vdd, gf->vdd_min_uv, gf->vdd_max_uv);
			if (rc == -EINVAL && gf->vdd_min_uv == gf->vdd_max_uv) {
				/* PM8150 RPMh LDOs step in 8 mV increments; retry aligned window. */
				u32 lo = rounddown(gf->vdd_min_uv, 8000);
				u32 hi = roundup(gf->vdd_max_uv, 8000);

				rc = regulator_set_voltage(gf->vdd, lo, hi);
			}
			if (rc)
				dev_warn(gf->dev, "ldo set_voltage(%u..%u) failed: %d\n",
					 gf->vdd_min_uv, gf->vdd_max_uv, rc);
		}
		if (gf->vdd_load_ua) {
			rc = regulator_set_load(gf->vdd, gf->vdd_load_ua);
			if (rc < 0)
				dev_warn(gf->dev, "ldo set_load(%u) failed: %d\n",
					 gf->vdd_load_ua, rc);
		}
		rc = regulator_enable(gf->vdd);
		if (rc) {
			dev_err(gf->dev, "failed to enable goodix ldo: %d\n", rc);
			return rc;
		}
	}

	gf->power_on = true;
	msleep(30);
	return 0;
}

static void gf_power_off(struct gf_dev *gf)
{
	if (!gf->power_on)
		return;

	if (gf->reset_gpio)
		gpiod_set_value_cansleep(gf->reset_gpio, 0);
	if (gf->vdd)
		regulator_disable(gf->vdd);

	gf->power_on = false;
	msleep(30);
}

static void gf_hw_reset(struct gf_dev *gf, unsigned int delay_ms)
{
	if (!gf->reset_gpio)
		return;
	gpiod_set_value_cansleep(gf->reset_gpio, 0);
	msleep(5);
	gpiod_set_value_cansleep(gf->reset_gpio, 1);
	msleep(delay_ms);
}

static void gf_enable_irq_locked(struct gf_dev *gf)
{
	if (!gf->irq_requested || gf->irq_enabled)
		return;
	enable_irq(gf->irq);
	gf->irq_enabled = true;
}

static void gf_disable_irq_locked(struct gf_dev *gf)
{
	if (!gf->irq_requested || !gf->irq_enabled)
		return;
	gf->irq_enabled = false;
	disable_irq(gf->irq);
}

static irqreturn_t gf_irq_thread(int irq, void *data)
{
	struct gf_dev *gf = data;

	if (gf->fp_ws)
		__pm_wakeup_event(gf->fp_ws, 500);
	gf_sendnlmsg(gf, GF_NET_EVENT_IRQ);
	send_fingerprint_message(E_FP_SENSOR, GF_NET_EVENT_IRQ, NULL, 0);
	return IRQ_HANDLED;
}

static int gf_opticalfp_cb(struct fp_underscreen_info *tp_info)
{
	struct gf_dev *gf = g_gf;
	u8 cmd;

	if (!gf || !tp_info)
		return 0;

	if (tp_info->touch_state == gf->last_touch_state)
		return IRQ_HANDLED;

	gf->tp_info = *tp_info;
	gf->last_touch_state = tp_info->touch_state;
	if (gf->fp_ws)
		__pm_wakeup_event(gf->fp_ws, 500);

	cmd = tp_info->touch_state ? GF_NET_EVENT_TP_TOUCHDOWN : GF_NET_EVENT_TP_TOUCHUP;
	gf_sendnlmsg(gf, cmd);
	send_fingerprint_message(E_FP_TP, tp_info->touch_state,
				 tp_info, sizeof(*tp_info));
	return IRQ_HANDLED;
}

static int gf_ofp_notifier_cb(struct notifier_block *nb, unsigned long event, void *data)
{
	struct gf_dev *gf = container_of(nb, struct gf_dev, ofp_nb);

	switch (event) {
	case SM8250_OFP_UI_READY:
		dev_info(gf->dev, "OFP UI_READY -> netlink\n");
		gf_sendnlmsg(gf, GF_NET_EVENT_UI_READY);
		send_fingerprint_message(E_FP_LCD, 1, NULL, 0);
		break;
	case SM8250_OFP_UI_DISAPPEAR:
		dev_info(gf->dev, "OFP UI_DISAPPEAR -> netlink\n");
		gf_sendnlmsg(gf, GF_NET_EVENT_UI_DISAPPEAR);
		send_fingerprint_message(E_FP_LCD, 0, NULL, 0);
		break;
	case SM8250_OFP_SCR_OFF:
		if (gf->device_available) {
			gf_sendnlmsg(gf, GF_NET_EVENT_SCR_OFF);
			send_fingerprint_message(E_FP_SENSOR, GF_NET_EVENT_SCR_OFF, NULL, 0);
		}
		break;
	case SM8250_OFP_SCR_ON:
		if (gf->device_available) {
			gf_sendnlmsg(gf, GF_NET_EVENT_SCR_ON);
			send_fingerprint_message(E_FP_SENSOR, GF_NET_EVENT_SCR_ON, NULL, 0);
		}
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

static void gf_report_key(struct gf_dev *gf, const struct gf_key *k)
{
	unsigned int code;

	if (!gf->input)
		return;

	switch (k->key) {
	case GF_KEY_HOME:
		code = KEY_HOME;
		input_report_key(gf->input, code, k->value);
		input_sync(gf->input);
		return;
	case GF_KEY_POWER:
		code = KEY_POWER;
		break;
	case GF_KEY_CAMERA:
		code = KEY_CAMERA;
		break;
	default:
		return;
	}

	if (k->value == 1) {
		input_report_key(gf->input, code, 1);
		input_sync(gf->input);
		input_report_key(gf->input, code, 0);
		input_sync(gf->input);
	}
}

static long gf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct gf_dev *gf = filp->private_data;
	u8 netlink_route = NETLINK_GOODIX;
	struct gf_key k;
	struct gf_ioc_chip_info info;
	struct fp_underscreen_info tp_info = { 0 };
	int rc = 0;

	if (!gf || _IOC_TYPE(cmd) != GF_IOC_MAGIC)
		return -ENODEV;

	mutex_lock(&gf->lock);

	if (!gf->device_available &&
	    cmd != GF_IOC_ENABLE_POWER &&
	    cmd != GF_IOC_DISABLE_POWER &&
	    cmd != GF_IOC_POWER_RESET &&
	    cmd != GF_IOC_INIT) {
		mutex_unlock(&gf->lock);
		return -ENODEV;
	}

	switch (cmd) {
	case GF_IOC_INIT:
		if (copy_to_user((void __user *)arg, &netlink_route, sizeof(netlink_route)))
			rc = -EFAULT;
		break;
	case GF_IOC_EXIT:
	case GF_IOC_ENABLE_SPI_CLK:
	case GF_IOC_DISABLE_SPI_CLK:
	case GF_IOC_ENTER_SLEEP_MODE:
	case GF_IOC_GET_FW_INFO:
	case GF_IOC_NAV_EVENT:
		break;
	case GF_IOC_DISABLE_IRQ:
		gf_disable_irq_locked(gf);
		break;
	case GF_IOC_ENABLE_IRQ:
		gf_enable_irq_locked(gf);
		break;
	case GF_IOC_RESET:
		gf_hw_reset(gf, 10);
		break;
	case GF_IOC_ENABLE_POWER:
		rc = gf_power_on(gf);
		if (!rc)
			gf->device_available = true;
		break;
	case GF_IOC_DISABLE_POWER:
		gf_power_off(gf);
		gf->device_available = false;
		break;
	case GF_IOC_POWER_RESET:
		if (gf->reset_gpio)
			gpiod_set_value_cansleep(gf->reset_gpio, 0);
		gf_power_off(gf);
		msleep(50);
		rc = gf_power_on(gf);
		if (!rc) {
			if (gf->reset_gpio)
				gpiod_set_value_cansleep(gf->reset_gpio, 1);
			msleep(3);
			gf->device_available = true;
		}
		break;
	case GF_IOC_INPUT_KEY_EVENT:
		if (copy_from_user(&k, (void __user *)arg, sizeof(k))) {
			rc = -EFAULT;
			break;
		}
		gf_report_key(gf, &k);
		break;
	case GF_IOC_CHIP_INFO:
		if (copy_from_user(&info, (void __user *)arg, sizeof(info))) {
			rc = -EFAULT;
			break;
		}
		dev_info(gf->dev, "chip_info: vendor=%#x mode=%#x op=%#x\n",
			 info.vendor_id, info.mode, info.operation);
		break;
	case GF_IOC_REMOVE:
		gf_disable_irq_locked(gf);
		gf_power_off(gf);
		gf->device_available = false;
		send_fingerprint_message(E_FP_HAL, 0, NULL, 0);
		break;
	case GF_IOC_WAKELOCK_TIMEOUT_ENABLE:
		if (gf->cmd_ws)
			__pm_wakeup_event(gf->cmd_ws, 1000);
		break;
	case GF_IOC_WAKELOCK_TIMEOUT_DISABLE:
		if (gf->cmd_ws)
			__pm_relax(gf->cmd_ws);
		break;
	case GF_IOC_CLEAN_TOUCH_FLAG:
		gf->last_touch_state = 0;
		break;
	case GF_IOC_AUTO_SEND_TOUCHDOWN:
		mutex_unlock(&gf->lock);
		tp_info.touch_state = 1;
		gf_opticalfp_cb(&tp_info);
		return 0;
	case GF_IOC_AUTO_SEND_TOUCHUP:
		mutex_unlock(&gf->lock);
		tp_info.touch_state = 0;
		gf_opticalfp_cb(&tp_info);
		return 0;
	case GF_IOC_STOP_WAIT_INTERRUPT_EVENT:
		send_fingerprint_message(E_FP_HAL, 0, NULL, 0);
		break;
	default:
		dev_dbg(gf->dev, "unsupported ioctl %#x\n", cmd);
		break;
	}

	mutex_unlock(&gf->lock);
	return rc;
}

static int gf_open(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf = g_gf;
	int rc = 0;

	if (!gf)
		return -ENXIO;

	mutex_lock(&gf->lock);
	gf->users++;
	filp->private_data = gf;
	nonseekable_open(inode, filp);

	if (gf->users == 1 && !gf->irq_requested && gf->irq > 0) {
		rc = request_threaded_irq(gf->irq, NULL, gf_irq_thread,
					  IRQF_TRIGGER_RISING | IRQF_ONESHOT,
					  "goodix_fp", gf);
		if (rc) {
			dev_err(gf->dev, "request_threaded_irq(%d) failed: %d\n", gf->irq, rc);
			gf->users--;
			mutex_unlock(&gf->lock);
			return rc;
		}
		enable_irq_wake(gf->irq);
		gf->irq_requested = true;
		gf->irq_enabled = true;
	}

	mutex_unlock(&gf->lock);
	return 0;
}

static int gf_release(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf = filp->private_data;

	if (!gf)
		return 0;

	mutex_lock(&gf->lock);
	filp->private_data = NULL;
	if (gf->users > 0)
		gf->users--;
	if (gf->users == 0) {
		if (gf->irq_requested) {
			if (gf->irq_enabled)
				disable_irq(gf->irq);
			disable_irq_wake(gf->irq);
			free_irq(gf->irq, gf);
			gf->irq_requested = false;
			gf->irq_enabled = false;
		}
		gf_power_off(gf);
		gf->device_available = false;
	}
	mutex_unlock(&gf->lock);
	return 0;
}

static ssize_t gf_read(struct file *filp, char __user *buf, size_t count, loff_t *off)
{
	struct fingerprint_message_t *rcv_msg = NULL;

	if (!buf || count != sizeof(*rcv_msg))
		return 0;
	if (wait_fingerprint_event(NULL, 0, &rcv_msg))
		return -ERESTARTSYS;
	if (!rcv_msg)
		return -ENODATA;
	if (copy_to_user(buf, rcv_msg, count))
		return -EFAULT;
	return count;
}

static const struct file_operations gf_fops = {
	.owner = THIS_MODULE,
	.open = gf_open,
	.release = gf_release,
	.read = gf_read,
	.unlocked_ioctl = gf_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static int gf_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct netlink_kernel_cfg nl_cfg = { .input = gf_nl_recv };
	struct gf_dev *gf;
	u32 ldo_cfg[3] = { 3300000, 3300000, 150000 };
	int rc;

	/* Leave the pins and the events to the JIIOV driver */
	if (fp_vendor_is_jiiov(get_fpsensor_type()))
		return -ENODEV;

	gf = devm_kzalloc(dev, sizeof(*gf), GFP_KERNEL);
	if (!gf)
		return -ENOMEM;

	gf->dev = dev;
	mutex_init(&gf->lock);

	gf->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(gf->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(gf->reset_gpio), "failed to get reset-gpios\n");

	gf->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(gf->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(gf->irq_gpio), "failed to get irq-gpios\n");

	gf->irq = gpiod_to_irq(gf->irq_gpio);
	if (gf->irq < 0)
		return dev_err_probe(dev, gf->irq, "gpiod_to_irq failed\n");

	gf->vdd = devm_regulator_get_optional(dev, "ldo");
	if (IS_ERR(gf->vdd)) {
		rc = PTR_ERR(gf->vdd);
		if (rc == -EPROBE_DEFER)
			return rc;
		gf->vdd = NULL;
	}

	if (!of_property_read_u32_array(np, "ldo-config", ldo_cfg, 3)) {
		gf->vdd_max_uv = ldo_cfg[0];
		gf->vdd_min_uv = ldo_cfg[1];
		gf->vdd_load_ua = ldo_cfg[2];
	} else {
		gf->vdd_max_uv = 3300000;
		gf->vdd_min_uv = 3300000;
		gf->vdd_load_ua = 150000;
	}

	of_property_read_u32(np, "notify_tpinfo_flag", &gf->notify_tpinfo_flag);

	gf->input = devm_input_allocate_device(dev);
	if (!gf->input)
		return -ENOMEM;
	gf->input->name = "qwerty";
	input_set_capability(gf->input, EV_KEY, KEY_HOME);
	input_set_capability(gf->input, EV_KEY, KEY_MENU);
	input_set_capability(gf->input, EV_KEY, KEY_BACK);
	input_set_capability(gf->input, EV_KEY, KEY_POWER);
	input_set_capability(gf->input, EV_KEY, KEY_CAMERA);
	rc = input_register_device(gf->input);
	if (rc)
		return dev_err_probe(dev, rc, "failed to register input device\n");

	gf->fp_ws = wakeup_source_register(dev, "fp_wakelock");
	gf->cmd_ws = wakeup_source_register(dev, "gf_cmd_wakelock");

	gf->nl_sk = netlink_kernel_create(&init_net, NETLINK_GOODIX, &nl_cfg);
	if (!gf->nl_sk)
		dev_warn(dev, "netlink_kernel_create(%d) failed\n", NETLINK_GOODIX);

	gf->miscdev.minor = MISC_DYNAMIC_MINOR;
	gf->miscdev.name = "goodix_fp";
	gf->miscdev.mode = 0660;
	gf->miscdev.fops = &gf_fops;
	rc = misc_register(&gf->miscdev);
	if (rc) {
		if (gf->nl_sk)
			netlink_kernel_release(gf->nl_sk);
		wakeup_source_unregister(gf->fp_ws);
		wakeup_source_unregister(gf->cmd_ws);
		return dev_err_probe(dev, rc, "misc_register(/dev/goodix_fp) failed\n");
	}

	g_gf = gf;
	platform_set_drvdata(pdev, gf);

	gf->ofp_nb.notifier_call = gf_ofp_notifier_cb;
	sm8250_ofp_register_client(&gf->ofp_nb);
	opticalfp_irq_handler_register(gf_opticalfp_cb);

	dev_info(dev, "goodix_optical_fp registered /dev/goodix_fp (irq=%d, ldo=%u uV)\n",
		 gf->irq, gf->vdd_max_uv);
	return 0;
}

static void gf_remove(struct platform_device *pdev)
{
	struct gf_dev *gf = platform_get_drvdata(pdev);

	if (!gf)
		return;

	opticalfp_irq_handler_register(NULL);
	sm8250_ofp_unregister_client(&gf->ofp_nb);
	g_gf = NULL;
	misc_deregister(&gf->miscdev);
	if (gf->nl_sk)
		netlink_kernel_release(gf->nl_sk);
	wakeup_source_unregister(gf->fp_ws);
	wakeup_source_unregister(gf->cmd_ws);
}

static const struct of_device_id gf_of_match[] = {
	{ .compatible = "goodix,goodix_fp" },
	{ }
};
MODULE_DEVICE_TABLE(of, gf_of_match);

static struct platform_driver gf_driver = {
	.probe = gf_probe,
	.remove = gf_remove,
	.driver = {
		.name = "goodix_fp",
		.of_match_table = gf_of_match,
	},
};
module_platform_driver(gf_driver);

MODULE_DESCRIPTION("SM8250 Goodix optical fingerprint driver");
MODULE_LICENSE("GPL");
