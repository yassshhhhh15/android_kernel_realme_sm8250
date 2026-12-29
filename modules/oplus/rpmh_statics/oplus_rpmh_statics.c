// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS RPMh sleep statistics sysfs exporter.
 *
 * Read-only companion to built-in drivers/soc/qcom/qcom_stats.c.
 * Looks up the RPM/RPMh stats node from Device Tree, bounds-checks its
 * aperture, and creates a read-only ioremap without registering a competing
 * platform_driver or calling request_mem_region().
 *
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_rpmh_statics: " fmt

#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include <clocksource/arm_arch_timer.h>

#define RPM_DYNAMIC_ADDR		0x14
#define RPM_DYNAMIC_ADDR_MASK		0xFFFF

#define MSM_ARCH_TIMER_FREQ		19200000ULL
#define TICKS_PER_MSEC			(MSM_ARCH_TIMER_FREQ / MSEC_PER_SEC)

struct appended_stats {
	u32 client_votes;
	u32 reserved[3];
};

struct sleep_stats {
	u32 stat_type;
	u32 count;
	u64 last_entered_at;
	u64 last_exited_at;
	u64 accumulated;
};

struct subsystem_data {
	const char *name;
	u32 smem_item;
	u32 pid;
	bool enabled;
};

struct stats_config {
	size_t stats_offset;
	size_t ddr_stats_offset;
	size_t num_records;
	bool appended_stats_avail;
	bool dynamic_offset;
	bool subsystem_stats_in_smem;
};

struct oplus_rpmh_stats_ctx {
	void __iomem *base;
	resource_size_t map_size;
	const struct stats_config *config;
};

static struct oplus_rpmh_stats_ctx *stats_ctx;
static struct kobject *soc_sleep_kobj;
static struct kobject *master_stats_kobj;
static struct kobj_attribute ka_stat_oplus;
static struct kobj_attribute ka_master_oplus;

/* Subsystem SMEM table matching drivers/soc/qcom/qcom_stats.c */
static struct subsystem_data subsystems[] = {
	{ "modem", 605, 1 },
	{ "wpss", 605, 13 },
	{ "adsp", 606, 2 },
	{ "cdsp", 607, 5 },
	{ "cdsp1", 607, 12 },
	{ "gpdsp0", 607, 17 },
	{ "gpdsp1", 607, 18 },
	{ "slpi", 608, 3 },
	{ "gpu", 609, 0 },
	{ "display", 610, 0 },
	{ "adsp_island", 613, 2 },
	{ "slpi_island", 613, 3 },
	{ "apss", 631, QCOM_SMEM_HOST_ANY },
};

/* Stats configs matching drivers/soc/qcom/qcom_stats.c */
static const struct stats_config rpm_data = {
	.stats_offset = 0,
	.num_records = 2,
	.appended_stats_avail = true,
	.dynamic_offset = true,
	.subsystem_stats_in_smem = false,
};

static const struct stats_config rpm_data_dba0 = {
	.stats_offset = 0xdba0,
	.num_records = 2,
	.appended_stats_avail = true,
	.dynamic_offset = false,
	.subsystem_stats_in_smem = false,
};

static const struct stats_config rpmh_data_sdm845 = {
	.stats_offset = 0x48,
	.num_records = 2,
	.appended_stats_avail = false,
	.dynamic_offset = false,
	.subsystem_stats_in_smem = true,
};

static const struct stats_config rpmh_data = {
	.stats_offset = 0x48,
	.ddr_stats_offset = 0xb8,
	.num_records = 3,
	.appended_stats_avail = false,
	.dynamic_offset = false,
	.subsystem_stats_in_smem = true,
};

static const struct of_device_id oplus_rpmh_stats_table[] = {
	{ .compatible = "qcom,apq8084-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,msm8226-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,msm8916-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,msm8974-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,rpm-stats", .data = &rpm_data },
	{ .compatible = "qcom,rpmh-stats", .data = &rpmh_data },
	{ .compatible = "qcom,sdm845-rpmh-stats", .data = &rpmh_data_sdm845 },
	{ }
};

static inline u64 oplus_ticks_to_msec(u64 counter)
{
	return div64_u64(counter, TICKS_PER_MSEC);
}

/*
 * Decode sleep mode name from sleep_stats.stat_type (matching qcom_stats).
 * Map RPMh aosd/cxsd to vlow/vmin aliases expected by OPLUS HALs.
 */
