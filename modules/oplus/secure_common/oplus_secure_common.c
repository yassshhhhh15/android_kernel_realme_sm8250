// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS read-only secure state observability module for SM8250 Linux 6.18.
 *
 * Copyright (C) 2020-2025 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_secure_common: " fmt

#include <linux/ctype.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/string.h>
#include <linux/fs.h>

#include "oplus_secure_common.h"

#define SEC_REG_NODE			"oplus,sec_reg_num"
#define SEC_ENABLE_ANTIROLLBACK_REG	"oplus,sec_en_anti_reg"
#define SEC_OVERRIDE_1_REG		"oplus,sec_override1_reg"
#define OVERRIDE_1_ENABLED_VALUE	"oplus,override1_en_value"
#define CRYPTOKEY_UNSUPPORT_STATUS	"oplus,cryptokey_unsupport_status"
#define SECUREBOOT_COMPATIBLE_NODE	"oplus,secureboot_compatible"

#define OPLUS_SECURE_COMMON_DIR_NAME	"oplus_secure_common"
#define SEC_VALUE_INVALID		(-1)
#define SHACMDLINELEN			65

static struct proc_dir_entry *oplus_secure_common_dir;

#ifdef QCOM_PLATFORM
static int g_rpmb_enabled = SEC_VALUE_INVALID;
static int g_secure_type = SEC_VALUE_INVALID;
#endif
static char g_avbsha256value[SHACMDLINELEN];

static void secure_common_parse_dts(struct secure_data *secure_data)
{
	struct device *dev = secure_data->dev;
	struct device_node *np = dev->of_node;

	if (!np)
		return;

	if (of_property_read_u32(np, SEC_REG_NODE, &secure_data->sec_reg_num))
		dev_dbg(dev, "%s not present in DT\n", SEC_REG_NODE);

	if (of_property_read_u32(np, SEC_ENABLE_ANTIROLLBACK_REG,
				 &secure_data->sec_en_anti_reg))
		dev_dbg(dev, "%s not present in DT\n", SEC_ENABLE_ANTIROLLBACK_REG);

	if (of_property_read_u32(np, SEC_OVERRIDE_1_REG,
				 &secure_data->sec_override1_reg))
		dev_dbg(dev, "%s not present in DT\n", SEC_OVERRIDE_1_REG);

	if (of_property_read_u32(np, OVERRIDE_1_ENABLED_VALUE,
				 &secure_data->override1_en_value))
		dev_dbg(dev, "%s not present in DT\n", OVERRIDE_1_ENABLED_VALUE);

	if (of_property_read_u32(np, CRYPTOKEY_UNSUPPORT_STATUS,
				 &secure_data->cryptokey_unsupport))
		dev_dbg(dev, "%s not present in DT, defaulting to 0\n",
			CRYPTOKEY_UNSUPPORT_STATUS);

	if (of_property_read_u32(np, SECUREBOOT_COMPATIBLE_NODE,
				 &secure_data->secureboot_compatible))
		dev_dbg(dev, "%s not present in DT, defaulting to 0\n",
			SECUREBOOT_COMPATIBLE_NODE);

	dev_info(dev, "sec_reg=0x%x anti_reg=0x%x override1_reg=0x%x compat=%u\n",
		 secure_data->sec_reg_num, secure_data->sec_en_anti_reg,
		 secure_data->sec_override1_reg, secure_data->secureboot_compatible);
}

static size_t copy_cmdline_token(const char *bootargs, const char *key,
				 char *out, size_t out_size)
{
	const char *pos, *val;
	size_t i = 0;

	if (!bootargs || !key || !out || out_size < 2)
		return 0;

	pos = strstr(bootargs, key);
	if (!pos)
		return 0;

	val = pos + strlen(key);
	while (i < out_size - 1 && val[i] != '\0' && !isspace((unsigned char)val[i])) {
		out[i] = val[i];
		i++;
	}
	out[i] = '\0';
	return i;
}

#ifdef QCOM_PLATFORM
static void parse_rpmb_enable_from_cmdline(const char *bootargs)
{
	char tok[8];
	int val;

	if (!copy_cmdline_token(bootargs, "oplusboot.rpmb_enabled=", tok, sizeof(tok))) {
		pr_debug("oplusboot.rpmb_enabled not present in bootargs\n");
		return;
	}

	if (!kstrtoint(tok, 10, &val) && (val == 0 || val == 1))
		g_rpmb_enabled = val;
}

static void parse_secure_type_from_cmdline(const char *bootargs)
{
	char tok[16];
	int secure_type = SEC_VALUE_INVALID;

	if (!copy_cmdline_token(bootargs, "oplusboot.secure_type=", tok, sizeof(tok))) {
		pr_debug("oplusboot.secure_type not present in bootargs\n");
		return;
	}

	if (!kstrtoint(tok, 10, &secure_type) &&
	    secure_type >= SECURE_BOOT_OFF &&
	    secure_type <= SECURE_BOOT_UNKNOWN)
		g_secure_type = secure_type;
}

