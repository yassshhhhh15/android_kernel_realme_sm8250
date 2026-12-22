// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 multi-device SSC board configuration (SMEM 130, 6792B),
 * sensor LDO rails, and /dev/sensors slow-timer ioctl bridge.
 */

#include <clocksource/arm_arch_timer.h>
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/remoteproc.h>
#include <linux/soc/qcom/smem.h>
#include <linux/uaccess.h>

#define DSPS_READ_SLOW_TIMER	_IOR('d', 3, unsigned int *)
#define DSPS_READ_SLOW_TIMER32	_IOR('d', 3, u32)

#define SMEM_SENSOR		130
#define SSC_USE_REGISTRY	0xff
#define SM8250_SSC_SOFT_MAG_LEN	18

struct sm8250_sensor_hw {
	u8 name, bus, direction, irq;
	s32 reg[10];
	s32 parameter[25];
	s32 feature[10];
};

struct sm8250_sensor_info {
	s32 magic;
	struct {
		s32 id;
		struct sm8250_sensor_hw hw[3];
	} sensor[11];
	struct {
		s32 id;
		s32 parameter[15];
		s32 feature[5];
	} algorithm[8];
};

static_assert(sizeof(struct sm8250_sensor_hw) == 184);
static_assert(offsetof(struct sm8250_sensor_info, sensor[0].hw[0]) == 8);
static_assert(offsetof(struct sm8250_sensor_info, algorithm) == 6120);
static_assert(sizeof(struct sm8250_sensor_info) == 6792);

/* Project 19805 (OnePlus 8T / kebab) stock dtbo_3.dts oplus,sensor-devinfo. */
static const struct sm8250_sensor_info kebab_19805_board = {
	.sensor[0] = {
		.id = 0, /* OPLUS_ACCEL */
		.hw[0] = {
			.name = 0x08, /* BMI260 */
			.bus = SSC_USE_REGISTRY,
			.direction = 4,
			.irq = SSC_USE_REGISTRY,
		},
	},
	.sensor[2] = {
		.id = 2, /* OPLUS_MAG */
		.hw[0] = {
			.name = 1, /* AKM09918 */
			.bus = SSC_USE_REGISTRY,
			.direction = 4,
			.irq = SSC_USE_REGISTRY,
			.parameter = {
				10000, 0, 0, 0, 0, 0,
				0, 0, 10000, 0, 0, 0,
				0, 0, 0, 0, 10000, 0,
			},
		},
		.hw[1] = {
			.name = 2, /* MMC5603 */
			.bus = SSC_USE_REGISTRY,
			.direction = 1,
			.irq = SSC_USE_REGISTRY,
			.parameter = {
				0x26d5, 0, 0x400, 0, 0x164, 0,
				0x89, 0, 0x249f, 0, 0x260, 0,
				0x66, 0, 0x1ef, 0, 0x2ccf, 0,
			},
		},
	},
	.sensor[3] = {
		.id = 3, /* OPLUS_LIGHT */
		.hw[0] = {
			.name = 1, /* STK3A5X */
			.bus = 5,
			.direction = SSC_USE_REGISTRY,
			.irq = 0x88,
			.parameter[6] = 1001, /* gold-reset-scale */
			.feature = {
				2,    /* als-type = UNDER_LCD */
				1,    /* is-unit-device */
				0,    /* is-als-dri */
				0x1d2,/* als-factor = 466 */
				0,    /* is_als_initialed */
				0x0a, /* als_buffer_length = 10 */
				1057, /* normalization_value */
			},
		},
	},
	.sensor[4] = {
		.id = 4, /* OPLUS_PROXIMITY */
		.hw[0] = {
			.name = 1, /* STK3A5X */
			.bus = 5,
			.direction = SSC_USE_REGISTRY,
			.irq = 0x88,
			.reg = { 4, 0x01, 0x32, 0x03, 0x80 },
			.feature = {
				1,     /* ps-type */
				0xa28, /* ps_saturation = 2600 */
				0,     /* is_need_close_pd */
			},
		},
	},
	.sensor[5] = {
		.id = 5, /* OPLUS_SAR */
		.hw[0] = {
			.name = 1, /* SX9324 */
			.bus = SSC_USE_REGISTRY,
			.direction = SSC_USE_REGISTRY,
			.irq = SSC_USE_REGISTRY,
			.parameter = {
				0x10, 0x16, 0x24, 0x5f, 0x26, 0x00,
				0x27, 0x5f, 0x28, 0x37, 0x29, 0x1f,
				0x2a, 0x3d, 0x36, 0x24, 0x37, 0x24,
			},
		},
	},
	.sensor[7] = {
		.id = 7, /* OPLUS_CCT_REAR */
		.hw[0] = {
			.name = 1, /* CCT_TCS3408 */
			.bus = SSC_USE_REGISTRY,
			.direction = SSC_USE_REGISTRY,
			.irq = SSC_USE_REGISTRY,
			.parameter[0] = 4, /* para-matrix */
			.feature[0] = 0,   /* decoupled-driver */
		},
	},
	.sensor[8] = {
		.id = 8, /* OPLUS_BAROMETER */
		.hw[0] = {
			.name = 2, /* BMP380 */
			.bus = SSC_USE_REGISTRY,
			.direction = SSC_USE_REGISTRY,
			.irq = SSC_USE_REGISTRY,
		},
	},
	.sensor[9] = {
		.id = 9, /* OPLUS_SARS */
		.hw[0] = {
			.name = 1, /* SX9324 */
			.bus = SSC_USE_REGISTRY,
			.direction = SSC_USE_REGISTRY,
			.irq = SSC_USE_REGISTRY,
			.parameter = {
				0x23, 0x00, 0x24, 0x5f, 0x26, 0x00,
				0x27, 0x5f, 0x28, 0x3d, 0x29, 0x1f,
				0x2a, 0x37, 0x36, 0x32, 0x37, 0x24,
			},
		},
	},
	.algorithm[0] = {
		.id = 0, /* OPLUS_PICKUP_DETECT */
		.parameter = { 0 },
		.feature = { 1 },
	},
	.algorithm[1] = {
		.id = 1, /* OPLUS_LUX_AOD */
		.parameter = { 0x0c, 0x32, 1 },
	},
	.algorithm[3] = {
		.id = 3, /* OPLUS_FP_DISPLAY */
		.parameter = { 0 },
	},
	.algorithm[4] = {
		.id = 4, /* OPLUS_FREE_FALL */
	},
};

