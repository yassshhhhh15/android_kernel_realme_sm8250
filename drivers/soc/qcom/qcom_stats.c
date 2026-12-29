// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2011-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2025, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/cpu_pm.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/percpu.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/uaccess.h>

#include <linux/soc/qcom/qcom_aoss.h>
#include <linux/soc/qcom/smem.h>
#include <soc/qcom/cmd-db.h>
#include <clocksource/arm_arch_timer.h>

#define RPM_DYNAMIC_ADDR	0x14
#define RPM_DYNAMIC_ADDR_MASK	0xFFFF

#define STAT_TYPE_OFFSET	0x0
#define COUNT_OFFSET		0x4
#define LAST_ENTERED_AT_OFFSET	0x8
#define LAST_EXITED_AT_OFFSET	0x10
#define ACCUMULATED_OFFSET	0x18
#define CLIENT_VOTES_OFFSET	0x20

#define DDR_STATS_MAGIC_KEY		0xA1157A75
#define DDR_STATS_MAX_NUM_MODES		20
#define DDR_STATS_MAGIC_KEY_ADDR	0x0
#define DDR_STATS_NUM_MODES_ADDR	0x4
#define DDR_STATS_ENTRY_START_ADDR	0x8

#define DDR_STATS_CP_IDX(data)		FIELD_GET(GENMASK(4, 0), data)
#define DDR_STATS_LPM_NAME(data)	FIELD_GET(GENMASK(7, 0), data)
#define DDR_STATS_TYPE(data)		FIELD_GET(GENMASK(15, 8), data)
#define DDR_STATS_FREQ(data)		FIELD_GET(GENMASK(31, 16), data)

/* APSS RPMh master stats hardware profiling register bank (read-only) */
#define APSS_UNIT_DIST			0x14
#define APSS_REG_VALID			0x0
#define APSS_REG_DATA_LO		0x4
#define APSS_REG_DATA_HI		0x8
#define APSS_UNIT_ADDR(reg, u)		((reg) + (APSS_UNIT_DIST * (u)))

enum apss_profile_unit {
	APSS_POWER_DOWN_START = 0,
	APSS_POWER_UP_END = 1,
	APSS_POWER_DOWN_END = 2,
	APSS_POWER_UP_START = 3,
	APSS_NUM_UNITS = 4,
};

#define APSS_STATS_MIN_SIZE		(APSS_NUM_UNITS * APSS_UNIT_DIST)

static struct qmp *qcom_stats_qmp;

struct subsystem_data {
	const char *name;
	u32 smem_item;
	u32 pid;
};

static const struct subsystem_data subsystems[] = {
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

struct stats_config {
	size_t stats_offset;
	size_t ddr_stats_offset;
	size_t num_records;
	bool appended_stats_avail;
	bool dynamic_offset;
	bool subsystem_stats_in_smem;
};

struct ddr_stats_entry {
	u32 name;
	u32 count;
	u64 duration;
};

struct stats_data {
	bool appended_stats_avail;
	void __iomem *base;
};

struct sleep_stats {
	u32 stat_type;
	u32 count;
	u64 last_entered_at;
	u64 last_exited_at;
	u64 accumulated;
};

struct appended_stats {
	u32 client_votes;
	u32 reserved[3];
};

static void qcom_print_stats(struct seq_file *s, const struct sleep_stats *stat)
{
	u64 accumulated = stat->accumulated;
	/*
	 * If a subsystem is in sleep when reading the sleep stats adjust
	 * the accumulated sleep duration to show actual sleep time.
	 */
	if (stat->last_entered_at > stat->last_exited_at)
		accumulated += arch_timer_read_counter() - stat->last_entered_at;

	seq_printf(s, "Count: %u\n", stat->count);
	seq_printf(s, "Last Entered At: %llu\n", stat->last_entered_at);
	seq_printf(s, "Last Exited At: %llu\n", stat->last_exited_at);
	seq_printf(s, "Accumulated Duration: %llu\n", accumulated);
}

static int qcom_subsystem_sleep_stats_show(struct seq_file *s, void *unused)
{
	struct subsystem_data *subsystem = s->private;
	struct sleep_stats *stat;

	if (!qcom_smem_item_is_valid(subsystem->smem_item))
		return 0;

	/* Items are allocated lazily, so lookup pointer each time */
	stat = qcom_smem_get(subsystem->pid, subsystem->smem_item, NULL);
	if (IS_ERR(stat))
		return 0;

	qcom_print_stats(s, stat);

	return 0;
}

static int qcom_soc_sleep_stats_show(struct seq_file *s, void *unused)
{
	struct stats_data *d = s->private;
	void __iomem *reg = d->base;
	struct sleep_stats stat;

	memcpy_fromio(&stat, reg, sizeof(stat));
	qcom_print_stats(s, &stat);

	if (d->appended_stats_avail) {
		struct appended_stats votes;

		memcpy_fromio(&votes, reg + CLIENT_VOTES_OFFSET, sizeof(votes));
		seq_printf(s, "Client Votes: %#x\n", votes.client_votes);
	}

	return 0;
}

static void qcom_ddr_stats_print(struct seq_file *s, struct ddr_stats_entry *data)
{
	u32 cp_idx;

	/*
	 * DDR statistic have two different types of details encoded.
	 * (1) DDR LPM Stats
	 * (2) DDR Frequency Stats
	 *
	 * The name field have details like which type of DDR stat (bits 8:15)
	 * along with other details as explained below
	 *
	 * In case of DDR LPM stat, name field will be encoded as,
	 * Bits	 -  Meaning
	 * 0:7	 -  DDR LPM name, can be of 0xd4, 0xd3, 0x11 and 0xd0.
	 * 8:15	 -  0x0 (indicates its a LPM stat)
	 * 16:31 -  Unused
	 *
	 * In case of DDR FREQ stats, name field will be encoded as,
	 * Bits  -  Meaning
	 * 0:4   -  DDR Clock plan index (CP IDX)
	 * 5:7   -  Unused
	 * 8:15  -  0x1 (indicates its Freq stat)
	 * 16:31 -  Frequency value in Mhz
	 */
	switch (DDR_STATS_TYPE(data->name)) {
	case 0:
		seq_printf(s, "DDR LPM Stat Name:0x%lx\tcount:%u\tDuration (ticks):%llu\n",
			   DDR_STATS_LPM_NAME(data->name), data->count, data->duration);
		break;
	case 1:
		if (!data->count || !DDR_STATS_FREQ(data->name))
			return;

		cp_idx = DDR_STATS_CP_IDX(data->name);
		seq_printf(s, "DDR Freq %luMhz:\tCP IDX:%u\tcount:%u\tDuration (ticks):%llu\n",
			   DDR_STATS_FREQ(data->name), cp_idx, data->count, data->duration);
		break;
	}
}

static int qcom_ddr_stats_show(struct seq_file *s, void *d)
{
	struct ddr_stats_entry data[DDR_STATS_MAX_NUM_MODES];
	void __iomem *reg = (void __iomem *)s->private;
	u32 entry_count;
	int i, ret;

	entry_count = readl_relaxed(reg + DDR_STATS_NUM_MODES_ADDR);
	if (entry_count > DDR_STATS_MAX_NUM_MODES)
		return -EINVAL;

	if (qcom_stats_qmp) {
		/*
		 * Recent SoCs (SM8450 onwards) do not have duration field
		 * populated from boot up onwards for both DDR LPM Stats
		 * and DDR Frequency Stats.
		 *
		 * Send QMP message to Always on processor which will
		 * populate duration field into MSG RAM area.
		 *
		 * Sent every time to read latest data.
		 */
		ret = qmp_send(qcom_stats_qmp, "{class: ddr, action: freqsync}");
		if (ret)
			return ret;
	}

	reg += DDR_STATS_ENTRY_START_ADDR;
	memcpy_fromio(data, reg, sizeof(struct ddr_stats_entry) * entry_count);

	for (i = 0; i < entry_count; i++)
		qcom_ddr_stats_print(s, &data[i]);

	return 0;
}

struct apss_hw_unit_val {
	u32 valid;
	u64 value;
};

struct qcom_apss_hw_stats {
	void __iomem *base;
	phys_addr_t phys;
	raw_spinlock_t lock;
	struct sleep_stats stats;
	struct apss_hw_unit_val last_suspend_raw[APSS_NUM_UNITS];
	u64 suspend_samples;
	atomic_t cpus_in_pm;
	struct notifier_block cpu_pm_nb;
	struct notifier_block pm_nb;
	bool cpu_pm_registered;
	bool pm_registered;
};

struct qcom_stats_ctx {
	struct dentry *root;
	struct qcom_apss_hw_stats *apss_hw;
};

static DEFINE_PER_CPU(bool, apss_cpu_entered_pm);

static void qcom_apss_hw_read_unit(struct qcom_apss_hw_stats *hw,
				   unsigned int unit,
				   struct apss_hw_unit_val *out)
{
	u32 lo, hi;

	out->valid = readl_relaxed(hw->base + APSS_UNIT_ADDR(APSS_REG_VALID, unit));
	lo = readl_relaxed(hw->base + APSS_UNIT_ADDR(APSS_REG_DATA_LO, unit));
	hi = readl_relaxed(hw->base + APSS_UNIT_ADDR(APSS_REG_DATA_HI, unit));
	out->value = ((u64)hi << 32) | lo;
}

static void qcom_apss_hw_sample_locked(struct qcom_apss_hw_stats *hw,
				       struct apss_hw_unit_val raw_out[APSS_NUM_UNITS],
				       bool record_suspend)
{
	struct apss_hw_unit_val raw[APSS_NUM_UNITS];
	struct apss_hw_unit_val pd_end, pu_start;
	unsigned int i;

	for (i = 0; i < APSS_NUM_UNITS; i++)
		qcom_apss_hw_read_unit(hw, i, &raw[i]);

	if (record_suspend) {
		memcpy(hw->last_suspend_raw, raw, sizeof(raw));
		hw->suspend_samples++;
	}
	if (raw_out)
		memcpy(raw_out, raw, sizeof(raw));

	pd_end = raw[APSS_POWER_DOWN_END];
	pu_start = raw[APSS_POWER_UP_START];
	if (!(pd_end.valid & BIT(0)) || !(pu_start.valid & BIT(0)))
		return;
	if (pu_start.value <= pd_end.value)
		return;

	if (pd_end.value != hw->stats.last_entered_at ||
	    pu_start.value != hw->stats.last_exited_at) {
		hw->stats.count++;
		hw->stats.last_entered_at = pd_end.value;
		hw->stats.last_exited_at = pu_start.value;
		hw->stats.accumulated += pu_start.value - pd_end.value;
	}
}

static void qcom_apss_hw_sample(struct qcom_apss_hw_stats *hw, bool record_suspend)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&hw->lock, flags);
	qcom_apss_hw_sample_locked(hw, NULL, record_suspend);
	raw_spin_unlock_irqrestore(&hw->lock, flags);
}

