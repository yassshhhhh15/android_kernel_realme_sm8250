/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAM_FORCE_COMPAT_618_H_
#define _CAM_FORCE_COMPAT_618_H_

#include <linux/types.h>
#include <linux/string.h>
#include <linux/time.h>
#include <linux/time64.h>
#include <linux/ktime.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_runtime.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/of.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/iommu.h>
#include <linux/err.h>
#include <linux/fcntl.h>
#include <linux/io.h>

#ifndef strlcpy
#define strlcpy(dst, src, size) strscpy((dst), (src), (size))
#endif

#ifndef _CAM_COMPAT_STRUCT_TIMEVAL
#define _CAM_COMPAT_STRUCT_TIMEVAL
struct timeval {
	long tv_sec;
	long tv_usec;
};
struct timespec {
	long tv_sec;
	long tv_nsec;
};

static inline struct timespec ktime_to_timespec(const ktime_t kt)
{
	struct timespec64 ts64 = ktime_to_timespec64(kt);
	struct timespec ts = { .tv_sec = (long)ts64.tv_sec, .tv_nsec = ts64.tv_nsec };
	return ts;
}

static inline void getnstimeofday(struct timespec *ts)
{
	struct timespec64 ts64;
	ktime_get_real_ts64(&ts64);
	ts->tv_sec = (long)ts64.tv_sec;
	ts->tv_nsec = ts64.tv_nsec;
}
#endif

#ifndef _CAM_COMPAT_STRUCT_GPIO
#define _CAM_COMPAT_STRUCT_GPIO
struct gpio {
	unsigned int gpio;
	unsigned long flags;
	const char *label;
};

static inline int gpio_request_array(const struct gpio *array, size_t num)
{
	int i, err;

	for (i = 0; i < num; i++, array++) {
		err = gpio_request_one(array->gpio, array->flags, array->label);
		if (err)
			goto err_free;
	}
	return 0;
err_free:
	while (i--)
		gpio_free((--array)->gpio);
	return err;
}

static inline void gpio_free_array(const struct gpio *array, size_t num)
{
	while (num--)
		gpio_free((array++)->gpio);
}

static inline int of_gpio_count(struct device_node *np)
{
	return of_count_phandle_with_args(np, "gpios", "#gpio-cells");
}

static inline int of_get_gpio(struct device_node *np, int index)
{
	struct of_phandle_args args;
	struct gpio_device *gdev;
	int ret;

	ret = of_parse_phandle_with_args(np, "gpios", "#gpio-cells",
					 index, &args);
	if (ret)
		return ret;
	gdev = gpio_device_find_by_fwnode(of_fwnode_handle(args.np));
	of_node_put(args.np);
	if (!gdev)
		return -EPROBE_DEFER;
	ret = gpio_device_get_base(gdev) + args.args[0];
	gpio_device_put(gdev);
	return ret;
}
#endif

#ifndef VFL_TYPE_GRABBER
#define VFL_TYPE_GRABBER VFL_TYPE_VIDEO
#endif

#ifndef V4L2_SUBDEV_NAME_SIZE
#define V4L2_SUBDEV_NAME_SIZE 32
#endif

#ifndef DMA_ATTR_DELAYED_UNMAP
#define DMA_ATTR_DELAYED_UNMAP 0
#endif

#ifndef kzfree
#define kzfree(p) kfree_sensitive(p)
#endif

#ifndef rtc_time_to_tm
#define rtc_time_to_tm(t, tm) rtc_time64_to_tm((time64_t)(t), (tm))
#endif

#ifndef writel_relaxed_no_log
#define writel_relaxed_no_log(v, c) writel_relaxed((v), (c))
#endif

#ifndef readl_relaxed_no_log
#define readl_relaxed_no_log(c) readl_relaxed((c))
#endif

#endif /* _CAM_FORCE_COMPAT_618_H_ */
