// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 QCA6390 /dev/btpower compatibility bridge backed by mainline pwrseq-qcom-wcn.
 */

#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pwrseq/consumer.h>
#include <linux/rfkill.h>
#include <linux/sm8250_btpower.h>
#include <linux/uaccess.h>

#define BT_CMD_SLIM_TEST		0xbfac
#define BT_CMD_PWR_CTRL			0xbfad
#define BT_CMD_CHIPSET_VERS		0xbfae
#define BT_CMD_GET_CHIPSET_ID		0xbfaf
#define BT_CMD_CHECK_SW_CTRL		0xbfb0
#define BT_CMD_GETVAL_POWER_SRCS	0xbfb1
#define BT_CMD_SET_IPA_TCS_INFO		0xbfc0

#define MAX_PROP_SIZE			32
#define BT_POWER_SRC_SIZE		32
#define BT_SW_CTRL_GPIO_IDX		1
#define BT_RESET_GPIO_CURR_IDX		14
#define BT_SW_CTRL_GPIO_CURR_IDX	15

struct sm8250_btpower_ctx {
	struct device *dev;
	struct device *slim_dev;
	struct pwrseq_desc *pwrseq;
	struct gpio_desc *swctrl_gpio;
	struct rfkill *rfkill;
	struct class *bt_class;
	struct mutex lock;
	int bt_major;
	int pwr_state;
	bool powered;
	u32 soc_id;
	int src_status[BT_POWER_SRC_SIZE];
};

static struct sm8250_btpower_ctx *g_btpower;
static struct device *g_btpower_slim_dev;

int btpower_register_slimdev(struct device *dev)
{
	if (!dev)
		return -EINVAL;

	g_btpower_slim_dev = dev;
	if (g_btpower)
		g_btpower->slim_dev = dev;
	return 0;
}
EXPORT_SYMBOL_GPL(btpower_register_slimdev);

int btpower_get_chipset_version(void)
{
	return g_btpower ? (int)g_btpower->soc_id : 0;
}
EXPORT_SYMBOL_GPL(btpower_get_chipset_version);

static int sm8250_btpower_apply(struct sm8250_btpower_ctx *ctx, int mode)
{
	int ret = 0;

	if (mode == 1) {
		if (!ctx->powered) {
			ret = pwrseq_power_on(ctx->pwrseq);
			if (ret) {
				dev_err(ctx->dev, "pwrseq_power_on failed: %d\n", ret);
				return ret;
			}
			ctx->powered = true;
		}
		ctx->pwr_state = 1;
	} else if (mode == 0) {
		if (ctx->powered) {
			ret = pwrseq_power_off(ctx->pwrseq);
			if (ret) {
				dev_err(ctx->dev, "pwrseq_power_off failed: %d\n", ret);
				return ret;
			}
			ctx->powered = false;
		}
		ctx->pwr_state = 0;
	} else if (mode == 2) {
		/* Retention: keep shared PMU rails and BT state intact. */
		ctx->pwr_state = 2;
	} else {
		dev_err(ctx->dev, "invalid power mode %d\n", mode);
		return -EINVAL;
	}

	dev_info(ctx->dev, "btpower: mode=%d powered=%d state=%d\n",
		 mode, ctx->powered, ctx->pwr_state);
	return 0;
}

static int sm8250_btpower_rfkill_set_block(void *data, bool blocked)
{
	struct sm8250_btpower_ctx *ctx = data;
	int ret;

	mutex_lock(&ctx->lock);
	ret = sm8250_btpower_apply(ctx, blocked ? 0 : 1);
	mutex_unlock(&ctx->lock);
	return ret;
}

static const struct rfkill_ops sm8250_btpower_rfkill_ops = {
	.set_block = sm8250_btpower_rfkill_set_block,
};

static long sm8250_btpower_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct sm8250_btpower_ctx *ctx = g_btpower;
	char compat[MAX_PROP_SIZE] = "qca,qca6390";
	int ret = 0;
	int mode, val;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	switch (cmd) {
	case BT_CMD_SLIM_TEST:
	case BT_CMD_SET_IPA_TCS_INFO:
		ret = 0;
		break;
	case BT_CMD_PWR_CTRL:
		mode = (int)arg;
		if (ctx->pwr_state != mode)
			ret = sm8250_btpower_apply(ctx, mode);
		break;
	case BT_CMD_CHIPSET_VERS:
		ctx->soc_id = (u32)arg;
		dev_info(ctx->dev, "btpower: soc_id=0x%x\n", ctx->soc_id);
		break;
	case BT_CMD_GET_CHIPSET_ID:
		if (copy_to_user((void __user *)arg, compat, sizeof(compat)))
			ret = -EFAULT;
		break;
	case BT_CMD_CHECK_SW_CTRL:
		if (ctx->swctrl_gpio) {
			val = gpiod_get_value_cansleep(ctx->swctrl_gpio);
			ctx->src_status[BT_SW_CTRL_GPIO_IDX] = val;
			ctx->src_status[BT_SW_CTRL_GPIO_CURR_IDX] = val;
			dev_info(ctx->dev, "btpower: sw_ctrl=%d\n", val);
		} else {
			ctx->src_status[BT_SW_CTRL_GPIO_IDX] = -1;
		}
		break;
	case BT_CMD_GETVAL_POWER_SRCS:
		ctx->src_status[BT_RESET_GPIO_CURR_IDX] = ctx->powered ? 1 : 0;
		if (ctx->swctrl_gpio)
			ctx->src_status[BT_SW_CTRL_GPIO_CURR_IDX] =
				gpiod_get_value_cansleep(ctx->swctrl_gpio);
		if (copy_to_user((void __user *)arg, ctx->src_status,
				 sizeof(ctx->src_status)))
			ret = -EFAULT;
		break;
	default:
		ret = -ENOIOCTLCMD;
		break;
	}
	mutex_unlock(&ctx->lock);
	return ret;
}