static int qcom_apss_cpu_pm_cb(struct notifier_block *nb, unsigned long action,
			       void *unused)
{
	struct qcom_apss_hw_stats *hw =
		container_of(nb, struct qcom_apss_hw_stats, cpu_pm_nb);

	switch (action) {
	case CPU_PM_ENTER:
		if (!__this_cpu_read(apss_cpu_entered_pm)) {
			__this_cpu_write(apss_cpu_entered_pm, true);
			atomic_inc(&hw->cpus_in_pm);
		}
		break;
	case CPU_PM_ENTER_FAILED:
		if (__this_cpu_read(apss_cpu_entered_pm)) {
			__this_cpu_write(apss_cpu_entered_pm, false);
			atomic_dec(&hw->cpus_in_pm);
		}
		break;
	case CPU_PM_EXIT:
		if (__this_cpu_read(apss_cpu_entered_pm)) {
			int prev = atomic_fetch_sub(1, &hw->cpus_in_pm);

			__this_cpu_write(apss_cpu_entered_pm, false);
			if (prev >= num_online_cpus())
				qcom_apss_hw_sample(hw, false);
		}
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static int qcom_apss_pm_cb(struct notifier_block *nb, unsigned long event,
			   void *unused)
{
	struct qcom_apss_hw_stats *hw =
		container_of(nb, struct qcom_apss_hw_stats, pm_nb);

	if (event == PM_POST_SUSPEND)
		qcom_apss_hw_sample(hw, true);

	return NOTIFY_DONE;
}

DEFINE_SHOW_ATTRIBUTE(qcom_soc_sleep_stats);
DEFINE_SHOW_ATTRIBUTE(qcom_subsystem_sleep_stats);
static void qcom_apss_hw_print_units(struct seq_file *s,
				     const struct apss_hw_unit_val raw[APSS_NUM_UNITS],
				     u64 freq)
{
	const struct apss_hw_unit_val *pd_start = &raw[APSS_POWER_DOWN_START];
	const struct apss_hw_unit_val *pu_end = &raw[APSS_POWER_UP_END];
	const struct apss_hw_unit_val *pd_end = &raw[APSS_POWER_DOWN_END];
	const struct apss_hw_unit_val *pu_start = &raw[APSS_POWER_UP_START];

	seq_printf(s, "  pd_start : valid=0x%x val=%llu\n",
		   pd_start->valid, pd_start->value);
	seq_printf(s, "  pd_end   : valid=0x%x val=%llu\n",
		   pd_end->valid, pd_end->value);
	seq_printf(s, "  pu_start : valid=0x%x val=%llu\n",
		   pu_start->valid, pu_start->value);
	seq_printf(s, "  pu_end   : valid=0x%x val=%llu\n",
		   pu_end->valid, pu_end->value);
	if (pu_end->value > pd_start->value)
		seq_printf(s, "  total_span_us   : %llu\n",
			   div64_u64((pu_end->value - pd_start->value) * 1000000ULL, freq));
	if ((pd_end->valid & BIT(0)) && (pu_start->valid & BIT(0)) &&
	    pu_start->value > pd_end->value)
		seq_printf(s, "  collapse_us     : %llu\n",
			   div64_u64((pu_start->value - pd_end->value) * 1000000ULL, freq));
}

static int qcom_apss_hw_stats_show(struct seq_file *s, void *unused)
{
	struct qcom_apss_hw_stats *hw = s->private;
	struct sleep_stats snap;
	struct apss_hw_unit_val live_raw[APSS_NUM_UNITS];
	struct apss_hw_unit_val susp_raw[APSS_NUM_UNITS];
	u64 susp_samples;
	u64 freq = arch_timer_get_rate() ?: 19200000ULL;
	unsigned long flags;

	raw_spin_lock_irqsave(&hw->lock, flags);
	qcom_apss_hw_sample_locked(hw, live_raw, false);
	snap = hw->stats;
	memcpy(susp_raw, hw->last_suspend_raw, sizeof(susp_raw));
	susp_samples = hw->suspend_samples;
	raw_spin_unlock_irqrestore(&hw->lock, flags);

	seq_printf(s, "Count: %u\n", snap.count);
	seq_printf(s, "Last Entered At: %llu\n", snap.last_entered_at);
	seq_printf(s, "Last Exited At: %llu\n", snap.last_exited_at);
	seq_printf(s, "Accumulated Duration: %llu\n", snap.accumulated);
	seq_printf(s, "Accumulated Duration (ms): %llu\n",
		   div64_u64(snap.accumulated * 1000ULL, freq));
	seq_printf(s, "Phys: %pa\n", &hw->phys);
	seq_puts(s, "Live Units:\n");
	qcom_apss_hw_print_units(s, live_raw, freq);
	seq_printf(s, "Last Post-Suspend (samples=%llu):\n", susp_samples);
	if (susp_samples)
		qcom_apss_hw_print_units(s, susp_raw, freq);
	else
		seq_puts(s, "  (none yet)\n");

	return 0;
}

DEFINE_SHOW_ATTRIBUTE(qcom_ddr_stats);
DEFINE_SHOW_ATTRIBUTE(qcom_apss_hw_stats);

static struct qcom_apss_hw_stats *
qcom_create_apss_hw_stat_file(struct platform_device *pdev, struct dentry *root)
{
	struct device_node *np;
	struct resource res;
	struct qcom_apss_hw_stats *hw;
	void __iomem *base;

	np = of_find_compatible_node(NULL, NULL, "qcom,sm8250-apss-master-stats");
	if (!np)
		return NULL;
	if (!of_device_is_available(np) || of_address_to_resource(np, 0, &res) ||
	    resource_size(&res) < APSS_STATS_MIN_SIZE) {
		of_node_put(np);
		return NULL;
	}
	of_node_put(np);

	/*
	 * Use devm_ioremap() rather than devm_ioremap_resource() because
	 * 0x0b221200 resides inside the parent PDC MMIO aperture (0x0b220000).
	 */
	base = devm_ioremap(&pdev->dev, res.start, resource_size(&res));
	if (!base) {
		dev_warn(&pdev->dev, "failed to ioremap APSS HW master stats %pa\n",
			 &res.start);
		return NULL;
	}

	hw = devm_kzalloc(&pdev->dev, sizeof(*hw), GFP_KERNEL);
	if (!hw)
		return NULL;

	hw->base = base;
	hw->phys = res.start;
	raw_spin_lock_init(&hw->lock);
	atomic_set(&hw->cpus_in_pm, 0);

	hw->cpu_pm_nb.notifier_call = qcom_apss_cpu_pm_cb;
	if (!cpu_pm_register_notifier(&hw->cpu_pm_nb))
		hw->cpu_pm_registered = true;

	hw->pm_nb.notifier_call = qcom_apss_pm_cb;
	if (!register_pm_notifier(&hw->pm_nb))
		hw->pm_registered = true;

	debugfs_create_file("apss_hw", 0400, root, hw, &qcom_apss_hw_stats_fops);
	dev_info(&pdev->dev, "APSS HW master stats enabled (read-only @ %pa)\n",
		 &hw->phys);

	return hw;
}

static void qcom_create_ddr_stat_files(struct dentry *root, void __iomem *reg,
				       const struct stats_config *config)
{
	u32 key;

	if (!config->ddr_stats_offset)
		return;

	key = readl_relaxed(reg + config->ddr_stats_offset + DDR_STATS_MAGIC_KEY_ADDR);
	if (key == DDR_STATS_MAGIC_KEY)
		debugfs_create_file("ddr_stats", 0400, root,
				    (__force void *)reg + config->ddr_stats_offset,
				    &qcom_ddr_stats_fops);
}

static void qcom_create_soc_sleep_stat_files(struct dentry *root, void __iomem *reg,
					     struct stats_data *d,
					     const struct stats_config *config)
{
	char stat_type[sizeof(u32) + 1] = {0};
	size_t stats_offset = config->stats_offset;
	u32 offset = 0, type;
	int i, j;

	/*
	 * On RPM targets, stats offset location is dynamic and changes from target
	 * to target and sometimes from build to build for same target.
	 *
	 * In such cases the dynamic address is present at 0x14 offset from base
	 * address in devicetree. The last 16bits indicates the stats_offset.
	 */
	if (config->dynamic_offset) {
		stats_offset = readl(reg + RPM_DYNAMIC_ADDR);
		stats_offset &= RPM_DYNAMIC_ADDR_MASK;
	}

	for (i = 0; i < config->num_records; i++) {
		d[i].base = reg + offset + stats_offset;

		/*
		 * Read the low power mode name and create debugfs file for it.
		 * The names read could be of below,
		 * (may change depending on low power mode supported).
		 * For rpmh-sleep-stats: "aosd", "cxsd" and "ddr".
		 * For rpm-sleep-stats: "vmin" and "vlow".
		 */
		type = readl(d[i].base);
		for (j = 0; j < sizeof(u32); j++) {
			stat_type[j] = type & 0xff;
			type = type >> 8;
		}
		strim(stat_type);
		debugfs_create_file(stat_type, 0400, root, &d[i],
				    &qcom_soc_sleep_stats_fops);

		offset += sizeof(struct sleep_stats);
		if (d[i].appended_stats_avail)
			offset += sizeof(struct appended_stats);
	}
}

static void qcom_create_subsystem_stat_files(struct dentry *root,
					     const struct stats_config *config)
{
	int i;

	if (!config->subsystem_stats_in_smem)
		return;

	for (i = 0; i < ARRAY_SIZE(subsystems); i++) {
		if (!qcom_smem_item_is_valid(subsystems[i].smem_item))
			continue;
		debugfs_create_file(subsystems[i].name, 0400, root, (void *)&subsystems[i],
				    &qcom_subsystem_sleep_stats_fops);
	}
}

static int qcom_stats_probe(struct platform_device *pdev)
{
	void __iomem *reg;
	struct dentry *root;
	struct qcom_stats_ctx *ctx;
	const struct stats_config *config;
	struct stats_data *d;
	int i;

	config = device_get_match_data(&pdev->dev);
	if (!config)
		return -ENODEV;

	if (config->subsystem_stats_in_smem && !qcom_smem_is_available())
		return -EPROBE_DEFER;

	reg = devm_platform_get_and_ioremap_resource(pdev, 0, NULL);
	if (IS_ERR(reg))
		return -ENOMEM;

	d = devm_kcalloc(&pdev->dev, config->num_records,
			 sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	for (i = 0; i < config->num_records; i++)
		d[i].appended_stats_avail = config->appended_stats_avail;
	/*
	 * QMP is used for DDR stats syncing to MSG RAM for recent SoCs (SM8450 onwards).
	 * The prior SoCs do not need QMP handle as the required stats are already present
	 * in MSG RAM, provided the DDR_STATS_MAGIC_KEY matches.
	 */
	qcom_stats_qmp = qmp_get(&pdev->dev);
	if (IS_ERR(qcom_stats_qmp)) {
		/* We ignore error if QMP is not defined/needed */
		if (!of_property_present(pdev->dev.of_node, "qcom,qmp"))
			qcom_stats_qmp = NULL;
		else if (PTR_ERR(qcom_stats_qmp) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		else
			return PTR_ERR(qcom_stats_qmp);
	}

	ctx = devm_kzalloc(&pdev->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	root = debugfs_create_dir("qcom_stats", NULL);
	ctx->root = root;

	qcom_create_subsystem_stat_files(root, config);
	qcom_create_soc_sleep_stat_files(root, reg, d, config);
	qcom_create_ddr_stat_files(root, reg, config);
	ctx->apss_hw = qcom_create_apss_hw_stat_file(pdev, root);

	platform_set_drvdata(pdev, ctx);

	device_set_pm_not_required(&pdev->dev);

	return 0;
}

static void qcom_stats_remove(struct platform_device *pdev)
{
	struct qcom_stats_ctx *ctx = platform_get_drvdata(pdev);

	if (!ctx)
		return;

	if (ctx->apss_hw) {
		if (ctx->apss_hw->pm_registered)
			unregister_pm_notifier(&ctx->apss_hw->pm_nb);
		if (ctx->apss_hw->cpu_pm_registered)
			cpu_pm_unregister_notifier(&ctx->apss_hw->cpu_pm_nb);
	}

	debugfs_remove_recursive(ctx->root);
}

static const struct stats_config rpm_data = {
	.stats_offset = 0,
	.num_records = 2,
	.appended_stats_avail = true,
	.dynamic_offset = true,
	.subsystem_stats_in_smem = false,
};

/* Older RPM firmwares have the stats at a fixed offset instead */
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

static const struct of_device_id qcom_stats_table[] = {
	{ .compatible = "qcom,apq8084-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,msm8226-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,msm8916-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,msm8974-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,rpm-stats", .data = &rpm_data },
	{ .compatible = "qcom,rpmh-stats", .data = &rpmh_data },
	{ .compatible = "qcom,sdm845-rpmh-stats", .data = &rpmh_data_sdm845 },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_stats_table);

static struct platform_driver qcom_stats = {
	.probe = qcom_stats_probe,
	.remove = qcom_stats_remove,
	.driver = {
		.name = "qcom_stats",
		.of_match_table = qcom_stats_table,
	},
};

/* SM8250 display RSCC (disp_rsc@af20000) mode-2 sleep handoff */
#define DISP_RSC_ID_OFF			0x0000
#define DISP_RSC_SOLVER_CFG_OFF		0x0004
#define DISP_RSC_PRNT_CHLD_CFG_OFF	0x000c
#define DISP_RSC_PDC_SEQ_START_OFF	0x0020
#define DISP_RSC_PDC_MATCH_LO_OFF	0x0024
#define DISP_RSC_PDC_MATCH_HI_OFF	0x0028
#define DISP_RSC_PDC_SLAVE_ID_OFF	0x002c
#define DISP_RSC_ERR_IRQ_STAT_OFF	0x00d0
#define DISP_RSC_SEQ_BUSY_OFF		0x0404
#define DISP_RSC_SEQ_PC_OFF		0x0408
#define DISP_RSC_TIMERS_CONS_OFF	0x0c00
#define DISP_RSC_SOFT_WAKE_LO_OFF	0x0c04
#define DISP_RSC_SOFT_WAKE_HI_OFF	0x0c08
#define DISP_RSC_MAX_IDLE_DUR_OFF	0x0c0c
#define DISP_RSC_SOLVER_OVR_CTRL_OFF	0x0c14
#define DISP_RSC_SOLVER_OVR_MODE_OFF	0x0c18
#define DISP_RSC_SOLVER_OVR_IDLE_OFF	0x0c1c
#define DISP_RSC_SOLVER_MODES_EN_OFF	0x0c20
#define DISP_RSC_SOLVER_STAT0_OFF	0x0c24
#define DISP_RSC_SOLVER_STAT1_OFF	0x0c28
#define DISP_RSC_SOLVER_STAT2_OFF	0x0c2c
#define DISP_RSC_TCS_BASE_OFF		0x1c00
#define DISP_RSC_TCS_STRIDE		672

#define DISP_WRAP_CTRL_OFF		0x0000
#define DISP_WRAP_OVR_CTRL_OFF		0x0004
#define DISP_WRAP_PWR_CTRL_OFF		0x0024
#define DISP_RSC_SEQ_BR_ADDR0_OFF	0x0410
#define DISP_RSC_SEQ_BR_ADDR1_OFF	0x0414
#define DISP_RSC_SEQ_BR_ADDR0_V3_OFF	0x04bc
#define DISP_RSC_SEQ_BR_ADDR1_V3_OFF	0x04c0
#define DISP_RSC_SEQ_BR_ADDR0_V2_OFF	0x0500
#define DISP_RSC_SEQ_BR_ADDR1_V2_OFF	0x0504
#define DISP_RSC_SEQ_MEM0_V3_OFF	0x0550
#define DISP_RSC_SEQ_MEM0_OFF		0x0600
#define DISP_RSC_MODE0_PARM0_OFF	0x0c30
#define DISP_RSC_MODE0_PARM1_OFF	0x0c34
#define DISP_RSC_MODE0_PARM2_OFF	0x0c38
#define DISP_RSC_MODE0_PARM3_OFF	0x0c40
#define DISP_RSC_MODE1_PARM0_OFF	0x0c4c
#define DISP_RSC_MODE1_PARM1_OFF	0x0c50
#define DISP_RSC_MODE1_PARM2_OFF	0x0c54
#define DISP_RSC_MODE1_PARM3_OFF	0x0c5c
#define DISP_RSC_MODE2_PARM0_OFF	0x0c68
#define DISP_RSC_MODE2_PARM1_OFF	0x0c6c
#define DISP_RSC_MODE2_PARM2_OFF	0x0c70
#define DISP_RSC_MODE2_PARM3_OFF	0x0c78
#define DISP_RSC_TIME_SLOT0_OFF		0x1000
#define DISP_RSC_TIME_SLOT1_OFF		0x1004
#define DISP_RSC_TIME_SLOT2_OFF		0x1008
#define DISP_RSC_TIME_SLOT3_OFF		0x100c
#define DISP_RSC_PRI_S0_P0_OFF		0x1080
#define DISP_RSC_PRI_S1_P0_OFF		0x1100
#define DISP_RSC_PRI_S1_P3_OFF		0x110c
#define DISP_RSC_PRI_S2_P0_OFF		0x1180
#define DISP_RSC_PRI_S2_P3_OFF		0x118c

#define DISP_WRAP_STATIC_WAKE0_OFF	0x0008
#define DISP_WRAP_MODE_THRESH_OFF	0x000c
#define DISP_WRAP_OVR_CTRL2_OFF		0x0040
#define DISP_WRAP_MODE_MIN_THRESH_OFF	0x0044
#define DISP_WRAP_BW_IND_OFF		0x0048
#define DISP_WRAP_QTMR_CNTACR0_OFF	0x1040
#define DISP_WRAP_QTMR_CNTACR1_OFF	0x1044
#define DISP_WRAP_QTMR_HW_SEL1_OFF	0x1fe0
#define DISP_WRAP_QTMR_HW_SEL2_OFF	0x1ff0
#define DISP_WRAP_F0_CVAL_LO_OFF	0x2020
#define DISP_WRAP_F0_CVAL_HI_OFF	0x2024
#define DISP_WRAP_F0_CTL_OFF		0x202c
#define DISP_WRAP_F1_CVAL_LO_OFF	0x3020
#define DISP_WRAP_F1_CVAL_HI_OFF	0x3024
#define DISP_WRAP_F1_CTL_OFF		0x302c

#define DISP_WRAP_PWR_CTRL_MODE2_BIT	BIT(12)
#define DISP_RSC_MAX_CHECK_LOOPS	500
#define DISP_RSC_MAX_MODE2_TRY		3

struct qcom_disp_rsc_diag {
	struct device *dev;
	struct platform_device *mdss_pdev;
	struct device *gdsc_dev;
	struct device *mmcx_dev;
	void __iomem *drv_base;
	size_t drv_size;
	void __iomem *wrap_base;
	size_t wrap_size;
	struct clk_bulk_data *clks;
	int num_clks;
	struct clk_bulk_data *mdss_clks;
	int num_mdss_clks;
	struct mutex lock;
	struct dentry *dbg_dir;
	bool auto_s2idle;
	bool clear_disp_bcm;
	bool hw_inited;
	bool in_mode2;
	u32 enter_cnt;
	u32 exit_cnt;
	u32 last_pwr_ctrl_pre_put;
	u32 last_pwr_ctrl_post_put;
	u32 last_seq_pc;
	int last_rc;
};

static bool disp_rsc_write32(void __iomem *base, size_t size, u32 off, u32 val)
{
	if (!base || off + sizeof(u32) > size)
		return false;
	writel_relaxed(val, base + off);
	return true;
}

static bool disp_rsc_read32(void __iomem *base, size_t size, u32 off, u32 *val)
{
	if (!base || off + sizeof(u32) > size)
		return false;
	*val = readl_relaxed(base + off);
	return true;
}

static void disp_rsc_print_reg(struct seq_file *s, void __iomem *base,
			       size_t size, u32 off, const char *name)
{
	u32 v;

	if (disp_rsc_read32(base, size, off, &v))
		seq_printf(s, "%-18s: 0x%08x\n", name, v);
}

static int disp_rsc_power_get(struct qcom_disp_rsc_diag *diag,
			      bool with_mdss_clks, const char *tag)
{
	int ret;

	if (diag->mmcx_dev) {
		ret = pm_runtime_resume_and_get(diag->mmcx_dev);
		if (ret) {
			dev_warn(diag->dev, "disp_rsc: %s mmcx resume failed: %d\n",
				 tag, ret);
			return ret;
		}
	}

	ret = pm_runtime_resume_and_get(diag->gdsc_dev);
	if (ret) {
		dev_warn(diag->dev, "disp_rsc: %s gdsc resume failed: %d\n",
			 tag, ret);
		goto err_mmcx;
	}

	if (with_mdss_clks) {
		ret = clk_bulk_prepare_enable(diag->num_mdss_clks,
					      diag->mdss_clks);
		if (ret) {
			dev_warn(diag->dev, "disp_rsc: %s mdss clk enable failed: %d\n",
				 tag, ret);
			goto err_gdsc;
		}
	}

	ret = clk_bulk_prepare_enable(diag->num_clks, diag->clks);
	if (ret) {
		dev_warn(diag->dev, "disp_rsc: %s rscc clk enable failed: %d\n",
			 tag, ret);
		goto err_mdss_clks;
	}

	return 0;

err_mdss_clks:
	if (with_mdss_clks)
		clk_bulk_disable_unprepare(diag->num_mdss_clks, diag->mdss_clks);
err_gdsc:
	pm_runtime_put_sync(diag->gdsc_dev);
err_mmcx:
	if (diag->mmcx_dev)
		pm_runtime_put_sync(diag->mmcx_dev);
	return ret;
}

static void disp_rsc_power_put(struct qcom_disp_rsc_diag *diag,
			       bool with_mdss_clks)
{
	clk_bulk_disable_unprepare(diag->num_clks, diag->clks);
	if (with_mdss_clks)
		clk_bulk_disable_unprepare(diag->num_mdss_clks, diag->mdss_clks);
	pm_runtime_put_sync(diag->gdsc_dev);
	if (diag->mmcx_dev)
		pm_runtime_put_sync(diag->mmcx_dev);
}

static int qcom_disp_rsc_diag_show(struct seq_file *s, void *unused)
{
	struct qcom_disp_rsc_diag *diag = s->private;
	u32 id = 0, solver_cfg = 0, prnt_cfg = 0;
	u32 major, minor, max_tcs, ncpt, tcs_cnt, cmd_cnt;
	u32 cmd_stride, off_wfc, off_ctl, off_sts, off_en;
	u32 off_msgid, off_addr, off_data, off_csts;
	u32 t, c;
	int ret;

	mutex_lock(&diag->lock);

	ret = disp_rsc_power_get(diag, false, "status");
	if (ret) {
		mutex_unlock(&diag->lock);
		return ret;
	}

	disp_rsc_read32(diag->drv_base, diag->drv_size, DISP_RSC_ID_OFF, &id);
	disp_rsc_read32(diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_CFG_OFF, &solver_cfg);
	disp_rsc_read32(diag->drv_base, diag->drv_size, DISP_RSC_PRNT_CHLD_CFG_OFF, &prnt_cfg);

	major = (id >> 16) & 0xff;
	minor = (id >> 8) & 0xff;
	max_tcs = prnt_cfg & 0x3f;
	ncpt = (prnt_cfg >> 27) & 0x1f;

	seq_printf(s, "RSC_DRV_ID        : 0x%08x (ver=%u.%u)\n", id, major, minor);
	seq_printf(s, "DRV_SOLVER_CONFIG : 0x%08x (hw_solver=%u)\n",
		   solver_cfg, (solver_cfg >> 24) & 1);
	seq_printf(s, "PRNT_CHLD_CONFIG  : 0x%08x (max_tcs=%u ncpt=%u)\n",
		   prnt_cfg, max_tcs, ncpt);

	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_PDC_SEQ_START_OFF, "PDC_SEQ_START");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_PDC_MATCH_LO_OFF, "PDC_MATCH_LO");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_PDC_MATCH_HI_OFF, "PDC_MATCH_HI");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_PDC_SLAVE_ID_OFF, "PDC_SLAVE_ID");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_ERR_IRQ_STAT_OFF, "ERR_IRQ_STATUS");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SEQ_BUSY_OFF, "SEQ_BUSY");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SEQ_PC_OFF, "SEQ_PC");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_TIMERS_CONS_OFF, "TIMERS_CONSIDERED");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SOFT_WAKE_LO_OFF, "SOFT_WAKEUP_LO");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SOFT_WAKE_HI_OFF, "SOFT_WAKEUP_HI");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_MAX_IDLE_DUR_OFF, "MAX_IDLE_DURATION");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_OVR_CTRL_OFF, "SOLVER_OVR_CTRL");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_OVR_MODE_OFF, "SOLVER_OVR_MODE");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_OVR_IDLE_OFF, "SOLVER_OVR_IDLE");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_MODES_EN_OFF, "SOLVER_MODES_EN");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_STAT0_OFF, "SOLVER_STATUS0");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_STAT1_OFF, "SOLVER_STATUS1");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_STAT2_OFF, "SOLVER_STATUS2");

	if (diag->wrap_base) {
		seq_puts(s, "Wrapper (0xaf30000):\n");
		disp_rsc_print_reg(s, diag->wrap_base, diag->wrap_size, DISP_WRAP_CTRL_OFF, "  WRAPPER_CTRL");
		disp_rsc_print_reg(s, diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, "  WRAPPER_OVR_CTRL");
		disp_rsc_print_reg(s, diag->wrap_base, diag->wrap_size, DISP_WRAP_PWR_CTRL_OFF, "  WRAPPER_PWR_CTRL");
		disp_rsc_print_reg(s, diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL2_OFF, "  WRAPPER_OVR_CTRL2");
		disp_rsc_print_reg(s, diag->wrap_base, diag->wrap_size, DISP_WRAP_BW_IND_OFF, "  WRAPPER_BW_IND");
	}

	if (major >= 3) {
		cmd_stride = 24;
		off_wfc = 0x20;
		off_ctl = 0x24;
		off_sts = 0x28;
		off_en = 0x2c;
		off_msgid = 0x34;
		off_addr = 0x38;
		off_data = 0x3c;
		off_csts = 0x40;
	} else {
		cmd_stride = 20;
		off_wfc = 0x10;
		off_ctl = 0x14;
		off_sts = 0x18;
		off_en = 0x1c;
		off_msgid = 0x30;
		off_addr = 0x34;
		off_data = 0x38;
		off_csts = 0x3c;
	}

	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_TCS_BASE_OFF + 0x00, "TCS_IRQ_ENABLE");
	disp_rsc_print_reg(s, diag->drv_base, diag->drv_size, DISP_RSC_TCS_BASE_OFF + 0x04, "TCS_IRQ_STATUS");

	tcs_cnt = min_t(u32, max_tcs, 4);
	cmd_cnt = min_t(u32, ncpt, 16);
	for (t = 0; t < tcs_cnt; t++) {
		u32 base = DISP_RSC_TCS_BASE_OFF + t * DISP_RSC_TCS_STRIDE;
		u32 wfc = 0, ctl = 0, sts = 0, en = 0;

		disp_rsc_read32(diag->drv_base, diag->drv_size, base + off_wfc, &wfc);
		disp_rsc_read32(diag->drv_base, diag->drv_size, base + off_ctl, &ctl);
		disp_rsc_read32(diag->drv_base, diag->drv_size, base + off_sts, &sts);
		disp_rsc_read32(diag->drv_base, diag->drv_size, base + off_en, &en);
		seq_printf(s, "TCS[%u]: ctl=0x%08x sts=0x%08x en=0x%08x wfc=0x%08x\n",
			   t, ctl, sts, en, wfc);

		for (c = 0; c < cmd_cnt; c++) {
			u32 cbase = base + c * cmd_stride;
			u32 msgid = 0, addr = 0, data = 0, csts = 0;

			disp_rsc_read32(diag->drv_base, diag->drv_size, cbase + off_msgid, &msgid);
			disp_rsc_read32(diag->drv_base, diag->drv_size, cbase + off_addr, &addr);
			disp_rsc_read32(diag->drv_base, diag->drv_size, cbase + off_data, &data);
			disp_rsc_read32(diag->drv_base, diag->drv_size, cbase + off_csts, &csts);
			if ((en & BIT(c)) || addr || data || msgid)
				seq_printf(s, "  cmd[%2u]: en=%d msgid=0x%08x addr=0x%08x data=0x%08x sts=0x%08x\n",
					   c, !!(en & BIT(c)), msgid, addr, data, csts);
		}
	}

	disp_rsc_power_put(diag, false);
	mutex_unlock(&diag->lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(qcom_disp_rsc_diag);

static int disp_rsc_hw_init_v3(struct qcom_disp_rsc_diag *diag)
{
	u32 id = 0, br0, br1, seq_off, param1;
	void __iomem *d = diag->drv_base;
	void __iomem *w = diag->wrap_base;
	size_t ds = diag->drv_size, ws = diag->wrap_size;

	if (!d || !w || ws < DISP_WRAP_F1_CTL_OFF + sizeof(u32))
		return -ENODEV;

	disp_rsc_read32(d, ds, DISP_RSC_ID_OFF, &id);

	/* 1. QTimer + Wrapper init (5.15 sde_rsc_hw_v3.c) */
	disp_rsc_write32(w, ws, DISP_WRAP_QTMR_HW_SEL1_OFF, 0xffffffff);
	disp_rsc_write32(w, ws, DISP_WRAP_QTMR_HW_SEL2_OFF, 0xffffffff);
	disp_rsc_write32(w, ws, DISP_WRAP_QTMR_CNTACR0_OFF, 0x1);
	disp_rsc_write32(w, ws, DISP_WRAP_QTMR_CNTACR1_OFF, 0x1);
	disp_rsc_write32(w, ws, DISP_WRAP_F0_CVAL_LO_OFF, 0xffffffff);
	disp_rsc_write32(w, ws, DISP_WRAP_F0_CVAL_HI_OFF, 0xffffffff);
	disp_rsc_write32(w, ws, DISP_WRAP_F1_CVAL_LO_OFF, 0xffffffff);
	disp_rsc_write32(w, ws, DISP_WRAP_F1_CVAL_HI_OFF, 0xffffffff);
	disp_rsc_write32(w, ws, DISP_WRAP_F0_CTL_OFF, 0x1);
	disp_rsc_write32(w, ws, DISP_WRAP_F1_CTL_OFF, 0x1);
	disp_rsc_write32(w, ws, DISP_WRAP_STATIC_WAKE0_OFF, 291889);
	disp_rsc_write32(w, ws, DISP_WRAP_MODE_THRESH_OFF, 17886);
	disp_rsc_write32(w, ws, DISP_WRAP_OVR_CTRL_OFF, BIT(8));
	disp_rsc_write32(w, ws, DISP_WRAP_MODE_MIN_THRESH_OFF, 64);

	/* 2. Sequencer memory init */
	br0 = DISP_RSC_SEQ_BR_ADDR0_OFF;
	br1 = DISP_RSC_SEQ_BR_ADDR1_OFF;
	seq_off = DISP_RSC_SEQ_MEM0_OFF;
	if (id >= 0x00030000) {
		br0 = DISP_RSC_SEQ_BR_ADDR0_V3_OFF;
		br1 = DISP_RSC_SEQ_BR_ADDR1_V3_OFF;
		seq_off = DISP_RSC_SEQ_MEM0_V3_OFF;
	} else if (id >= 0x00020005 || id == 0x00010900) {
		br0 = DISP_RSC_SEQ_BR_ADDR0_V2_OFF;
		br1 = DISP_RSC_SEQ_BR_ADDR1_V2_OFF;
	}

	disp_rsc_write32(d, ds, seq_off + 0x00, 0xff399ebe);
	disp_rsc_write32(d, ds, seq_off + 0x04, 0x20209ebe);
	disp_rsc_write32(d, ds, seq_off + 0x08, 0x20202020);
	disp_rsc_write32(d, ds, seq_off + 0x0c, 0xe0389ebe);
	disp_rsc_write32(d, ds, seq_off + 0x10, 0x9ebeff39);
	disp_rsc_write32(d, ds, seq_off + 0x14, 0x20202020);
	disp_rsc_write32(d, ds, seq_off + 0x18, 0xf9b9baa0);
	disp_rsc_write32(d, ds, seq_off + 0x1c, 0x999afebd);
	disp_rsc_write32(d, ds, seq_off + 0x20, 0x81e1a138);
	disp_rsc_write32(d, ds, seq_off + 0x24, 0xe2a2e0ac);
	disp_rsc_write32(d, ds, seq_off + 0x28, 0xfd9d3982);
	disp_rsc_write32(d, ds, seq_off + 0x2c, 0x2020208c);
	disp_rsc_write32(d, ds, seq_off + 0x30, 0x20202020);
	disp_rsc_write32(d, ds, seq_off + 0x34, 0x01a6fcbc);
	disp_rsc_write32(d, ds, seq_off + 0x38, 0x20209ce6);
	disp_rsc_write32(d, ds, seq_off + 0x3c, 0x01a7fcbc);
	disp_rsc_write32(d, ds, seq_off + 0x40, 0x00209ce7);
	disp_rsc_write32(d, ds, br0, 0x34);
	disp_rsc_write32(d, ds, br1, 0x3c);
	disp_rsc_write32(d, ds, DISP_RSC_SOLVER_OVR_CTRL_OFF, 0x0);
	disp_rsc_write32(d, ds, DISP_RSC_MODE0_PARM0_OFF, 0x0);
	disp_rsc_write32(d, ds, DISP_RSC_MODE1_PARM0_OFF, 0xc);
	disp_rsc_write32(d, ds, DISP_RSC_MODE2_PARM0_OFF, 0x18);

	/* 3. Solver + PDC init */
	param1 = (id >= 0x00030000) ? 0xc0000001 : 0x80000000;
	disp_rsc_write32(d, ds, DISP_RSC_SOFT_WAKE_LO_OFF, 0xffffffff);
	disp_rsc_write32(d, ds, DISP_RSC_SOFT_WAKE_HI_OFF, 0xffffffff);
	disp_rsc_write32(d, ds, DISP_RSC_MAX_IDLE_DUR_OFF, 0xefffffff);
	disp_rsc_write32(d, ds, DISP_RSC_TIME_SLOT0_OFF, 0x0);
	disp_rsc_write32(d, ds, DISP_RSC_TIME_SLOT1_OFF, 17886);
	disp_rsc_write32(d, ds, DISP_RSC_TIME_SLOT2_OFF, 19230769);
	disp_rsc_write32(d, ds, DISP_RSC_TIME_SLOT3_OFF, 0xffffffff);
	disp_rsc_write32(d, ds, DISP_RSC_SOLVER_MODES_EN_OFF, 0x7);
	disp_rsc_write32(d, ds, DISP_RSC_PRI_S0_P0_OFF, 0x0);
	disp_rsc_write32(d, ds, DISP_RSC_PRI_S1_P0_OFF, 0x1);
	disp_rsc_write32(d, ds, DISP_RSC_PRI_S1_P3_OFF, 0x1);
	disp_rsc_write32(d, ds, DISP_RSC_PRI_S2_P0_OFF, 0x2);
	disp_rsc_write32(d, ds, DISP_RSC_PRI_S2_P3_OFF, 0x2);
	disp_rsc_write32(d, ds, DISP_RSC_SOLVER_OVR_MODE_OFF, 0x0);
	disp_rsc_write32(d, ds, DISP_RSC_TIMERS_CONS_OFF, 0x1);
	disp_rsc_write32(d, ds, DISP_RSC_SOLVER_OVR_IDLE_OFF, 0x01000010);
	disp_rsc_write32(d, ds, DISP_RSC_MODE0_PARM1_OFF, param1);
	disp_rsc_write32(d, ds, DISP_RSC_MODE0_PARM2_OFF, 1);
	disp_rsc_write32(d, ds, DISP_RSC_MODE0_PARM3_OFF, 20);
	disp_rsc_write32(d, ds, DISP_RSC_MODE1_PARM1_OFF, param1);
	disp_rsc_write32(d, ds, DISP_RSC_MODE1_PARM2_OFF, 2);
	disp_rsc_write32(d, ds, DISP_RSC_MODE1_PARM3_OFF, 20);
	disp_rsc_write32(d, ds, DISP_RSC_MODE2_PARM1_OFF, param1);
	disp_rsc_write32(d, ds, DISP_RSC_MODE2_PARM2_OFF, 0);
	disp_rsc_write32(d, ds, DISP_RSC_MODE2_PARM3_OFF, 20);
	disp_rsc_write32(d, ds, DISP_RSC_PDC_SEQ_START_OFF, 0x4520);
	disp_rsc_write32(d, ds, DISP_RSC_PDC_MATCH_LO_OFF, 0x4510);
	disp_rsc_write32(d, ds, DISP_RSC_PDC_MATCH_HI_OFF, 0x4514);
	disp_rsc_write32(d, ds, DISP_RSC_PDC_SLAVE_ID_OFF, 0x1);
	wmb();

	diag->hw_inited = true;
	dev_info(diag->dev, "disp_rsc_diag: v3 hw init done (id=0x%08x br0=0x%x seq=0x%x)\n",
		 id, br0, seq_off);
	return 0;
}

static void disp_rsc_reset_mode_0_1(struct qcom_disp_rsc_diag *diag)
{
	u32 seq_busy = 0, cur_mode = 0;

	disp_rsc_read32(diag->drv_base, diag->drv_size, DISP_RSC_SEQ_BUSY_OFF, &seq_busy);
	disp_rsc_read32(diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_STAT2_OFF, &cur_mode);
	if (seq_busy && (cur_mode == 0 || cur_mode == 1)) {
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F1_CVAL_HI_OFF, 0xffffff);
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F1_CVAL_LO_OFF, 0xffffffff);
		wmb();
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F1_CVAL_HI_OFF, 0);
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F1_CVAL_LO_OFF, 0);
		wmb();
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F0_CVAL_HI_OFF, 0xffffff);
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F0_CVAL_LO_OFF, 0xffffffff);
		wmb();
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F0_CVAL_HI_OFF, 0);
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F0_CVAL_LO_OFF, 0);
		wmb();
	}
}