static void oplus_secure_parse_cmdline(void)
{
	struct device_node *of_chosen;
	const char *bootargs;

	of_chosen = of_find_node_by_path("/chosen");
	if (!of_chosen) {
		pr_debug("failed to find /chosen node\n");
		return;
	}

	bootargs = of_get_property(of_chosen, "bootargs", NULL);
	if (bootargs) {
		parse_rpmb_enable_from_cmdline(bootargs);
		parse_secure_type_from_cmdline(bootargs);
	} else {
		pr_debug("failed to read /chosen/bootargs\n");
	}

	of_node_put(of_chosen);
}
#endif /* QCOM_PLATFORM */

static int parse_avbsha256_from_cmdline(char *avbcmdline, size_t cnt)
{
	struct device_node *of_chosen;
	const char *bootargs;
	const char *cmdlinestr;
	const char *val;
	size_t i = 0;

	if (!avbcmdline || cnt < 2)
		return SEC_VALUE_INVALID;

	of_chosen = of_find_node_by_path("/chosen");
	if (!of_chosen)
		return SEC_VALUE_INVALID;

	bootargs = of_get_property(of_chosen, "bootargs", NULL);
	if (!bootargs) {
		of_node_put(of_chosen);
		return SEC_VALUE_INVALID;
	}

	cmdlinestr = strstr(bootargs, "oplus.avbkeysha256=");
	if (!cmdlinestr) {
		of_node_put(of_chosen);
		return SEC_VALUE_INVALID;
	}

	val = cmdlinestr + strlen("oplus.avbkeysha256=");
	while (i < cnt - 1 && val[i] != '\0' && !isspace((unsigned char)val[i])) {
		avbcmdline[i] = val[i];
		i++;
	}
	avbcmdline[i] = '\0';

	of_node_put(of_chosen);
	return i > 0 ? 0 : SEC_VALUE_INVALID;
}

static enum secure_type get_secure_type(struct secure_data *data)
{
	void __iomem *oem_config_base;
	u32 secure_oem_config1 = 0;
	u32 secure_oem_config2 = 0;

#ifdef QCOM_PLATFORM
	if (g_secure_type != SEC_VALUE_INVALID)
		return (enum secure_type)g_secure_type;
#endif

	if (!data || !data->sec_reg_num || !data->sec_en_anti_reg)
		return SECURE_BOOT_UNKNOWN;

	oem_config_base = ioremap(data->sec_reg_num, sizeof(u32));
	if (!oem_config_base) {
		dev_err(data->dev, "ioremap failed for sec_reg_num 0x%x\n",
			data->sec_reg_num);
		return SECURE_BOOT_UNKNOWN;
	}
	secure_oem_config1 = readl(oem_config_base);
	iounmap(oem_config_base);

	oem_config_base = ioremap(data->sec_en_anti_reg, sizeof(u32));
	if (!oem_config_base) {
		dev_err(data->dev, "ioremap failed for sec_en_anti_reg 0x%x\n",
			data->sec_en_anti_reg);
		return SECURE_BOOT_UNKNOWN;
	}
	secure_oem_config2 = readl(oem_config_base);
	iounmap(oem_config_base);

	dev_dbg(data->dev, "cfg1=0x%x cfg2=0x%x compat=%u\n",
		secure_oem_config1, secure_oem_config2, data->secureboot_compatible);

	if (secure_oem_config1 == 0)
		return SECURE_BOOT_OFF;

	if (data->secureboot_compatible) {
		if (secure_oem_config2 == 0)
			return SECURE_BOOT_ON_STAGE_1;
		return SECURE_BOOT_ON_STAGE_2;
	}

	if (((secure_oem_config2 >> 16) & 0x3) == 0x1)
		return SECURE_BOOT_ON_STAGE_1;

	return SECURE_BOOT_ON_STAGE_2;
}

