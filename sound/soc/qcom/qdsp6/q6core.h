/* SPDX-License-Identifier: GPL-2.0 */

#ifndef __Q6CORE_H__
#define __Q6CORE_H__

struct q6core_svc_api_info {
	uint32_t service_id;
	uint32_t api_version;
	uint32_t api_branch_version;
};

#define AVCS_API_VERSION_V5		5
#define AMDB_MODULE_TYPE_GENERIC	0
#define AMDB_MODULE_TYPE_DECODER	1
#define AMDB_MODULE_TYPE_ENCODER	2
#define AMDB_MODULE_TYPE_CONVERTER	3
#define AMDB_MODULE_TYPE_PACKETIZER	4
#define AMDB_MODULE_TYPE_DEPACKETIZER	5

struct avcs_load_unload_modules_sec_payload {
	uint32_t module_type;
	uint32_t id1;
	uint32_t id2;
	uint32_t handle_lsw;
	uint32_t handle_msw;
} __packed;

struct avcs_load_unload_modules_payload {
	uint32_t num_modules;
	struct avcs_load_unload_modules_sec_payload load_unload_info[];
} __packed;

bool q6core_is_adsp_ready(void);
int q6core_get_svc_api_info(int svc_id, struct q6core_svc_api_info *ainfo);
int q6core_avcs_load_unload_modules(
		struct avcs_load_unload_modules_payload *payload, bool load);
int q6core_register_topologies(u64 addr, u32 map_size, u32 size);

#endif /* __Q6CORE_H__ */