static int disp_rsc_mode2_exit_raw(struct qcom_disp_rsc_diag *diag)
{
	u32 reg = 0;
	int count, rc = -EBUSY;

	disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, &reg);
	reg &= ~(BIT(8) | BIT(0));
	disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, reg);
	disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F1_CVAL_LO_OFF, 0x0);
	disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F1_CVAL_HI_OFF, 0x0);
	disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_CTRL_OFF, &reg);
	reg &= ~BIT(3);
	disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_CTRL_OFF, reg);
	wmb();

	for (count = DISP_RSC_MAX_CHECK_LOOPS; count > 0; count--) {
		disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_PWR_CTRL_OFF, &reg);
		if (!(reg & DISP_WRAP_PWR_CTRL_MODE2_BIT)) {
			rc = 0;
			break;
		}
		usleep_range(10, 100);
	}

	disp_rsc_write32(diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_MODES_EN_OFF, 0x3);
	disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, &reg);
	reg &= ~(BIT(0) | BIT(8));
	disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, reg);
	wmb();

	disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_PWR_CTRL_OFF,
			&diag->last_pwr_ctrl_post_put);
	disp_rsc_read32(diag->drv_base, diag->drv_size, DISP_RSC_SEQ_PC_OFF,
			&diag->last_seq_pc);
	return rc;
}

