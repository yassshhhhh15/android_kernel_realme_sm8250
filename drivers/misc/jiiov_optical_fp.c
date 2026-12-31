// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * JIIOV optical fingerprint sensor under the display
 *
 * The sensor itself is read by the trusted application. This driver switches its
 * supply and reset line and tells the vendor HAL about touches and the display.
 *
 * Based on the 4.19 vendor driver, Copyright (C) 2020 JIIOV Corporation.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/math.h>
#include <linux/miscdevice.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/sm8250_oplus_ofp.h>
#include <net/netlink.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#define ANC_IOC_MAGIC		'a'
#define ANC_IOC_INIT		_IO(ANC_IOC_MAGIC, 0)
#define ANC_IOC_DEINIT		_IO(ANC_IOC_MAGIC, 1)
#define ANC_IOC_RESET		_IO(ANC_IOC_MAGIC, 2)
#define ANC_IOC_ENABLE_POWER	_IO(ANC_IOC_MAGIC, 7)
#define ANC_IOC_DISABLE_POWER	_IO(ANC_IOC_MAGIC, 8)
#define ANC_IOC_CLEAR_FLAG	_IO(ANC_IOC_MAGIC, 20)

#define NETLINK_ANC		30
#define ANC_HAL_PORT		100
#define ANC_WAKE_MS		500

#define ANC_SUPPLY_UV		3300000
#define ANC_SUPPLY_UA		150000

enum anc_event {
	ANC_EVENT_SCR_OFF = 2,
	ANC_EVENT_SCR_ON = 3,
	ANC_EVENT_TOUCH_DOWN = 4,
	ANC_EVENT_TOUCH_UP = 5,
	ANC_EVENT_UI_READY = 6,
};

struct anc_touch_msg {
	u8 event;
	u8 area_rate;
	u16 x;
	u16 y;
} __packed;

struct anc_data {
	struct device *dev;
	struct miscdevice miscdev;
	struct gpio_desc *reset;
	struct regulator *ldo;
	struct wakeup_source *ws;
	struct notifier_block ofp_nb;
	struct sock *nl_sk;
	struct mutex lock;	/* protects powered and the reset sequence */
	bool powered;
	u8 touch_state;
};

static struct anc_data *anc_dev;

static void anc_send(struct anc_data *anc, const void *msg, size_t len)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	int ret;

	skb = nlmsg_new(len, GFP_KERNEL);
	if (!skb)
		return;

	nlh = nlmsg_put(skb, 0, 0, NETLINK_ANC, len, 0);
	if (!nlh) {
		nlmsg_free(skb);
		return;
	}
	memcpy(nlmsg_data(nlh), msg, len);

	ret = netlink_unicast(anc->nl_sk, skb, ANC_HAL_PORT, MSG_DONTWAIT);
	if (ret < 0)
		dev_dbg(anc->dev, "event %u not delivered: %d\n", *(const u8 *)msg, ret);
}

static void anc_send_event(struct anc_data *anc, u8 event)
{
	anc_send(anc, &event, sizeof(event));
}

/* The HAL checks the connection by having its messages sent back */
static void anc_nl_recv(struct sk_buff *skb)
{
	struct anc_data *anc = READ_ONCE(anc_dev);
	struct nlmsghdr *nlh;
	size_t len;

	if (!anc || skb->len < NLMSG_HDRLEN)
		return;

	nlh = nlmsg_hdr(skb);
	if (nlh->nlmsg_len < NLMSG_HDRLEN || skb->len < nlh->nlmsg_len)
		return;

	len = strnlen(nlmsg_data(nlh), nlmsg_len(nlh));
	if (len)
		anc_send(anc, nlmsg_data(nlh), len);
}

static int anc_touch(struct fp_underscreen_info *info)
{
	struct anc_data *anc = READ_ONCE(anc_dev);
	struct anc_touch_msg msg;

	if (!anc || info->touch_state == READ_ONCE(anc->touch_state))
		return 0;

	WRITE_ONCE(anc->touch_state, info->touch_state);
	__pm_wakeup_event(anc->ws, ANC_WAKE_MS);

	msg.event = info->touch_state ? ANC_EVENT_TOUCH_DOWN : ANC_EVENT_TOUCH_UP;
	msg.area_rate = info->area_rate;
	msg.x = info->x;
	msg.y = info->y;
	anc_send(anc, &msg, sizeof(msg));

	return 0;
}

static int anc_ofp_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct anc_data *anc = container_of(nb, struct anc_data, ofp_nb);

	switch (event) {
	case SM8250_OFP_UI_READY:
		anc_send_event(anc, ANC_EVENT_UI_READY);
		break;
	case SM8250_OFP_SCR_OFF:
		anc_send_event(anc, ANC_EVENT_SCR_OFF);
		break;
	case SM8250_OFP_SCR_ON:
		anc_send_event(anc, ANC_EVENT_SCR_ON);
		break;
	}

	return NOTIFY_OK;
}

