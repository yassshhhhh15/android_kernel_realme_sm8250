/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/bitfield.h>

#include "qseecom-legacy-scm.h"

bool sm8250_qseecom_scm_ready(void)
{
	return of_machine_is_compatible("qcom,sm8250") &&
	       qcom_scm_is_available() && __get_convention() == SMC_CONVENTION_ARM_64;
}

int sm8250_qseecom_scm_call(u32 id, struct scm_desc *request, bool retry_busy)
{
	struct qcom_scm_desc desc = {
		.owner = FIELD_GET(GENMASK(29, 24), id),
		.svc = FIELD_GET(GENMASK(15, 8), id),
		.cmd = FIELD_GET(GENMASK(7, 0), id),
	};
	struct qcom_scm_res res = {};
	int ret;

	if (!request)
		return -EINVAL;
	memset(request->ret, 0, sizeof(request->ret));
	if (!sm8250_qseecom_scm_ready())
		return -ENODEV;
	if (id & (GENMASK(31, 30) | GENMASK(23, 16)))
		return -EINVAL;
	if (desc.owner != QSEECOM_TZ_OWNER_SIP &&
	    desc.owner != QSEECOM_TZ_OWNER_TZ_APPS &&
	    desc.owner != QSEECOM_TZ_OWNER_QSEE_OS)
		return -EINVAL;
	if ((request->arginfo & 0xf) > ARRAY_SIZE(desc.args))
		return -EINVAL;

	might_sleep();
	desc.arginfo = request->arginfo;
	static_assert(sizeof(desc.args) == sizeof(request->args));
	memcpy(desc.args, request->args, sizeof(desc.args));
	ret = __scm_smc_call_opts(__scm->dev, &desc, SMC_CONVENTION_ARM_64,
				  &res, false, retry_busy);
	/* Keep the firmware result words separate from the transport errno. */
	static_assert(sizeof(res.result) == sizeof(request->ret));
	memcpy(request->ret, res.result, sizeof(request->ret));
	return ret;
}