static const struct file_operations sm8250_btpower_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = sm8250_btpower_ioctl,
	.compat_ioctl = sm8250_btpower_ioctl,
};

static int sm8250_btpower_probe(struct platform_device *pdev)
{
	struct sm8250_btpower_ctx *ctx;
	struct device *cdev;
	int i, ret;

	ctx = devm_kzalloc(&pdev->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->dev = &pdev->dev;
	mutex_init(&ctx->lock);
	for (i = 0; i < BT_POWER_SRC_SIZE; i++)
		ctx->src_status[i] = -2;

	ctx->pwrseq = devm_pwrseq_get(&pdev->dev, "bluetooth");
	if (IS_ERR(ctx->pwrseq))
		return dev_err_probe(&pdev->dev, PTR_ERR(ctx->pwrseq),
				     "failed to get bluetooth pwrseq\n");

	ctx->swctrl_gpio = devm_gpiod_get_optional(&pdev->dev, "qcom,bt-sw-ctrl", GPIOD_IN);
	if (IS_ERR(ctx->swctrl_gpio)) {
		dev_warn(&pdev->dev, "optional sw_ctrl gpio unavailable: %ld\n",
			 PTR_ERR(ctx->swctrl_gpio));
		ctx->swctrl_gpio = NULL;
	}

	ctx->rfkill = rfkill_alloc("bt_power", &pdev->dev, RFKILL_TYPE_BLUETOOTH,
				   &sm8250_btpower_rfkill_ops, ctx);
	if (!ctx->rfkill)
		return -ENOMEM;
	rfkill_init_sw_state(ctx->rfkill, true);
	ret = rfkill_register(ctx->rfkill);
	if (ret) {
		rfkill_destroy(ctx->rfkill);
		return ret;
	}

	ctx->bt_major = register_chrdev(0, "bt", &sm8250_btpower_fops);
	if (ctx->bt_major < 0) {
		ret = ctx->bt_major;
		goto err_rfkill;
	}

	ctx->bt_class = class_create("bt-dev");
	if (IS_ERR(ctx->bt_class)) {
		ret = PTR_ERR(ctx->bt_class);
		goto err_chrdev;
	}

	cdev = device_create(ctx->bt_class, NULL, MKDEV(ctx->bt_major, 0), NULL, "btpower");
	if (IS_ERR(cdev)) {
		ret = PTR_ERR(cdev);
		goto err_class;
	}

	g_btpower = ctx;
	ctx->slim_dev = g_btpower_slim_dev;
	platform_set_drvdata(pdev, ctx);
	dev_info(&pdev->dev, "sm8250_btpower: registered /dev/btpower\n");
	return 0;

err_class:
	class_destroy(ctx->bt_class);
err_chrdev:
	unregister_chrdev(ctx->bt_major, "bt");
err_rfkill:
	rfkill_unregister(ctx->rfkill);
	rfkill_destroy(ctx->rfkill);
	return ret;
}

static void sm8250_btpower_remove(struct platform_device *pdev)
{
	struct sm8250_btpower_ctx *ctx = platform_get_drvdata(pdev);

	if (!ctx)
		return;
	g_btpower = NULL;
	device_destroy(ctx->bt_class, MKDEV(ctx->bt_major, 0));
	class_destroy(ctx->bt_class);
	unregister_chrdev(ctx->bt_major, "bt");
	rfkill_unregister(ctx->rfkill);
	rfkill_destroy(ctx->rfkill);
	if (ctx->powered)
		pwrseq_power_off(ctx->pwrseq);
}

static const struct of_device_id sm8250_btpower_of_match[] = {
	{ .compatible = "qcom,qca6390-btpower" },
	{ }
};
MODULE_DEVICE_TABLE(of, sm8250_btpower_of_match);

static struct platform_driver sm8250_btpower_driver = {
	.probe = sm8250_btpower_probe,
	.remove = sm8250_btpower_remove,
	.driver = {
		.name = "sm8250-btpower",
		.of_match_table = sm8250_btpower_of_match,
	},
};
module_platform_driver(sm8250_btpower_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("SM8250 QCA6390 /dev/btpower bridge over pwrseq-qcom-wcn");