static int disp_rsc_mode2_enter_raw(struct qcom_disp_rsc_diag *diag)
{
	u32 reg = 0;
	int i, count, rc = -EBUSY;

	disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL2_OFF, &reg);
	reg &= ~(BIT(0) | BIT(1) | BIT(2));
	disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL2_OFF, reg);
	disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, &reg);
	reg &= ~(BIT(0) | BIT(8));
	disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, reg);
	wmb();
	reg |= BIT(8);
	disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, reg);
	wmb();

	disp_rsc_write32(diag->drv_base, diag->drv_size, DISP_RSC_SOLVER_MODES_EN_OFF, 0x7);

	for (i = 0; i <= DISP_RSC_MAX_MODE2_TRY; i++) {
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F0_CVAL_HI_OFF, 0xffffffff);
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_F0_CVAL_LO_OFF, 0xffffffff);
		disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_CTRL_OFF, &reg);
		reg |= BIT(3) | BIT(0);
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_CTRL_OFF, reg);
		disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL2_OFF, &reg);
		reg &= ~BIT(3);
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL2_OFF, reg);
		wmb();

		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, BIT(0) | BIT(1));
		wmb();
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, BIT(0) | BIT(9));
		wmb();

		rc = -EBUSY;
		for (count = DISP_RSC_MAX_CHECK_LOOPS; count > 0; count--) {
			disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_PWR_CTRL_OFF, &reg);
			if (reg & DISP_WRAP_PWR_CTRL_MODE2_BIT) {
				rc = 0;
				break;
			}
			usleep_range(50, 100);
		}
		if (!rc)
			break;

		disp_rsc_read32(diag->drv_base, diag->drv_size, DISP_RSC_SEQ_PC_OFF, &diag->last_seq_pc);
		dev_warn(diag->dev, "disp_rsc_diag: mode2 try %d failed (pc=0x%x pwr_ctrl=0x%x)\n",
			 i, diag->last_seq_pc, reg);
		if (i != DISP_RSC_MAX_MODE2_TRY)
			disp_rsc_reset_mode_0_1(diag);
	}

	disp_rsc_read32(diag->wrap_base, diag->wrap_size, DISP_WRAP_PWR_CTRL_OFF,
			&diag->last_pwr_ctrl_pre_put);
	disp_rsc_read32(diag->drv_base, diag->drv_size, DISP_RSC_SEQ_PC_OFF,
			&diag->last_seq_pc);

	if (!rc) {
		disp_rsc_write32(diag->wrap_base, diag->wrap_size, DISP_WRAP_OVR_CTRL_OFF, BIT(0) | BIT(8));
		wmb();
	} else {
		disp_rsc_mode2_exit_raw(diag);
	}
	return rc;
}

