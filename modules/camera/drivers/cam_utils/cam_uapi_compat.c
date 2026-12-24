// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/of.h>
#include <soc/oplus/sm8250_project.h>
#include "cam_uapi_compat.h"

enum cam_uapi_profile cam_uapi_profile;
#ifndef OPLUS_DEFAULT_CAMERA_UAPI_PROFILE
#define OPLUS_DEFAULT_CAMERA_UAPI_PROFILE "auto"
#endif
static char *compat_profile = OPLUS_DEFAULT_CAMERA_UAPI_PROFILE;
module_param(compat_profile, charp, 0444);
MODULE_PARM_DESC(compat_profile, "auto, oppo_419, oneplus_419, or native_515");

int cam_uapi_init(void)
{
	struct device_node *root;
	const char *model;
	u32 project;

	cam_uapi_check_layout();
	if (!strcmp(compat_profile, "native_515"))
		return 0;
	if (!strcmp(compat_profile, "oppo_419")) {
		cam_uapi_profile = CAM_UAPI_OPPO_419;
		return 0;
	}
	if (!strcmp(compat_profile, "oneplus_419")) {
		cam_uapi_profile = CAM_UAPI_ONEPLUS_419;
		return 0;
	}
	if (strcmp(compat_profile, "auto"))
		return -EINVAL;

	cam_uapi_profile = CAM_UAPI_NATIVE_515;
	project = oplus_sm8250_dt_project_id();
	root = of_find_node_by_path("/");
	if (project == 20061 || project == 20062 ||
	    project == 21615 || project == 21619 ||
	    project == 21623 || project == 21733 ||
	    of_machine_is_compatible("oppo,pedm00") ||
	    of_machine_is_compatible("realme,rmx3366") ||
	    of_machine_is_compatible("realme,bitra") ||
	    (root && !of_property_read_string(root, "model", &model) &&
	     (strstr(model, "PEDM00") || strstr(model, "Find X3") ||
	      strstr(model, "RMX3366") || strstr(model, "RMX3370"))))
		cam_uapi_profile = CAM_UAPI_OPPO_419;
	else if (project == 19805 || project == 19811 ||
		 project == 19821 || project == 19855 ||
		 project == 20809 || project == 20828 ||
		 of_machine_is_compatible("oneplus,kebab") ||
		 of_machine_is_compatible("oneplus,lemonades") ||
		 of_machine_is_compatible("oneplus,instantnoodle") ||
		 of_machine_is_compatible("oneplus,instantnoodlep"))
		cam_uapi_profile = CAM_UAPI_ONEPLUS_419;
	else
		pr_warn("camera: auto UAPI profile unknown (project=%u), using native 5.15 ABI\n",
			project);
	of_node_put(root);
	pr_info("camera: selected UAPI profile %u (project=%u)\n",
		cam_uapi_profile, project);
	return 0;
}