static void oplus_sleep_stat_name_from_type(u32 type, char *name, size_t len)
{
	char raw[sizeof(u32) + 1] = { };
	size_t j;

	for (j = 0; j < sizeof(u32); j++) {
		raw[j] = type & 0xff;
		type >>= 8;
	}
	strim(raw);

	if (!strncmp(raw, "aosd", 4))
		strscpy(name, "vlow", len);
	else if (!strncmp(raw, "cxsd", 4))
		strscpy(name, "vmin", len);
	else
		strscpy(name, raw, len);
}

static u64 oplus_calc_accumulated_ms(const struct sleep_stats *stat)
{
	u64 accumulated = stat->accumulated;

	if (stat->last_entered_at > stat->last_exited_at)
		accumulated += arch_timer_read_counter() - stat->last_entered_at;

	return oplus_ticks_to_msec(accumulated);
}

static ssize_t oplus_rpmh_master_stats_show(struct kobject *kobj,
					    struct kobj_attribute *attr,
					    char *buf)
{
	ssize_t length = 0;
	size_t i;

	if (!stats_ctx || !stats_ctx->config ||
	    !stats_ctx->config->subsystem_stats_in_smem ||
	    !qcom_smem_is_available())
		return 0;

	for (i = 0; i < ARRAY_SIZE(subsystems); i++) {
		struct sleep_stats *stat;
		u64 duration_ms;

		if (!subsystems[i].enabled)
			continue;
		if (!qcom_smem_item_is_valid(subsystems[i].smem_item))
			continue;

		/* Items are allocated lazily, so look up each time. */
		stat = qcom_smem_get(subsystems[i].pid, subsystems[i].smem_item,
				     NULL);
		if (IS_ERR(stat))
			continue;

		duration_ms = oplus_calc_accumulated_ms(stat);
		length += sysfs_emit_at(buf, length, "%s:%x:%llx\n",
					subsystems[i].name, stat->count,
					duration_ms);
	}

	return length;
}

static ssize_t oplus_rpmh_stats_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	const struct stats_config *config;
	size_t stats_offset, stride, i;
	ssize_t length = 0;

	if (!stats_ctx || !stats_ctx->config || !stats_ctx->base)
		return 0;

	config = stats_ctx->config;
	stats_offset = config->stats_offset;
	stride = sizeof(struct sleep_stats);
	if (config->appended_stats_avail)
		stride += sizeof(struct appended_stats);

	if (config->dynamic_offset) {
		if (RPM_DYNAMIC_ADDR + sizeof(u32) > stats_ctx->map_size)
			return 0;
		stats_offset = readl_relaxed(stats_ctx->base + RPM_DYNAMIC_ADDR);
		stats_offset &= RPM_DYNAMIC_ADDR_MASK;
	}

	for (i = 0; i < config->num_records; i++) {
		size_t off = stats_offset + (i * stride);
		char name[sizeof(u32) + 1];
		struct sleep_stats stat;
		u64 duration_ms;

		if (off + sizeof(stat) > stats_ctx->map_size)
			break;

		memcpy_fromio(&stat, stats_ctx->base + off, sizeof(stat));
		duration_ms = oplus_calc_accumulated_ms(&stat);
		oplus_sleep_stat_name_from_type(stat.stat_type, name,
						sizeof(name));
		if (!name[0])
			continue;

		length += sysfs_emit_at(buf, length, "%s:%x:%llx\n",
					name, stat.count, duration_ms);
	}

	return length;
}

static void oplus_init_subsystems_from_dt(struct device_node *np)
{
	int n_subsystems, i;
	size_t j;

	n_subsystems = of_property_count_strings(np, "ss-name");
	if (n_subsystems <= 0) {
		/*
		 * Platforms without an explicit ss-name list probe all known
		 * subsystem SMEM items dynamically, matching qcom_stats.
		 */
		for (j = 0; j < ARRAY_SIZE(subsystems); j++)
			subsystems[j].enabled = true;
		return;
	}

	for (i = 0; i < n_subsystems; i++) {
		const char *name;

		if (of_property_read_string_index(np, "ss-name", i, &name))
			continue;
		for (j = 0; j < ARRAY_SIZE(subsystems); j++) {
			if (!strcmp(subsystems[j].name, name)) {
				subsystems[j].enabled = true;
				break;
			}
		}
	}
}

