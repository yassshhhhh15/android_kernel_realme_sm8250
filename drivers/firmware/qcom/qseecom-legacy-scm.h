/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SM8250_QSEECOM_SCM_H
#define _SM8250_QSEECOM_SCM_H

#include <linux/types.h>

#define SCM_SVC_INFO		0x06
#define SCM_SVC_ES		0x10
#define SCM_SVC_MDTP		0x12
#define SCM_SVC_TZSCHEDULER	0xfc

#define SCM_SIP_FNID(s, c) (0x02000000U | (((s) & 0xff) << 8) | ((c) & 0xff))

#define SCM_ARGS_IMPL(num, a, b, c, d, e, f, g, h, i, j, ...) ( \
	(((a) & 0xff) << 4) | (((b) & 0xff) << 6) | (((c) & 0xff) << 8) | \
	(((d) & 0xff) << 10) | (((e) & 0xff) << 12) | (((f) & 0xff) << 14) | \
	(((g) & 0xff) << 16) | (((h) & 0xff) << 18) | (((i) & 0xff) << 20) | \
	(((j) & 0xff) << 22) | ((num) & 0xffff))
#define SCM_ARGS(...) SCM_ARGS_IMPL(__VA_ARGS__, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)

struct scm_desc {
	u32 arginfo;
	u64 args[10];
	u64 ret[3];
};

bool sm8250_qseecom_scm_ready(void);
int sm8250_qseecom_scm_call(u32 id, struct scm_desc *request, bool retry_busy);

#endif