static int anc_set_power(struct anc_data *anc, bool on)
{
	int ret = 0;

	mutex_lock(&anc->lock);
	if (anc->powered != on) {
		ret = on ? regulator_enable(anc->ldo) : regulator_disable(anc->ldo);
		if (!ret)
			anc->powered = on;
	}
	mutex_unlock(&anc->lock);

	return ret;
}

static void anc_reset(struct anc_data *anc)
{
	mutex_lock(&anc->lock);
	gpiod_set_value_cansleep(anc->reset, 1);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(anc->reset, 0);
	usleep_range(10000, 11000);
	mutex_unlock(&anc->lock);
}

static long anc_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct anc_data *anc = container_of(filp->private_data, struct anc_data, miscdev);

	switch (cmd) {
	case ANC_IOC_RESET:
		anc_reset(anc);
		return 0;
	case ANC_IOC_ENABLE_POWER:
		return anc_set_power(anc, true);
	case ANC_IOC_DISABLE_POWER:
		return anc_set_power(anc, false);
	case ANC_IOC_CLEAR_FLAG:
		WRITE_ONCE(anc->touch_state, 0);
		return 0;
	case ANC_IOC_INIT:
	case ANC_IOC_DEINIT:
		/* The vendor driver does not support these either */
		return -EINVAL;
	default:
		return _IOC_TYPE(cmd) == ANC_IOC_MAGIC ? -EINVAL : -ENOTTY;
	}
}

static const struct file_operations anc_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = anc_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static int anc_probe(struct platform_device *pdev)
{
	struct netlink_kernel_cfg cfg = { .input = anc_nl_recv };
	struct device *dev = &pdev->dev;
	struct anc_data *anc;
	int ret;

	if (!fp_vendor_is_jiiov(get_fpsensor_type()))
		return -ENODEV;

	anc = devm_kzalloc(dev, sizeof(*anc), GFP_KERNEL);
	if (!anc)
		return -ENOMEM;

	anc->dev = dev;
	mutex_init(&anc->lock);
	platform_set_drvdata(pdev, anc);

	anc->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(anc->reset))
		return dev_err_probe(dev, PTR_ERR(anc->reset), "no reset line\n");

	anc->ldo = devm_regulator_get(dev, "ldo");
	if (IS_ERR(anc->ldo))
		return dev_err_probe(dev, PTR_ERR(anc->ldo), "no supply\n");

	/* The regulator has steps of 8 mV */
	ret = regulator_set_voltage(anc->ldo, rounddown(ANC_SUPPLY_UV, 8000),
				    roundup(ANC_SUPPLY_UV, 8000));
	if (ret)
		dev_warn(dev, "failed to set the supply voltage: %d\n", ret);
	ret = regulator_set_load(anc->ldo, ANC_SUPPLY_UA);
	if (ret < 0)
		dev_warn(dev, "failed to set the supply load: %d\n", ret);

	ret = anc_set_power(anc, true);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable the supply\n");

	anc->ws = wakeup_source_register(dev, "anc_fp_wakelock");
	if (!anc->ws) {
		ret = -ENOMEM;
		goto err_power;
	}

	anc->nl_sk = netlink_kernel_create(&init_net, NETLINK_ANC, &cfg);
	if (!anc->nl_sk) {
		ret = -ENOMEM;
		goto err_ws;
	}

	anc->miscdev.minor = MISC_DYNAMIC_MINOR;
	anc->miscdev.name = "jiiov_fp";
	anc->miscdev.fops = &anc_fops;
	anc->miscdev.parent = dev;
	ret = misc_register(&anc->miscdev);
	if (ret)
		goto err_netlink;

	WRITE_ONCE(anc_dev, anc);
	anc->ofp_nb.notifier_call = anc_ofp_notify;
	sm8250_ofp_register_client(&anc->ofp_nb);
	opticalfp_irq_handler_register(anc_touch);

	return 0;

err_netlink:
	netlink_kernel_release(anc->nl_sk);
err_ws:
	wakeup_source_unregister(anc->ws);
err_power:
	anc_set_power(anc, false);
	return ret;
}

static const struct of_device_id anc_of_match[] = {
	{ .compatible = "jiiov,fingerprint" },
	{ }
};

static struct platform_driver anc_driver = {
	.probe = anc_probe,
	.driver = {
		.name = "jiiov_fp",
		.of_match_table = anc_of_match,
		/* The touch and display drivers keep calling in */
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(anc_driver);