struct disp_rsc_bcm_zero {
	const char *name;
	u32 data;
};

static const struct disp_rsc_bcm_zero disp_rsc_bcm_zeros[] = {
	{ "MC0", 0x40000000U }, /* VCD 0 commit */
	{ "SH0", 0x40000000U }, /* VCD 1 commit */
	{ "MM0", 0x00000000U }, /* VCD 4 */
	{ "MM1", 0x00000000U }, /* VCD 4 */
	{ "MM2", 0x40000000U }, /* VCD 4 commit */
	{ "ALC", 0x40000000U }, /* VCD 10 commit */
	{ "ACV", 0x40000000U }, /* VCD 11 commit */
};

static void disp_rsc_tcs_offsets(struct qcom_disp_rsc_diag *diag,
				 u32 *cmd_stride, u32 *off_wfc, u32 *off_ctl,
				 u32 *off_sts, u32 *off_en, u32 *off_msgid,
				 u32 *off_addr, u32 *off_data, u32 *off_csts)
{
	u32 id = 0, major;

	disp_rsc_read32(diag->drv_base, diag->drv_size, DISP_RSC_ID_OFF, &id);
	major = (id >> 16) & 0xff;
	if (major >= 3) {
		*cmd_stride = 24;
		*off_wfc = 0x20;
		*off_ctl = 0x24;
		*off_sts = 0x28;
		*off_en = 0x2c;
		*off_msgid = 0x34;
		*off_addr = 0x38;
		*off_data = 0x3c;
		*off_csts = 0x40;
	} else {
		*cmd_stride = 20;
		*off_wfc = 0x10;
		*off_ctl = 0x14;
		*off_sts = 0x18;
		*off_en = 0x1c;
		*off_msgid = 0x30;
		*off_addr = 0x34;
		*off_data = 0x38;
		*off_csts = 0x3c;
	}
}