static int __init oplus_rpmh_statics_init(void)
{
	const struct of_device_id *match;
	const struct stats_config *config;
	struct device_node *np;
	resource_size_t min_size, map_size;
	struct resource res;
	size_t stride;
	int ret;

	np = of_find_matching_node_and_match(NULL, oplus_rpmh_stats_table,
					     &match);
	if (!np) {
		pr_err("no matching rpm/rpmh stats node found\n");
		return -ENODEV;
	}

	if (!of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}

	config = match->data;
	if (!config) {
		of_node_put(np);
		return -ENODEV;
	}

	ret = of_address_to_resource(np, 0, &res);
	if (ret) {
		pr_err("failed to resolve stats register resource: %d\n", ret);
		of_node_put(np);
		return ret;
	}

	map_size = resource_size(&res);
	stride = sizeof(struct sleep_stats);
	if (config->appended_stats_avail)
		stride += sizeof(struct appended_stats);

	if (config->dynamic_offset)
		min_size = RPM_DYNAMIC_ADDR + sizeof(u32);
	else
		min_size = config->stats_offset + (config->num_records * stride);

	if (map_size < min_size) {
		pr_err("stats resource too small (%pa < %pa)\n",
		       &map_size, &min_size);
		of_node_put(np);
		return -EINVAL;
	}

	oplus_init_subsystems_from_dt(np);
	of_node_put(np);

	stats_ctx = kzalloc(sizeof(*stats_ctx), GFP_KERNEL);
	if (!stats_ctx)
		return -ENOMEM;

	/*
	 * Built-in qcom_stats owns the platform_device and its memory region
	 * reservation. Create a read-only mapping here without calling
	 * request_mem_region() or registering a competing platform_driver.
	 */
	stats_ctx->base = ioremap(res.start, map_size);
	if (!stats_ctx->base) {
		pr_err("failed to ioremap %pa size %pa\n",
		       &res.start, &map_size);
		ret = -ENOMEM;
		goto err_free_ctx;
	}
	stats_ctx->map_size = map_size;
	stats_ctx->config = config;

	soc_sleep_kobj = kobject_create_and_add("soc_sleep",
						&THIS_MODULE->mkobj.kobj);
	if (!soc_sleep_kobj) {
		ret = -ENOMEM;
		goto err_iounmap;
	}

	sysfs_attr_init(&ka_stat_oplus.attr);
	ka_stat_oplus.attr.name = "oplus_rpmh_stats";
	ka_stat_oplus.attr.mode = 0444;
	ka_stat_oplus.show = oplus_rpmh_stats_show;

	ret = sysfs_create_file(soc_sleep_kobj, &ka_stat_oplus.attr);
	if (ret)
		goto err_put_soc_kobj;

	master_stats_kobj = kobject_create_and_add("rpmh_stats",
						   &THIS_MODULE->mkobj.kobj);
	if (!master_stats_kobj) {
		ret = -ENOMEM;
		goto err_rm_stat_file;
	}

	sysfs_attr_init(&ka_master_oplus.attr);
	ka_master_oplus.attr.name = "oplus_rpmh_master_stats";
	ka_master_oplus.attr.mode = 0444;
	ka_master_oplus.show = oplus_rpmh_master_stats_show;

	ret = sysfs_create_file(master_stats_kobj, &ka_master_oplus.attr);
	if (ret)
		goto err_put_master_kobj;

	pr_info("initialized read-only stats @ %pa (size %pa)\n",
		&res.start, &map_size);
	return 0;

err_put_master_kobj:
	kobject_put(master_stats_kobj);
	master_stats_kobj = NULL;
err_rm_stat_file:
	sysfs_remove_file(soc_sleep_kobj, &ka_stat_oplus.attr);
err_put_soc_kobj:
	kobject_put(soc_sleep_kobj);
	soc_sleep_kobj = NULL;
err_iounmap:
	iounmap(stats_ctx->base);
err_free_ctx:
	kfree(stats_ctx);
	stats_ctx = NULL;
	return ret;
}

static void __exit oplus_rpmh_statics_exit(void)
{
	if (master_stats_kobj) {
		sysfs_remove_file(master_stats_kobj, &ka_master_oplus.attr);
		kobject_put(master_stats_kobj);
		master_stats_kobj = NULL;
	}

	if (soc_sleep_kobj) {
		sysfs_remove_file(soc_sleep_kobj, &ka_stat_oplus.attr);
		kobject_put(soc_sleep_kobj);
		soc_sleep_kobj = NULL;
	}

	if (stats_ctx) {
		if (stats_ctx->base)
			iounmap(stats_ctx->base);
		kfree(stats_ctx);
		stats_ctx = NULL;
	}
}

module_init(oplus_rpmh_statics_init);
module_exit(oplus_rpmh_statics_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Faquan.Yao");
MODULE_DESCRIPTION("OPLUS RPMh sleep statistics sysfs exporter");
MODULE_VERSION("1.0");
