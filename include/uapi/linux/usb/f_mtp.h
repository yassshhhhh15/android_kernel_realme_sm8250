/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Gadget Function Driver for MTP
 *
 * Copyright (C) 2010 Google, Inc.
 * Author: Mike Lockwood <lockwood@android.com>
 */

#ifndef _UAPI_LINUX_USB_F_MTP_H
#define _UAPI_LINUX_USB_F_MTP_H

#include <linux/ioctl.h>
#include <linux/types.h>

struct mtp_file_range {
	int fd;
	loff_t offset;
	int64_t length;
	uint16_t command;
	uint32_t transaction_id;
};

struct mtp_event {
	size_t length;
	void *data;
};

#define MTP_SEND_FILE              _IOW('M', 0, struct mtp_file_range)
#define MTP_RECEIVE_FILE           _IOW('M', 1, struct mtp_file_range)
#define MTP_SEND_EVENT             _IOW('M', 3, struct mtp_event)
#define MTP_SEND_FILE_WITH_HEADER  _IOW('M', 4, struct mtp_file_range)

#endif /* _UAPI_LINUX_USB_F_MTP_H */