static int disp_rsc_program_sleep_tcs_zeros(struct qcom_disp_rsc_diag *diag,
					    bool enable)
{
	u32 cmd_stride, off_wfc, off_ctl, off_sts, off_en;
	u32 off_msgid, off_addr, off_data, off_csts;
	u32 base = DISP_RSC_TCS_BASE_OFF; /* TCS[0] = SLEEP_TCS */
	u32 sts = 0, en_mask = 0;
	unsigned int i, n = 0;
	int loops;

	if (!diag->drv_base)
		return -ENODEV;

	disp_rsc_tcs_offsets(diag, &cmd_stride, &off_wfc, &off_ctl, &off_sts,
			     &off_en, &off_msgid, &off_addr, &off_data,
			     &off_csts);

	for (loops = 200; loops > 0; loops--) {
		disp_rsc_read32(diag->drv_base, diag->drv_size, base + off_sts, &sts);
		if (sts & BIT(0))
			break;
		udelay(5);
	}
	if (!(sts & BIT(0))) {
		dev_warn(diag->dev, "disp_rsc_diag: TCS[0] busy (sts=0x%08x)\n", sts);
		return -EBUSY;
	}

	disp_rsc_write32(diag->drv_base, diag->drv_size, base + off_en, 0);
	disp_rsc_write32(diag->drv_base, diag->drv_size, base + off_wfc, 0);
	disp_rsc_write32(diag->drv_base, diag->drv_size, base + off_ctl, 0);
	wmb();

	if (!enable)
		return 0;

	for (i = 0; i < ARRAY_SIZE(disp_rsc_bcm_zeros); i++) {
		u32 addr = cmd_db_read_addr(disp_rsc_bcm_zeros[i].name);
		u32 cbase;

		if (!addr) {
			dev_warn(diag->dev, "disp_rsc_diag: missing cmd-db addr for %s\n",
				 disp_rsc_bcm_zeros[i].name);
			continue;
		}
		cbase = base + n * cmd_stride;
		/* CMD_MSGID_WRITE (BIT(16)) | CMD_MSGID_LEN (8); sleep TCS has no RESP_REQ */
		disp_rsc_write32(diag->drv_base, diag->drv_size, cbase + off_msgid, 0x00010008U);
		disp_rsc_write32(diag->drv_base, diag->drv_size, cbase + off_addr, addr);
		disp_rsc_write32(diag->drv_base, diag->drv_size, cbase + off_data,
				 disp_rsc_bcm_zeros[i].data);
		en_mask |= BIT(n);
		n++;
	}

	wmb();
	disp_rsc_write32(diag->drv_base, diag->drv_size, base + off_wfc, 0);
	disp_rsc_write32(diag->drv_base, diag->drv_size, base + off_en, en_mask);
	wmb();
	dev_dbg(diag->dev, "disp_rsc: sleep TCS[0] programmed n=%u en=0x%x\n",
		n, en_mask);
	return 0;
}