/* Project 20061 (OPPO Find X3 / PEDM00) stock DTBO oplus,sensor-devinfo. */
static const struct sm8250_sensor_info findx3_20061_board = {
	.sensor[0] = {
		.id = 0, /* OPLUS_ACCEL */
		.hw[0] = {
			.name = 0x10,
			.bus = SSC_USE_REGISTRY,
			.direction = 7,
			.irq = SSC_USE_REGISTRY,
		},
		.hw[1] = {
			.name = 0x20,
			.bus = SSC_USE_REGISTRY,
			.direction = 7,
			.irq = SSC_USE_REGISTRY,
			.feature = { 1 }, /* use-sois */
		},
	},
	.sensor[2] = {
		.id = 2, /* OPLUS_MAG */
		.hw[0] = {
			.name = 1, /* AKM09918 */
			.bus = SSC_USE_REGISTRY,
			.direction = 2,
			.irq = SSC_USE_REGISTRY,
			.parameter = {
				10000, 0, 0, 0, 0, 0,
				0, 0, 10000, 0, 0, 0,
				0, 0, 0, 0, 10000, 0,
			},
		},
		.hw[1] = {
			.name = 2, /* MMC5603 */
			.bus = SSC_USE_REGISTRY,
			.direction = 1,
			.irq = SSC_USE_REGISTRY,
			.parameter = {
				0x26b8, 0, 0x51a, 0, 0xae, 0,
				0x392, 0, 0x2661, 0, 0x1bc, 1,
				0x150, 0, 0x1e2, 1, 0x2e7b, 0,
			},
		},
	},
	.sensor[3] = {
		.id = 3, /* OPLUS_LIGHT */
		.hw[0] = {
			.name = 0,
			.bus = SSC_USE_REGISTRY,
			.direction = SSC_USE_REGISTRY,
			.irq = SSC_USE_REGISTRY,
			.feature = {
				1,    /* als-type */
				0,    /* is-unit-device */
				0,    /* is-als-dri */
				0x6e, /* als-factor = 110 */
				0,    /* is_als_initialed */
				0x0a, /* als_buffer_length = 10 */
			},
		},
	},
	.sensor[4] = {
		.id = 4, /* OPLUS_PROXIMITY */
		.hw[0] = {
			.name = 1,
			.bus = 5,
			.direction = SSC_USE_REGISTRY,
			.irq = 0x81,
			.reg = { 4, 0x01, 0x31, 0xdb, 0x00 },
			.feature = { 1 }, /* ps-type */
		},
	},
	.sensor[6] = {
		.id = 6, /* OPLUS_CCT */
		.hw[0] = {
			.name = 1,
			.bus = 5,
			.direction = SSC_USE_REGISTRY,
			.irq = SSC_USE_REGISTRY,
			.feature = {
				1,    /* decoupled-driver */
				7,    /* publish-sensors */
				0,    /* is-ch-dri */
				0x19, /* timer-size = 25 */
				2,    /* fac-cali-sensor */
			},
		},
	},
	.sensor[7] = {
		.id = 7, /* OPLUS_CCT_REAR */
		.hw[0] = {
			.name = 1,
			.bus = 4,
			.direction = SSC_USE_REGISTRY,
			.irq = SSC_USE_REGISTRY,
			.parameter[4] = 0x20, /* first-again = 32 */
			.feature = {
				1,    /* decoupled-driver */
				7,    /* publish-sensors */
				0,    /* is-ch-dri */
				0x19, /* timer-size = 25 */
				2,    /* fac-cali-sensor */
			},
		},
	},
	.algorithm[0] = {
		.id = 0, /* OPLUS_PICKUP_DETECT */
		.parameter = { 0 },
		.feature = { 1 },
	},
	.algorithm[1] = {
		.id = 1, /* OPLUS_LUX_AOD */
		.parameter = { 0x0c, 0x32, 0 },
	},
	.algorithm[3] = {
		.id = 3, /* OPLUS_FP_DISPLAY */
		.parameter = { 0 },
	},
	.algorithm[4] = {
		.id = 4, /* OPLUS_FREE_FALL */
	},
};

