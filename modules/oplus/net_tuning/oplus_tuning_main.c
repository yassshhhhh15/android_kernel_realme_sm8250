// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS network tuning umbrella module for SM8250 Linux 6.18.
 *
 * Copyright (C) 2022-2026 Oplus. All rights reserved.
 */

#include <linux/module.h>

#include "oplus_kernel_common/oplus_kernel_common.h"
#include "oplus_tcp_syn/oplus_tcp_syn.h"
#include "oplus_tcp_congest_control/oplus_tcp_congest_control.h"
#include "oplus_dev_check/oplus_dev_check.h"

static int __init oplus_kernel_tuning_init(void)
{
	int ret;

	ret = oplus_tuning_tcpsyn_init();
	if (ret < 0)
		return ret;

	ret = oplus_tcp_congest_control_init();
	if (ret < 0)
		goto err_tcpsyn;

	ret = oplus_dev_check_init();
	if (ret < 0)
		goto err_cc;

	return 0;

err_cc:
	oplus_tcp_congest_control_fini();
err_tcpsyn:
	oplus_tuning_tcpsyn_fini();
	return ret;
}

static void __exit oplus_kernel_tuning_fini(void)
{
	oplus_dev_check_fini();
	oplus_tcp_congest_control_fini();
	oplus_tuning_tcpsyn_fini();
}

module_init(oplus_kernel_tuning_init);
module_exit(oplus_kernel_tuning_fini);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS network tuning module");
