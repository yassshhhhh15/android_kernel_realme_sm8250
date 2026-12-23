/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAM_UAPI_COMPAT_H
#define CAM_UAPI_COMPAT_H

#include <linux/build_bug.h>
#include <media/cam_isp.h>
#include <media/cam_req_mgr.h>

enum cam_uapi_profile {
	CAM_UAPI_NATIVE_515,
	CAM_UAPI_OPPO_419,
	CAM_UAPI_ONEPLUS_419,
};

extern enum cam_uapi_profile cam_uapi_profile;
int cam_uapi_init(void);

static inline bool cam_uapi_legacy(void)
{
	return cam_uapi_profile != CAM_UAPI_NATIVE_515;
}

static inline u32 cam_uapi_legacy_req_base(void)
{
	return cam_uapi_profile == CAM_UAPI_OPPO_419 ? 0x109 : 0x114;
}

struct cam_419_isp_dev_cap {
	__u32 hw_type;
	__u32 reserved;
	struct cam_hw_version hw_version;
};

struct cam_419_isp_cap {
	struct cam_iommu_handle device_iommu;
	struct cam_iommu_handle cdm_iommu;
	__s32 num_dev;
	__u32 reserved;
	struct cam_419_isp_dev_cap dev_caps[5];
};

struct cam_419_link_v2 {
	__s32 session_hdl;
	__u32 num_devices;
	__s32 dev_hdls[128];
	__s32 link_hdl;
};

struct cam_419_ver_info {
	__u32 version;
	union {
		struct cam_req_mgr_link_info link_info_v1;
		struct cam_419_link_v2 link_info_v2;
	} u;
};

struct cam_419_link_control {
	__s32 ops;
	__s32 session_hdl;
	__s32 num_links;
	__s32 reserved;
	__s32 link_hdls[2];
};

struct cam_419_error_msg {
	__u32 error_type;
	__u32 request_id;
	__s32 device_hdl;
	__s32 link_hdl;
	__u64 resource_size;
};

struct cam_419_message {
	__s32 session_hdl;
	__s32 reserved;
	union {
		struct cam_419_error_msg err_msg;
		struct cam_req_mgr_frame_msg frame_msg;
	} u;
};

struct cam_419_flash_cap {
	__u32 slot_info;
	__u32 max_current_flash[3];
	__u32 max_duration_flash[3];
	__u32 max_current_torch[3];
} __packed;

struct cam_419_flash_rer {
	__u32 count;
	__u8 opcode;
	__u8 cmd_type;
	__u16 num_iteration;
	__u32 led_on_delay_ms;
	__u32 led_off_delay_ms;
	__u32 led_current_ma[3];
} __packed;

struct cam_419_flash_on_off {
	__u32 count;
	__u8 opcode;
	__u8 cmd_type;
	__u16 reserved;
	__u32 led_current_ma[3];
} __packed;

struct cam_419_eeprom_write {
	__u32 cam_id;
	__u32 baseAddr;
	__u32 calibDataSize;
	__u32 isWRP;
	__u32 WRPaddr;
	__u8 calibData[1689];
} __packed;

struct cam_419_csiphy_info {
	__u16 lane_mask;
	__u16 lane_assign;
	__u8 csiphy_3phase;
	__u8 combo_mode;
	__u8 lane_cnt;
	__u8 secure_mode;
	__u64 settle_time;
	__u64 data_rate;
} __packed;

static inline void cam_uapi_check_layout(void)
{
	BUILD_BUG_ON(sizeof(struct cam_419_csiphy_info) != 24);
	BUILD_BUG_ON(sizeof(struct cam_419_isp_dev_cap) != 24);
	BUILD_BUG_ON(offsetof(struct cam_419_isp_dev_cap, reserved) != 4);
	BUILD_BUG_ON(offsetof(struct cam_419_isp_dev_cap, hw_version) != 8);
	BUILD_BUG_ON(sizeof(struct cam_419_isp_cap) != 144);
	BUILD_BUG_ON(offsetof(struct cam_419_isp_cap, dev_caps) != 24);
	BUILD_BUG_ON(sizeof(struct cam_isp_query_cap_cmd) != 216);
	BUILD_BUG_ON(offsetof(struct cam_isp_query_cap_cmd, dev_caps) != 24);
	BUILD_BUG_ON(sizeof(struct cam_acquire_hw_cmd_v1) != 32);
	BUILD_BUG_ON(sizeof(struct cam_acquire_hw_cmd_v2) != 120);
	BUILD_BUG_ON(offsetof(struct cam_acquire_hw_cmd_v1, resource_hdl) != 24);
	BUILD_BUG_ON(offsetof(struct cam_acquire_hw_cmd_v2, hw_info) != 32);
	BUILD_BUG_ON(sizeof(struct cam_419_link_v2) != 524);
	BUILD_BUG_ON(offsetof(struct cam_419_link_v2, dev_hdls) != 8);
	BUILD_BUG_ON(offsetof(struct cam_419_link_v2, link_hdl) != 520);
	BUILD_BUG_ON(sizeof(struct cam_419_ver_info) != 528);
	BUILD_BUG_ON(offsetof(struct cam_419_ver_info, u) != 4);
	BUILD_BUG_ON(sizeof(struct cam_419_link_control) != 24);
	BUILD_BUG_ON(offsetof(struct cam_419_link_control, link_hdls) != 16);
	BUILD_BUG_ON(sizeof(struct cam_419_message) != 48);
	BUILD_BUG_ON(offsetof(struct cam_419_message, u) != 8);
	BUILD_BUG_ON(offsetof(struct cam_419_message, u.err_msg.resource_size) != 24);
	BUILD_BUG_ON(sizeof(struct cam_419_flash_cap) != 40);
	BUILD_BUG_ON(offsetof(struct cam_419_flash_cap, max_duration_flash) != 16);
	BUILD_BUG_ON(offsetof(struct cam_419_flash_cap, max_current_torch) != 28);
	BUILD_BUG_ON(sizeof(struct cam_419_flash_rer) != 28);
	BUILD_BUG_ON(offsetof(struct cam_419_flash_rer, led_current_ma) != 16);
	BUILD_BUG_ON(sizeof(struct cam_419_flash_on_off) != 20);
	BUILD_BUG_ON(offsetof(struct cam_419_flash_on_off, led_current_ma) != 8);
	BUILD_BUG_ON(sizeof(struct cam_419_eeprom_write) != 1709);
	BUILD_BUG_ON(offsetof(struct cam_419_eeprom_write, calibData) != 20);
}

#endif
