// SPDX-License-Identifier: GPL-2.0-only
/*
 * Board-agnostic power-supply backed BCL/SOC thermal sensor bridge for
 * Qualcomm SM8250 ThermalHAL 2.0 (exposes pm8150b-ibat-lvl0 and soc zones).
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/thermal.h>

enum qcom_bcl_psy_sensor_id {
	BCL_PSY_IBAT = 0,
	BCL_PSY_SOC,
	BCL_PSY_MAX,
};

struct qcom_bcl_psy_sensor {
	enum qcom_bcl_psy_sensor_id id;
	struct thermal_zone_device *tzd;
};

struct qcom_bcl_psy {
	struct qcom_bcl_psy_sensor sensors[BCL_PSY_MAX];
};

static int qcom_bcl_psy_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct qcom_bcl_psy_sensor *sensor = thermal_zone_device_priv(tz);
	struct power_supply *psy;
	union power_supply_propval val = { 0 };
	int ret;

	if (!sensor || !temp)
		return -EINVAL;

	psy = power_supply_get_by_name("battery");
	if (!psy) {
		*temp = (sensor->id == BCL_PSY_SOC) ? 50 : 0;
		return 0;
	}

	switch (sensor->id) {
	case BCL_PSY_IBAT:
		ret = power_supply_get_property(psy,
						POWER_SUPPLY_PROP_CURRENT_NOW,
						&val);
		/* Discharge current in mA (negative uA -> positive mA). */
		if (!ret && val.intval < 0)
			*temp = -(val.intval / 1000);
		else
			*temp = 0;
		break;
	case BCL_PSY_SOC:
		ret = power_supply_get_property(psy,
						POWER_SUPPLY_PROP_CAPACITY,
						&val);
		if (!ret)
			*temp = clamp_t(int, val.intval, 0, 100);
		else
			*temp = 50;
		break;
	default:
		power_supply_put(psy);
		return -EINVAL;
	}

	power_supply_put(psy);
	return 0;
}

static const struct thermal_zone_device_ops qcom_bcl_psy_ops = {
	.get_temp = qcom_bcl_psy_get_temp,
};

static int qcom_bcl_psy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_bcl_psy *bcl;
	int i;

	bcl = devm_kzalloc(dev, sizeof(*bcl), GFP_KERNEL);
	if (!bcl)
		return -ENOMEM;

	for (i = 0; i < BCL_PSY_MAX; i++) {
		struct thermal_zone_device *tzd;

		bcl->sensors[i].id = i;
		tzd = devm_thermal_of_zone_register(dev, i, &bcl->sensors[i],
						    &qcom_bcl_psy_ops);
		if (IS_ERR(tzd)) {
			if (PTR_ERR(tzd) == -ENODEV)
				continue;
			return dev_err_probe(dev, PTR_ERR(tzd),
					     "failed to register BCL PSY zone %d\n",
					     i);
		}
		bcl->sensors[i].tzd = tzd;
	}

	platform_set_drvdata(pdev, bcl);
	return 0;
}

static const struct of_device_id qcom_bcl_psy_of_match[] = {
	{ .compatible = "qcom,bcl-psy-thermal" },
	{ },
};
MODULE_DEVICE_TABLE(of, qcom_bcl_psy_of_match);

static struct platform_driver qcom_bcl_psy_driver = {
	.driver = {
		.name = "qcom-bcl-psy-thermal",
		.of_match_table = qcom_bcl_psy_of_match,
	},
	.probe = qcom_bcl_psy_probe,
};
module_platform_driver(qcom_bcl_psy_driver);

MODULE_DESCRIPTION("Qualcomm power-supply backed BCL/SOC thermal sensor bridge");
MODULE_LICENSE("GPL");
