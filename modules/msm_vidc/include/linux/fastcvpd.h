/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _VIDC_FASTCVPD_H_
#define _VIDC_FASTCVPD_H_
#include <linux/types.h>
#include <linux/errno.h>
static inline int fastcvpd_video_send_cmd_hfi_queue(phys_addr_t *p, u32 s) { return -ENODEV; }
static inline int fastcvpd_video_suspend(u32 flags) { return 0; }
static inline int fastcvpd_video_resume(u32 flags) { return 0; }
static inline int fastcvpd_video_shutdown(u32 flags) { return 0; }
#endif
