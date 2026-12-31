// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS VINTF manifest procfs symlinks for ColorOS / OxygenOS ODM images.
 */
#include <linux/build_bug.h>
#include <linux/ctype.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/oplus_devinfo.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>

/* Qualcomm SMEM / DT /memory ddr_device_type values */
#define OPLUS_DDR_TYPE_LPDDR4	6
#define OPLUS_DDR_TYPE_LPDDR4X	7
#define OPLUS_DDR_TYPE_LPDDR5	8
#define OPLUS_DDR_TYPE_LPDDR5X	9

/* Project data that the bootloader leaves in SMEM */
#define OPLUS_SMEM_PROJECT	135
#define OPLUS_OCDT_VERSION_1_0	1

struct oplus_project_info {
	u32 version;
	/* Board */
	u32 project;
	u32 dtsi;
	u32 audio;
	u32 feature[10];
	/* Boot mode, RF type and PCB */
	u32 boot_mode;
	u32 rf;
	u32 pcb;
	u8 ocp[6];
	u8 operator;
	u8 reserved[15];
	/* Engineering build */
	u32 eng_version;
	u32 confidential;
};
static_assert(sizeof(struct oplus_project_info) == 100);

static struct proc_dir_entry *oplus_version_dir;
static struct oplus_project_info oplus_project;
static bool oplus_cdt_integrity;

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

static int __init oplus_cdt_setup(char *str)
{
	oplus_cdt_integrity = str[0] == '1';
	return 1;
}
__setup("cdt_integrity=", oplus_cdt_setup);

static int oplus_prj_name_show(struct seq_file *s, void *data)
{
	/* Newer projects have hexadecimal numbers */
	seq_printf(s, oplus_project.project > 0x20000 ? "%X" : "%u", oplus_project.project);
	return 0;
}

static int oplus_u32_show(struct seq_file *s, void *data)
{
	seq_printf(s, "%u", *(u32 *)s->private);
	return 0;
}

static int oplus_operator_show(struct seq_file *s, void *data)
{
	seq_printf(s, "%u", oplus_project.operator);
	return 0;
}

static int oplus_cdt_show(struct seq_file *s, void *data)
{
	seq_printf(s, "%d", oplus_cdt_integrity);
	return 0;
}

static int oplus_ocp_show(struct seq_file *s, void *data)
{
	const u8 *ocp = oplus_project.ocp;

	seq_printf(s, "ocp: %d 0x%x %d 0x%x %c %c",
		   ocp[0], ocp[1], ocp[2], ocp[3], ocp[4], ocp[5]);
	return 0;
}

static int oplus_feature_show(struct seq_file *s, void *data)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(oplus_project.feature); i++)
		seq_printf(s, "%s%d", i ? "," : "", oplus_project.feature[i]);
	seq_putc(s, '\n');
	return 0;
}

static int oplus_serial_show(struct seq_file *s, void *data)
{
	static const char key[] = "androidboot.serialno=";
	const char *arg = strstr(saved_command_line, key);
	unsigned int serial = U32_MAX;
	char buf[17] = {};

	if (arg) {
		arg += sizeof(key) - 1;
		strscpy(buf, arg, min(sizeof(buf), strcspn(arg, " ") + 1));
		if (kstrtouint(buf, 16, &serial))
			serial = U32_MAX;
	}

	seq_printf(s, "0x%x", serial);
	return 0;
}

static int __init oplus_project_init(void)
{
	const struct oplus_project_info *info;
	struct proc_dir_entry *dir = oplus_version_dir;
	size_t size;

	if (!dir)
		return 0;

	info = qcom_smem_get(QCOM_SMEM_HOST_ANY, OPLUS_SMEM_PROJECT, &size);
	if (IS_ERR(info)) {
		pr_warn("oplus_manifest: no project data in SMEM (%ld)\n", PTR_ERR(info));
		return 0;
	}
	if (size < sizeof(*info)) {
		pr_warn("oplus_manifest: project data has only %zu bytes\n", size);
		return 0;
	}
	oplus_project = *info;

	proc_create_single("prjName", 0444, dir, oplus_prj_name_show);
	proc_create_single_data("pcbVersion", 0444, dir, oplus_u32_show, &oplus_project.pcb);
	proc_create_single_data("oplusBootmode", 0444, dir, oplus_u32_show,
				&oplus_project.boot_mode);
	/* The field has another meaning in the older format */
	if (oplus_project.version == OPLUS_OCDT_VERSION_1_0) {
		proc_create_single_data("RFType", 0444, dir, oplus_u32_show, &oplus_project.rf);
	} else {
		proc_create_single_data("modemType", 0444, dir, oplus_u32_show,
					&oplus_project.rf);
		proc_create_single("operatorName", 0444, dir, oplus_operator_show);
	}
	proc_create_single("ocp", 0444, dir, oplus_ocp_show);
	proc_create_single("serialID", 0444, dir, oplus_serial_show);
	proc_create_single_data("engVersion", 0444, dir, oplus_u32_show,
				&oplus_project.eng_version);
	proc_create_single_data("isConfidential", 0444, dir, oplus_u32_show,
				&oplus_project.confidential);
	proc_create_single("cdt", 0444, dir, oplus_cdt_show);
	proc_create_single("feature", 0444, dir, oplus_feature_show);

	pr_info("oplus_manifest: project %u, PCB %u, RF %u\n",
		oplus_project.project, oplus_project.pcb, oplus_project.rf);
	return 0;
}
late_initcall(oplus_project_init);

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

	oplus_version_dir = version;

	pr_info("oplus_manifest: project=%u manifest links ready (%s)\n",
		project, mode ? "dsds" : "ssss");
	return 0;

remove_version:
	proc_remove(version);
	return -ENOMEM;
}
arch_initcall(oplus_manifest_init);