/* Project 21623 (realme GT Neo 3T / RMX3371) stock dtbo oplus,sensor-devinfo. */
static const struct sm8250_sensor_info rmx3371_21623_board = {
	.sensor[0] = {
		.id = 0, /* OPLUS_ACCEL */
		.hw[0] = {
			.name = 0x40,
			.bus = SSC_USE_REGISTRY,
			.direction = 3,
			.irq = SSC_USE_REGISTRY,
		},
		.hw[1] = {
			.name = 0x04,
			.bus = SSC_USE_REGISTRY,
			.direction = 3,
			.irq = SSC_USE_REGISTRY,
		},
	},
	.sensor[2] = {
		.id = 2, /* OPLUS_MAG */
		.hw[0] = {
			.name = 1,
			.bus = SSC_USE_REGISTRY,
			.direction = 5,
			.irq = SSC_USE_REGISTRY,
			.parameter = {
				0x29a0, 0, 0xd1, 0, 0xb6, 1,
				0x11e, 0, 0x24ae, 0, 0x137, 1,
				0x161, 0, 0x55, 0, 0x28e4, 0,
			},
		},
		.hw[1] = {
			.name = 2,
			.bus = SSC_USE_REGISTRY,
			.direction = 5,
			.irq = SSC_USE_REGISTRY,
			.parameter = {
				0x270b, 0, 0x10c, 1, 0xb9, 1,
				0x30, 1, 0x2326, 0, 0x133, 1,
				0xc3, 1, 0x9e, 1, 0x26cc, 0,
			},
		},
	},
	.sensor[3] = {
		.id = 3, /* OPLUS_LIGHT */
		.hw[0] = {
			.name = 0x10,
			.bus = 5,
			.direction = SSC_USE_REGISTRY,
			.irq = 0x81,
			.parameter[6] = 1001, /* gold-reset-scale, parser default */
			.feature = {
				1,	/* als-type */
				1,	/* is-unit-device */
				0,	/* is-als-dri */
				0x6e,	/* als-factor */
				0,	/* is_als_initialed */
				0x0a,	/* als_buffer_length */
				1057,	/* normalization_value, parser default */
			},
		},
	},
	.sensor[4] = {
		.id = 4, /* OPLUS_PROXIMITY */
		.hw[0] = {
			.name = 0x10,
			.bus = 5,
			.direction = SSC_USE_REGISTRY,
			.irq = 0x81,
			.parameter = {
				300, 400,	/* low_step, high_step */
				700, 900,	/* low_limit, high_limit */
				500, 700,	/* dirty_low_step, dirty_high_step */
				1800, 2000,	/* ps_dirty_limit, ps_ir_limit */
				0, 0x73a,	/* ps_adjust_min, ps_adjust_max */
				5,		/* sampling_count */
				400, 100, 2000,	/* step_max, step_min, step_div */
				70,		/* anti_shake_delta */
				5000,		/* dynamic_cali_max */
				1000,		/* raw2offset_radio */
				60000,		/* offset_max */
				0, 0xfffe,	/* offset_range_min, offset_range_max */
				2000,		/* force_cali_limit */
				30,		/* cali_jitter_limit */
				3000,		/* cal_offset_margin */
			},
			.feature = { 1 }, /* ps-type */
		},
	},
	.sensor[7] = {
		.id = 7, /* OPLUS_CCT_REAR */
		.hw[0] = {
			.name = 1,
			.bus = 4,
			.direction = SSC_USE_REGISTRY,
			.irq = SSC_USE_REGISTRY,
			.parameter[0] = 3, /* para-matrix */
			.feature = {
				0,	/* decoupled-driver */
				7,	/* publish-sensors */
				0,	/* is-ch-dri */
				0x19,	/* timer-size */
				2,	/* fac-cali-sensor */
			},
		},
	},
	.algorithm[0] = {
		.id = 0, /* OPLUS_PICKUP_DETECT */
		.parameter = { 0 },
		.feature = { 1 },
	},
	.algorithm[1] = {
		.id = 1, /* OPLUS_LUX_AOD */
		.parameter = { 0x0c, 0x32, 0 },
	},
	.algorithm[3] = {
		.id = 3, /* OPLUS_FP_DISPLAY */
		.parameter = { 0 },
	},
	.algorithm[4] = {
		.id = 4, /* OPLUS_FREE_FALL */
	},
};

