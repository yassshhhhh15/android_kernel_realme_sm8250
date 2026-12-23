/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2015, 2018, 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 */
#ifndef __MDM_DBG_H__
#define __MDM_DBG_H__

static bool debug_init_done;

static inline bool dbg_check_cmd_mask(unsigned int cmd)
{
	return false;
}

static inline bool dbg_check_notify_mask(unsigned int notify)
{
	return false;
}

static inline int mdm_dbg_eng_init(void)
{
	return 0;
}

static inline void mdm_dbg_eng_exit(void)
{
}

static inline int register_dbg_req_eng(struct esoc_clink *clink)
{
	return 0;
}

static inline void unregister_dbg_req_eng(struct esoc_clink *clink)
{
}

static inline bool mdm_dbg_stall_cmd(unsigned int cmd)
{
	if (debug_init_done)
		return dbg_check_cmd_mask(cmd);
	return false;
}

static inline bool mdm_dbg_stall_notify(unsigned int notify)
{
	if (debug_init_done)
		return dbg_check_notify_mask(notify);
	return false;
}

#endif
