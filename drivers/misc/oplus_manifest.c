// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS VINTF manifest procfs symlinks for ColorOS / OxygenOS ODM images.
 */
#include <linux/ctype.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/string.h>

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
