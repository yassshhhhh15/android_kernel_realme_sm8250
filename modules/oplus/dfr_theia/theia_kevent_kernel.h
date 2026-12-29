/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#ifndef __THEIA_KEVENT_KERNEL_H_
#define __THEIA_KEVENT_KERNEL_H_

#include <linux/types.h>

#define MAX_PAYLOAD_TAG_SIZE		128
#define MAX_PAYLOAD_EVENTID_SIZE	128
#define MAX_PAYLOAD_DATASIZE		1024

#define THEIA_OK			0

/* generic netlink family metadata */
#define THEIA_FAMILY_VERSION		1
#define THEIA_FAMILY_NAME		"theia_monitor"

enum theia_attr_type {
	THEIA_ATTR_TYPE_UNDEFINED,
	/* uplink, theia_kevent_packet.data: string */
	THEIA_ATTR_TYPE_COMMON_STRING,
	/* uplink, DCS logmap format */
	THEIA_ATTR_TYPE_DCS_MSG,
	THEIA_ATTR_TYPE_SEND_EVENT,
	__THEIA_ATTR_TYPE_MAX
};

#define THEIA_ATTR_TYPE_MAX (__THEIA_ATTR_TYPE_MAX - 1)

enum {
	THEIA_CMD_UNSPEC,
	THEIA_CMD_DOWNLINK,
	THEIA_CMD_UPLINK,
	__THEIA_CMD_MAX
};

#define THEIA_CMD_MAX (__THEIA_CMD_MAX - 1)

#define THEIA_KEVENT_MODULE		"theia_kevent"

struct theia_kevent_packet {
	int type;
	char tag[MAX_PAYLOAD_TAG_SIZE];
	char event_id[MAX_PAYLOAD_EVENTID_SIZE];
	size_t len;
	unsigned char data[];
} __packed;

int theia_kevent_module_init(void);
void theia_kevent_module_exit(void);
void SendTheiaKevent(int type, const char *log_tag, const char *event_id,
		     const char *payload);
void SendDcsTheiaKevent(const char *log_tag, const char *event_id,
			const char *logmap);

#endif /* __THEIA_KEVENT_KERNEL_H_ */
