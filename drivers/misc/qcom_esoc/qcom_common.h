/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ESOC_QCOM_COMMON_H__
#define __ESOC_QCOM_COMMON_H__

#include <linux/errno.h>
#include <linux/regulator/consumer.h>
#include <linux/remoteproc.h>

struct reg_info {
	struct regulator *reg;
	int uV;
	int uA;
};

struct qcom_sysmon;

#if IS_ENABLED(CONFIG_QCOM_SYSMON)
struct qcom_sysmon *qcom_add_sysmon_subdev(struct rproc *rproc,
					   const char *name,
					   int ssctl_instance);
void qcom_remove_sysmon_subdev(struct qcom_sysmon *sysmon);
bool qcom_sysmon_shutdown_acked(struct qcom_sysmon *sysmon);
#else
static inline struct qcom_sysmon *qcom_add_sysmon_subdev(struct rproc *rproc,
							 const char *name,
							 int ssctl_instance)
{
	return NULL;
}

static inline void qcom_remove_sysmon_subdev(struct qcom_sysmon *sysmon)
{
}

static inline bool qcom_sysmon_shutdown_acked(struct qcom_sysmon *sysmon)
{
	return false;
}
#endif

static inline int qcom_sysmon_get_reason(struct qcom_sysmon *sysmon,
					 char *buf, size_t len)
{
	return -EOPNOTSUPP;
}

#endif
