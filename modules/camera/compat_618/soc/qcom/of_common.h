/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAM_COMPAT_618_OF_COMMON_H_
#define _CAM_COMPAT_618_OF_COMMON_H_
#include <linux/of.h>

static inline int of_fdt_get_ddrtype(void)
{
	struct device_node *mem;
	u32 ddr_type = 0;

	mem = of_find_node_by_path("/memory");
	if (mem) {
		int ret = of_property_read_u32(mem, "ddr_device_type", &ddr_type);
		of_node_put(mem);
		if (!ret && ddr_type)
			return ddr_type;
	}
	/* SM8250 OnePlus 8T (kebab) uses LPDDR4X (DDR_TYPE_LPDDR4X = 7) */
	return 7;
}
#endif