static int disp_rsc_enter_mode2_locked(struct qcom_disp_rsc_diag *diag,
				       const char *tag)
{
	int ret;

	if (diag->in_mode2)
		return 0;

	ret = disp_rsc_power_get(diag, true, tag);
	if (ret) {
		diag->last_rc = ret;
		return ret;
	}

	if (!diag->hw_inited)
		ret = disp_rsc_hw_init_v3(diag);
	if (!ret)
		ret = disp_rsc_program_sleep_tcs_zeros(diag,
						       READ_ONCE(diag->clear_disp_bcm));
	if (!ret)
		ret = disp_rsc_mode2_enter_raw(diag);

	disp_rsc_power_put(diag, true);
	diag->last_pwr_ctrl_post_put = 0;

	if (!ret) {
		diag->in_mode2 = true;
		diag->enter_cnt++;
	}
	diag->last_rc = ret;
	dev_dbg(diag->dev,
		"disp_rsc: %s rc=%d pwr_pre=0x%08x pwr_post=0x%08x pc=0x%x cnt=%u\n",
		 tag, ret, diag->last_pwr_ctrl_pre_put,
		 diag->last_pwr_ctrl_post_put, diag->last_seq_pc,
		 diag->enter_cnt);
	return ret;
}

static int disp_rsc_exit_mode2_locked(struct qcom_disp_rsc_diag *diag,
				      const char *tag)
{
	int ret;

	/* Always hold MMCX + MDSS_GDSC + RSCC clocks before touching RSCC MMIO. */
	ret = disp_rsc_power_get(diag, false, tag);
	if (!ret) {
		ret = disp_rsc_mode2_exit_raw(diag);
		disp_rsc_power_put(diag, false);
	}

	if (!ret) {
		diag->in_mode2 = false;
		diag->exit_cnt++;
	} else {
		dev_warn(diag->dev,
			 "disp_rsc: %s mode2 exit failed: rc=%d pwr_post=0x%08x pc=0x%x\n",
			 tag, ret, diag->last_pwr_ctrl_post_put, diag->last_seq_pc);
	}
	diag->last_rc = ret;
	dev_dbg(diag->dev,
		"disp_rsc: %s rc=%d pwr_post=0x%08x pc=0x%x in_mode2=%d cnt=%u\n",
		 tag, ret, diag->last_pwr_ctrl_post_put, diag->last_seq_pc,
		 diag->in_mode2 ? 1 : 0, diag->exit_cnt);
	return ret;
}

static int qcom_disp_rsc_mode2_show(struct seq_file *s, void *unused)
{
	struct qcom_disp_rsc_diag *diag = s->private;

	mutex_lock(&diag->lock);
	seq_printf(s, "auto_s2idle=%d hw_inited=%d in_mode2=%d mdss_suspended=%d enter_cnt=%u exit_cnt=%u last_rc=%d pwr_ctrl_pre=0x%08x pwr_ctrl_post=0x%08x seq_pc=0x%08x\n",
		   diag->auto_s2idle ? 1 : 0, diag->hw_inited ? 1 : 0,
		   diag->in_mode2 ? 1 : 0,
		   pm_runtime_suspended(&diag->mdss_pdev->dev) ? 1 : 0,
		   diag->enter_cnt, diag->exit_cnt, diag->last_rc,
		   diag->last_pwr_ctrl_pre_put, diag->last_pwr_ctrl_post_put,
		   diag->last_seq_pc);
	mutex_unlock(&diag->lock);
	return 0;
}

static int qcom_disp_rsc_mode2_open(struct inode *inode, struct file *file)
{
	return single_open(file, qcom_disp_rsc_mode2_show, inode->i_private);
}

static ssize_t qcom_disp_rsc_mode2_write(struct file *file,
					 const char __user *ubuf,
					 size_t count, loff_t *ppos)
{
	struct seq_file *sf = file->private_data;
	struct qcom_disp_rsc_diag *diag = sf->private;
	char cmd[32];
	size_t len = min(count, sizeof(cmd) - 1);
	int ret = 0;

	if (copy_from_user(cmd, ubuf, len))
		return -EFAULT;
	cmd[len] = '\0';
	strim(cmd);

	mutex_lock(&diag->lock);
	if (!strcmp(cmd, "init")) {
		ret = disp_rsc_power_get(diag, false, "manual_init");
		if (!ret) {
			ret = disp_rsc_hw_init_v3(diag);
			disp_rsc_power_put(diag, false);
		}
		diag->last_rc = ret;
	} else if (!strcmp(cmd, "enter")) {
		if (!pm_runtime_suspended(&diag->mdss_pdev->dev)) {
			ret = -EBUSY;
			diag->last_rc = ret;
			goto out_unlock;
		}
		ret = disp_rsc_enter_mode2_locked(diag, "manual_enter");
	} else if (!strcmp(cmd, "exit")) {
		ret = disp_rsc_exit_mode2_locked(diag, "manual_exit");
	} else {
		ret = -EINVAL;
	}

out_unlock:
	mutex_unlock(&diag->lock);
	return ret ? ret : count;
}