struct sm8250_ssc_ctx {
	struct regulator *vdd;
	struct regulator *vddio;
	bool vdd_enabled;
	bool vddio_enabled;
};

struct sm8250_ssc_board_entry {
	u32 project_id;
	const struct sm8250_sensor_info *info;
};

static const struct sm8250_ssc_board_entry sm8250_ssc_boards[] = {
	{ .project_id = 19805, .info = &kebab_19805_board },
	{ .project_id = 20061, .info = &findx3_20061_board },
	{ .project_id = 21623, .info = &rmx3371_21623_board },
	{ .project_id = 21733, .info = &rmx3371_21623_board },
};

static const struct sm8250_sensor_info *sm8250_ssc_lookup_board(struct device *dev, u32 *out_proj)
{
	u32 proj = 0;
	size_t i;

	if (of_property_read_u32(dev->of_node, "oplus,project-id", &proj) &&
	    of_property_read_u32(of_root, "oplus,dtsi_no", &proj))
		return NULL;

	for (i = 0; i < ARRAY_SIZE(sm8250_ssc_boards); i++) {
		if (sm8250_ssc_boards[i].project_id == proj) {
			if (out_proj)
				*out_proj = proj;
			return sm8250_ssc_boards[i].info;
		}
	}
	dev_warn(dev, "sm8250_ssc: no SMEM_SENSOR table registered for project %u\n", proj);
	return NULL;
}

static int sm8250_ssc_populate_smem(struct device *dev)
{
	const struct sm8250_sensor_info *board;
	struct sm8250_sensor_info *info;
	struct device_node *node;
	struct rproc *slpi = NULL;
	u32 soft_mag[SM8250_SSC_SOFT_MAG_LEN];
	size_t size = 0;
	u32 proj = 0;
	int ret = 0;

	board = sm8250_ssc_lookup_board(dev, &proj);
	if (!board)
		return -ENOENT;

	node = of_find_compatible_node(NULL, NULL, "qcom,sm8250-slpi-pas");
	if (node) {
		slpi = rproc_get_by_phandle(node->phandle);
		of_node_put(node);
	}

	if (slpi) {
		mutex_lock(&slpi->lock);
		if (slpi->state != RPROC_OFFLINE) {
			dev_warn(dev, "SLPI already running; skipping SMEM 130 write\n");
			ret = -EBUSY;
			goto out_unlock;
		}
	}

	ret = qcom_smem_alloc(QCOM_SMEM_HOST_ANY, SMEM_SENSOR, sizeof(*info));
	if (ret < 0 && ret != -EEXIST) {
		dev_err(dev, "qcom_smem_alloc(SMEM_SENSOR) failed: %d\n", ret);
		goto out_unlock;
	}

	info = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_SENSOR, &size);
	if (IS_ERR(info)) {
		ret = PTR_ERR(info);
		goto out_unlock;
	}

	if (size != sizeof(*info)) {
		dev_err(dev, "unexpected SMEM_SENSOR size %zu (expected %zu)\n",
			size, sizeof(*info));
		ret = -EMSGSIZE;
		goto out_unlock;
	}

	memcpy(info, board, sizeof(*info));
	/* A region variant can bring its own values for the second compass. */
	if (!of_property_read_u32_array(dev->of_node, "oplus,soft-mag-parameter",
					soft_mag, ARRAY_SIZE(soft_mag)))
		memcpy(info->sensor[2].hw[1].parameter, soft_mag,
		       sizeof(soft_mag));
	wmb();
	dev_info(dev, "sm8250_ssc: populated SMEM_SENSOR(130) %zu bytes for project %u before SLPI boot\n",
		 size, proj);
	ret = 0;

