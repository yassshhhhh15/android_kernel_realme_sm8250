/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SOC_OPLUS_SM8250_PROJECT_H_
#define _SOC_OPLUS_SM8250_PROJECT_H_

#include <linux/of.h>

static inline u32 oplus_sm8250_dt_project_id(void)
{
	struct device_node *root;
	u32 project = 0;

	root = of_find_node_by_path("/");
	if (!root)
		return 0;

	if (of_property_read_u32(root, "oplus,project-id", &project) || !project)
		of_property_read_u32(root, "oplus,dtsi_no", &project);
	of_node_put(root);

	return project;
}

#endif /* _SOC_OPLUS_SM8250_PROJECT_H_ */