static const struct file_operations qcom_disp_rsc_mode2_fops = {
	.open = qcom_disp_rsc_mode2_open,
	.read = seq_read,
	.write = qcom_disp_rsc_mode2_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static int qcom_disp_rsc_diag_suspend_late(struct device *dev)
{
	struct qcom_disp_rsc_diag *diag = dev_get_drvdata(dev);

	if (!diag || !READ_ONCE(diag->auto_s2idle))
		return 0;
	if (!pm_runtime_suspended(&diag->mdss_pdev->dev))
		return 0;

	mutex_lock(&diag->lock);
	disp_rsc_enter_mode2_locked(diag, "suspend_late");
	mutex_unlock(&diag->lock);
	return 0;
}

static int qcom_disp_rsc_diag_resume_early(struct device *dev)
{
	struct qcom_disp_rsc_diag *diag = dev_get_drvdata(dev);

	if (!diag)
		return 0;

	mutex_lock(&diag->lock);
	if (diag->in_mode2)
		disp_rsc_exit_mode2_locked(diag, "resume_early");
	mutex_unlock(&diag->lock);
	return 0;
}

static const struct dev_pm_ops qcom_disp_rsc_diag_pm_ops = {
	.suspend_late = qcom_disp_rsc_diag_suspend_late,
	.resume_early = qcom_disp_rsc_diag_resume_early,
};

static void qcom_disp_rsc_put_mdss(void *data)
{
	put_device(data);
}

static void qcom_disp_rsc_detach_gdsc(void *data)
{
	dev_pm_domain_detach(data, true);
}

static void qcom_disp_rsc_del_link(void *data)
{
	device_link_del(data);
}

static int qcom_disp_rsc_diag_probe(struct platform_device *pdev)
{
	struct qcom_disp_rsc_diag *diag;
	struct device_node *mdss_np;
	struct platform_device *mdss_pdev;
	struct device_link *link;
	struct resource *res;
	int ret;

	mdss_np = of_parse_phandle(pdev->dev.of_node, "qcom,mdss", 0);
	if (!mdss_np)
		return -ENODEV;

	mdss_pdev = of_find_device_by_node(mdss_np);
	of_node_put(mdss_np);
	if (!mdss_pdev)
		return -EPROBE_DEFER;

	ret = devm_add_action_or_reset(&pdev->dev, qcom_disp_rsc_put_mdss,
				       &mdss_pdev->dev);
	if (ret)
		return ret;

	if (!pm_runtime_enabled(&mdss_pdev->dev))
		return -EPROBE_DEFER;

	diag = devm_kzalloc(&pdev->dev, sizeof(*diag), GFP_KERNEL);
	if (!diag)
		return -ENOMEM;

	diag->dev = &pdev->dev;
	diag->mdss_pdev = mdss_pdev;
	mutex_init(&diag->lock);

	diag->gdsc_dev = dev_pm_domain_attach_by_name(&pdev->dev, "mdss");
	if (IS_ERR_OR_NULL(diag->gdsc_dev))
		return dev_err_probe(&pdev->dev,
				     diag->gdsc_dev ? PTR_ERR(diag->gdsc_dev) : -ENODEV,
				     "failed to attach mdss_gdsc power domain\n");

	ret = devm_add_action_or_reset(&pdev->dev, qcom_disp_rsc_detach_gdsc,
				       diag->gdsc_dev);
	if (ret)
		return ret;

	link = device_link_add(&pdev->dev, diag->gdsc_dev, DL_FLAG_STATELESS);
	if (!link)
		return -ENODEV;
	ret = devm_add_action_or_reset(&pdev->dev, qcom_disp_rsc_del_link, link);
	if (ret)
		return ret;

	diag->mmcx_dev = dev_pm_domain_attach_by_name(&pdev->dev, "mmcx");
	if (IS_ERR_OR_NULL(diag->mmcx_dev)) {
		if (IS_ERR(diag->mmcx_dev) && PTR_ERR(diag->mmcx_dev) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		dev_warn(&pdev->dev, "disp_rsc: mmcx power domain unavailable (%ld)\n",
			 diag->mmcx_dev ? PTR_ERR(diag->mmcx_dev) : -ENODEV);
		diag->mmcx_dev = NULL;
	} else {
		ret = devm_add_action_or_reset(&pdev->dev, qcom_disp_rsc_detach_gdsc,
					       diag->mmcx_dev);
		if (ret)
			return ret;

		link = device_link_add(&pdev->dev, diag->mmcx_dev, DL_FLAG_STATELESS);
		if (!link)
			return -ENODEV;
		ret = devm_add_action_or_reset(&pdev->dev, qcom_disp_rsc_del_link, link);
		if (ret)
			return ret;
	}

	link = device_link_add(&pdev->dev, &mdss_pdev->dev, DL_FLAG_STATELESS);
	if (!link)
		return -ENODEV;
	ret = devm_add_action_or_reset(&pdev->dev, qcom_disp_rsc_del_link, link);
	if (ret)
		return ret;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "drv");
	if (!res)
		return -ENODEV;
	diag->drv_base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(diag->drv_base))
		return PTR_ERR(diag->drv_base);
	diag->drv_size = resource_size(res);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "wrapper");
	if (res) {
		diag->wrap_base = devm_ioremap_resource(&pdev->dev, res);
		if (IS_ERR(diag->wrap_base))
			return PTR_ERR(diag->wrap_base);
		diag->wrap_size = resource_size(res);
	}

	{
		static const char * const rscc_names[] = {
			"gdsc_clk", "iface_clk", "vsync_clk",
		};
		static const char * const mdss_names[] = {
			"mdss_ahb", "mdss_mdp", "disp_hf_axi", "disp_sf_axi",
		};
		int i;

		diag->num_clks = ARRAY_SIZE(rscc_names);
		diag->clks = devm_kcalloc(&pdev->dev, diag->num_clks,
					  sizeof(*diag->clks), GFP_KERNEL);
		if (!diag->clks)
			return -ENOMEM;
		for (i = 0; i < diag->num_clks; i++)
			diag->clks[i].id = rscc_names[i];
		ret = devm_clk_bulk_get(&pdev->dev, diag->num_clks, diag->clks);
		if (ret)
			return dev_err_probe(&pdev->dev, ret,
					     "failed to get disp_rsc diag clocks\n");

		diag->num_mdss_clks = ARRAY_SIZE(mdss_names);
		diag->mdss_clks = devm_kcalloc(&pdev->dev, diag->num_mdss_clks,
					       sizeof(*diag->mdss_clks), GFP_KERNEL);
		if (!diag->mdss_clks)
			return -ENOMEM;
		for (i = 0; i < diag->num_mdss_clks; i++)
			diag->mdss_clks[i].id = mdss_names[i];
		ret = devm_clk_bulk_get(&pdev->dev, diag->num_mdss_clks,
					diag->mdss_clks);
		if (ret)
			return dev_err_probe(&pdev->dev, ret,
					     "failed to get disp_rsc mdss handshake clocks\n");
	}

	diag->dbg_dir = debugfs_create_dir("disp_rsc_diag", NULL);
	if (!IS_ERR_OR_NULL(diag->dbg_dir)) {
		debugfs_create_file("status", 0400, diag->dbg_dir, diag,
				    &qcom_disp_rsc_diag_fops);
		debugfs_create_file("mode2", 0600, diag->dbg_dir, diag,
				    &qcom_disp_rsc_mode2_fops);
		debugfs_create_bool("auto_s2idle", 0600, diag->dbg_dir,
				    &diag->auto_s2idle);
		debugfs_create_bool("clear_disp_bcm", 0600, diag->dbg_dir,
				    &diag->clear_disp_bcm);
	}

	diag->auto_s2idle = true;
	diag->clear_disp_bcm = true;
	platform_set_drvdata(pdev, diag);
	dev_info(&pdev->dev, "disp_rsc mode2 bound (clks=%d mdss_clks=%d auto_s2idle=1 clear_disp_bcm=1)\n",
		 diag->num_clks, diag->num_mdss_clks);

	return 0;
}

static void qcom_disp_rsc_diag_remove(struct platform_device *pdev)
{
	struct qcom_disp_rsc_diag *diag = platform_get_drvdata(pdev);

	if (diag)
		debugfs_remove_recursive(diag->dbg_dir);
}

static const struct of_device_id qcom_disp_rsc_diag_table[] = {
	{ .compatible = "qcom,sm8250-disp-rsc-diag" },
	{ }
};

static struct platform_driver qcom_disp_rsc_diag_driver = {
	.probe = qcom_disp_rsc_diag_probe,
	.remove = qcom_disp_rsc_diag_remove,
	.driver = {
		.name = "qcom_disp_rsc_diag",
		.of_match_table = qcom_disp_rsc_diag_table,
		.pm = pm_sleep_ptr(&qcom_disp_rsc_diag_pm_ops),
	},
};
static int __init qcom_stats_init(void)
{
	int ret;

	ret = platform_driver_register(&qcom_stats);
	if (ret)
		return ret;

	ret = platform_driver_register(&qcom_disp_rsc_diag_driver);
	if (ret) {
		platform_driver_unregister(&qcom_stats);
		return ret;
	}

	return 0;
}
late_initcall(qcom_stats_init);

static void __exit qcom_stats_exit(void)
{
	platform_driver_unregister(&qcom_disp_rsc_diag_driver);
	platform_driver_unregister(&qcom_stats);
}
module_exit(qcom_stats_exit)

MODULE_DESCRIPTION("Qualcomm Technologies, Inc. (QTI) Stats driver");
MODULE_LICENSE("GPL v2");