out_unlock:
	if (slpi) {
		mutex_unlock(&slpi->lock);
		rproc_put(slpi);
	}
	return ret;
}

static long sm8250_ssc_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	if (cmd != DSPS_READ_SLOW_TIMER && cmd != DSPS_READ_SLOW_TIMER32)
		return -ENOTTY;

	return put_user((u32)div_u64(arch_timer_read_counter() << 4, 0x249f),
			(u32 __user *)arg);
}

static const struct file_operations sm8250_ssc_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = sm8250_ssc_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice sm8250_ssc_miscdev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "sensors",
	.mode = 0660,
	.fops = &sm8250_ssc_fops,
};

static int sm8250_ssc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sm8250_ssc_ctx *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->vdd = devm_regulator_get_optional(dev, "vdd");
	if (IS_ERR(ctx->vdd)) {
		ret = PTR_ERR(ctx->vdd);
		if (ret == -EPROBE_DEFER)
			return ret;
		ctx->vdd = NULL;
	}

	ctx->vddio = devm_regulator_get_optional(dev, "vddio");
	if (IS_ERR(ctx->vddio)) {
		ret = PTR_ERR(ctx->vddio);
		if (ret == -EPROBE_DEFER)
			return ret;
		ctx->vddio = NULL;
	}

	if (ctx->vdd) {
		ret = regulator_enable(ctx->vdd);
		if (ret) {
			dev_err(dev, "failed to enable sensor vdd: %d\n", ret);
			return ret;
		}
		ctx->vdd_enabled = true;
		msleep(10);
	}

	if (ctx->vddio) {
		ret = regulator_enable(ctx->vddio);
		if (ret) {
			dev_err(dev, "failed to enable sensor vddio: %d\n", ret);
			goto err_disable_vdd;
		}
		ctx->vddio_enabled = true;
	}

	ret = sm8250_ssc_populate_smem(dev);
	if (ret == -EPROBE_DEFER)
		goto err_disable_vddio;
	if (ret)
		dev_warn(dev, "sm8250_ssc: SMEM_SENSOR setup returned %d\n", ret);

	ret = misc_register(&sm8250_ssc_miscdev);
	if (ret) {
		dev_err(dev, "failed to register /dev/sensors: %d\n", ret);
		goto err_disable_vddio;
	}

	platform_set_drvdata(pdev, ctx);
	dev_info(dev, "sm8250_ssc: registered /dev/sensors (vdd=%d uV, vddio=%d uV)\n",
		 ctx->vdd ? regulator_get_voltage(ctx->vdd) : 0,
		 ctx->vddio ? regulator_get_voltage(ctx->vddio) : 0);
	return 0;

err_disable_vddio:
	if (ctx->vddio_enabled)
		regulator_disable(ctx->vddio);
err_disable_vdd:
	if (ctx->vdd_enabled)
		regulator_disable(ctx->vdd);
	return ret;
}

static void sm8250_ssc_remove(struct platform_device *pdev)
{
	struct sm8250_ssc_ctx *ctx = platform_get_drvdata(pdev);

	misc_deregister(&sm8250_ssc_miscdev);
	if (ctx && ctx->vddio_enabled)
		regulator_disable(ctx->vddio);
	if (ctx && ctx->vdd_enabled)
		regulator_disable(ctx->vdd);
}

static const struct of_device_id sm8250_ssc_of_match[] = {
	{ .compatible = "oplus,sm8250-ssc" },
	{ .compatible = "oneplus,kebab-ssc" },
	{ }
};
MODULE_DEVICE_TABLE(of, sm8250_ssc_of_match);

static struct platform_driver sm8250_ssc_driver = {
	.probe = sm8250_ssc_probe,
	.remove = sm8250_ssc_remove,
	.driver = {
		.name = "sm8250-ssc",
		.of_match_table = sm8250_ssc_of_match,
	},
};
module_platform_driver(sm8250_ssc_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("SM8250 OPLUS SSC sensor board info, rails, and slow timer");
