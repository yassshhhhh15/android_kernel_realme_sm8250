// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS VINTF manifest procfs symlinks for ColorOS / OxygenOS ODM images.
 */
#include <linux/ctype.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/oplus_devinfo.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>

/* Qualcomm SMEM / DT /memory ddr_device_type values */
#define OPLUS_DDR_TYPE_LPDDR4	6
#define OPLUS_DDR_TYPE_LPDDR4X	7
#define OPLUS_DDR_TYPE_LPDDR5	8
#define OPLUS_DDR_TYPE_LPDDR5X	9

static DEFINE_MUTEX(oplus_devinfo_lock);
static struct proc_dir_entry *oplus_devinfo_dir;
static const char *oplus_ddr_type_str = "unknown";

struct proc_dir_entry *oplus_devinfo_get_dir(void)
{
	mutex_lock(&oplus_devinfo_lock);
	if (!oplus_devinfo_dir)
		oplus_devinfo_dir = proc_mkdir("devinfo", NULL);
	mutex_unlock(&oplus_devinfo_lock);
	return oplus_devinfo_dir;
}
EXPORT_SYMBOL_GPL(oplus_devinfo_get_dir);

static int __init oplus_read_ddr_type(u32 *ddr_type)
{
	struct device_node *mem;

	mem = of_find_node_by_path("/memory");
	if (mem) {
		int ret = of_property_read_u32(mem, "ddr_device_type", ddr_type);

		of_node_put(mem);
		if (!ret)
			return 0;
	}

	for_each_node_by_type(mem, "memory") {
		if (!of_property_read_u32(mem, "ddr_device_type", ddr_type)) {
			of_node_put(mem);
			return 0;
		}
	}

	return -ENOENT;
}

static int oplus_devinfo_ddr_type_show(struct seq_file *s, void *data)
{
	seq_printf(s, "Device version:\t\t%s\n", oplus_ddr_type_str);
	return 0;
}

static void __init oplus_devinfo_init_ddr_type(void)
{
	struct proc_dir_entry *dir;
	u32 ddr_type = 0;
	int ret;

	ret = oplus_read_ddr_type(&ddr_type);
	if (!ret) {
		if (ddr_type == OPLUS_DDR_TYPE_LPDDR5 ||
		    ddr_type == OPLUS_DDR_TYPE_LPDDR5X)
			oplus_ddr_type_str = "DDR5";
		else if (ddr_type == OPLUS_DDR_TYPE_LPDDR4 ||
			 ddr_type == OPLUS_DDR_TYPE_LPDDR4X)
			oplus_ddr_type_str = "DDR4";
		else
			pr_warn("oplus_devinfo: unrecognized ddr_device_type=%#x\n",
				ddr_type);
	} else {
		pr_warn("oplus_devinfo: ddr_device_type absent in DT (%d)\n",
			ret);
	}

	dir = oplus_devinfo_get_dir();
	if (!dir || !proc_create_single("ddr_type", 0444, dir,
					oplus_devinfo_ddr_type_show)) {
		pr_err("oplus_devinfo: failed to create /proc/devinfo/ddr_type\n");
		return;
	}

	pr_info("oplus_devinfo: /proc/devinfo/ddr_type=%s (dt=%#x)\n",
		oplus_ddr_type_str, ddr_type);
}

static int __init oplus_parse_sim_mode(void)
{
	static const char key[] = "simcardnum.doublesim=";
	struct device_node *chosen;
	const char *args, *word;
	int ret, mode = -EINVAL;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return -ENOENT;
	ret = of_property_read_string(chosen, "bootargs", &args);
	if (ret)
		goto out;
	for (word = args; (word = strstr(word, key)); word += sizeof(key) - 1) {
		char value = word[sizeof(key) - 1];

		if (word != args && !isspace(word[-1]))
			continue;
		if (mode >= 0 || (value != '0' && value != '1') ||
		    (word[sizeof(key)] && !isspace(word[sizeof(key)]))) {
			mode = -EINVAL;
			break;
		}
		mode = value - '0';
	}
	ret = mode;
out:
	of_node_put(chosen);
	return ret;
}

static int __init oplus_manifest_init(void)
{
	static const char * const manifest[] = {
		"/vendor/odm/etc/vintf/manifest_ssss.xml",
		"/vendor/odm/etc/vintf/manifest_dsds.xml",
	};
	static const char * const telephony[] = {
		"/vendor/odm/etc/vintf/telephony_manifest_ssss.xml",
		"/vendor/odm/etc/vintf/telephony_manifest_dsds.xml",
	};
	struct proc_dir_entry *version, *network;
	u32 project;
	int mode;

	if (of_property_read_u32(of_root, "oplus,dtsi_no", &project))
		return 0;

	oplus_devinfo_init_ddr_type();

	mode = oplus_parse_sim_mode();
	if (mode < 0) {
		pr_warn("oplus_manifest: simcardnum.doublesim absent (%d), defaulting to dsds\n",
			mode);
		mode = 1;
	}

	version = proc_mkdir("oplusVersion", NULL);
	if (!version)
		return -ENOMEM;
	if (!proc_symlink("manifest", version, manifest[mode]) ||
	    !proc_symlink("telephony_manifest", version, telephony[mode]))
		goto remove_version;

	network = proc_mkdir("oplusManifest", NULL);
	if (!network)
		goto remove_version;
	if (!proc_symlink("network_manifest", network, telephony[mode])) {
		proc_remove(network);
		goto remove_version;
	}

	pr_info("oplus_manifest: project=%u manifest links ready (%s)\n",
		project, mode ? "dsds" : "ssss");
	return 0;

remove_version:
	proc_remove(version);
	return -ENOMEM;
}
arch_initcall(oplus_manifest_init);