static ssize_t secure_type_read(struct file *file, char __user *buf,
				size_t count, loff_t *off)
{
	struct secure_data *data = pde_data(file_inode(file));
	char page[16];
	int len;

	len = scnprintf(page, sizeof(page), "%d", (int)get_secure_type(data));
	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops secure_type_proc_ops = {
	.proc_read = secure_type_read,
};

static ssize_t secure_sn_bound_read(struct file *file, char __user *buf,
				    size_t count, loff_t *off)
{
	struct secure_data *data = pde_data(file_inode(file));
	enum secure_device_sn_bound_state state = SECURE_DEVICE_SN_BOUND_UNKNOWN;
	char page[16];
	int len;

	if (data && data->sec_override1_reg == 0x7860C4) {
		void __iomem *oem_config_base;
		u32 override1_cfg = 0;

		oem_config_base = ioremap(data->sec_override1_reg, sizeof(u32));
		if (oem_config_base) {
			override1_cfg = readl(oem_config_base);
			iounmap(oem_config_base);

			if (get_secure_type(data) == SECURE_BOOT_ON_STAGE_2 &&
			    override1_cfg != data->override1_en_value)
				state = SECURE_DEVICE_SN_BOUND_OFF;
			else
				state = SECURE_DEVICE_SN_BOUND_ON;
		}
	} else if (get_secure_type(data) == SECURE_BOOT_ON_STAGE_2) {
		state = SECURE_DEVICE_SN_BOUND_OFF;
	}

	len = scnprintf(page, sizeof(page), "%d", (int)state);
	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops secure_sn_bound_proc_ops = {
	.proc_read = secure_sn_bound_read,
};

static ssize_t cryptokey_unsupport_read(struct file *file, char __user *buf,
					size_t count, loff_t *off)
{
	struct secure_data *data = pde_data(file_inode(file));
	u32 unsupport = data ? data->cryptokey_unsupport : 0;
	char page[16];
	int len;

	len = scnprintf(page, sizeof(page), "%u", unsupport);
	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops cryptokey_unsupport_proc_ops = {
	.proc_read = cryptokey_unsupport_read,
};

#ifdef QCOM_PLATFORM
static ssize_t rpmb_enable_status_read(struct file *file, char __user *buf,
				       size_t count, loff_t *off)
{
	char page[16];
	int len;

	len = scnprintf(page, sizeof(page), "%d", g_rpmb_enabled);
	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops rpmb_enable_status_proc_ops = {
	.proc_read = rpmb_enable_status_read,
};
#endif /* QCOM_PLATFORM */

static ssize_t avb_key_sha256_read(struct file *file, char __user *buf,
				   size_t count, loff_t *off)
{
	char page[SHACMDLINELEN];
	int len;

	len = scnprintf(page, sizeof(page), "%s", g_avbsha256value);
	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops avb_key_sha256_proc_ops = {
	.proc_read = avb_key_sha256_read,
};

static int secure_register_proc_fs(struct secure_data *secure_data)
{
	struct proc_dir_entry *pentry;

	oplus_secure_common_dir = proc_mkdir(OPLUS_SECURE_COMMON_DIR_NAME, NULL);
	if (!oplus_secure_common_dir)
		return -ENOMEM;

	pentry = proc_create_data("secureType", 0444, oplus_secure_common_dir,
				  &secure_type_proc_ops, secure_data);
	if (!pentry)
		return -ENOMEM;

	pentry = proc_create_data("secureSNBound", 0444, oplus_secure_common_dir,
				  &secure_sn_bound_proc_ops, secure_data);
	if (!pentry)
		return -ENOMEM;

	pentry = proc_create_data("CryptoKeyUnsupport", 0444,
				  oplus_secure_common_dir,
				  &cryptokey_unsupport_proc_ops, secure_data);
	if (!pentry)
		return -ENOMEM;

#ifdef QCOM_PLATFORM
	if (g_rpmb_enabled != SEC_VALUE_INVALID) {
		pentry = proc_create_data("rpmbEnableStatus", 0444,
					  oplus_secure_common_dir,
					  &rpmb_enable_status_proc_ops,
					  secure_data);
		if (!pentry)
			return -ENOMEM;
	}
#endif

	memset(g_avbsha256value, 0, sizeof(g_avbsha256value));
	if (parse_avbsha256_from_cmdline(g_avbsha256value,
					 sizeof(g_avbsha256value)) == 0) {
		pentry = proc_create_data("avbKeySha256", 0444,
					  oplus_secure_common_dir,
					  &avb_key_sha256_proc_ops,
					  secure_data);
		if (!pentry)
			return -ENOMEM;
	}

	return 0;
}

static int oplus_secure_common_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct secure_data *secure_data;
	int ret;

	secure_data = devm_kzalloc(dev, sizeof(*secure_data), GFP_KERNEL);
	if (!secure_data)
		return -ENOMEM;

	secure_data->dev = dev;
	platform_set_drvdata(pdev, secure_data);

#ifdef QCOM_PLATFORM
	oplus_secure_parse_cmdline();
#endif
	secure_common_parse_dts(secure_data);

	ret = secure_register_proc_fs(secure_data);
	if (ret) {
		if (oplus_secure_common_dir) {
			remove_proc_subtree(OPLUS_SECURE_COMMON_DIR_NAME, NULL);
			oplus_secure_common_dir = NULL;
		}
		dev_err(dev, "probe failed: %d\n", ret);
		return ret;
	}

	dev_info(dev, "oplus_secure_common probed\n");
	return 0;
}

static void oplus_secure_common_remove(struct platform_device *pdev)
{
	if (oplus_secure_common_dir) {
		remove_proc_subtree(OPLUS_SECURE_COMMON_DIR_NAME, NULL);
		oplus_secure_common_dir = NULL;
	}
}

static const struct of_device_id oplus_secure_common_match_table[] = {
	{ .compatible = "oplus,secure_common" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_secure_common_match_table);

static struct platform_driver oplus_secure_common_driver = {
	.probe = oplus_secure_common_probe,
	.remove = oplus_secure_common_remove,
	.driver = {
		.name = "oplus_secure_common",
		.of_match_table = oplus_secure_common_match_table,
	},
};

module_platform_driver(oplus_secure_common_driver);

MODULE_DESCRIPTION("OPLUS read-only secure state observability driver");
MODULE_LICENSE("GPL");
