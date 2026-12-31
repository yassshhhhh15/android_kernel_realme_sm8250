// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2011-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2018, Linaro Limited

#include <linux/slab.h>
#include <linux/wait.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/soc/qcom/apr.h>
#include "q6core.h"
#include "q6dsp-errno.h"

#define ADSP_STATE_READY_TIMEOUT_MS    3000
#define Q6_READY_TIMEOUT_MS 100
#define AVCS_CMD_ADSP_EVENT_GET_STATE		0x0001290C
#define AVCS_CMDRSP_ADSP_EVENT_GET_STATE	0x0001290D
#define AVCS_GET_VERSIONS       0x00012905
#define AVCS_GET_VERSIONS_RSP   0x00012906
#define AVCS_CMD_GET_FWK_VERSION	0x001292c
#define AVCS_CMDRSP_GET_FWK_VERSION	0x001292d
#define AVCS_CMD_REGISTER_TOPOLOGIES	0x00012923
#define AVCS_CMD_SHARED_MEM_MAP_REGIONS	0x00012924
#define AVCS_CMDRSP_SHARED_MEM_MAP_REGIONS	0x00012925
#define AVCS_CMD_SHARED_MEM_UNMAP_REGIONS	0x00012926
#define AVCS_CMD_DEREGISTER_TOPOLOGIES	0x0001292A
#define AVCS_MODE_DEREGISTER_ALL_CUSTOM_TOPOLOGIES	2
#define ADSP_MEMORY_MAP_SHMEM8_4K_POOL	3
#define AVCS_CMD_LOAD_MODULES		0x00012989
#define AVCS_CMD_UNLOAD_MODULES		0x0001298A
#define AVCS_CMD_RSP_LOAD_MODULES	0x0001298B

struct avcs_load_unload_modules_meminfo {
	uint32_t data_payload_addr_lsw;
	uint32_t data_payload_addr_msw;
	uint32_t mem_map_handle;
	uint32_t buffer_size;
} __packed;

struct avcs_cmd_shared_mem_map_regions {
	uint16_t mem_pool_id;
	uint16_t num_regions;
	uint32_t property_flag;
	uint32_t shm_addr_lsw;
	uint32_t shm_addr_msw;
	uint32_t mem_size_bytes;
} __packed;

struct avcs_cmd_register_topologies {
	uint32_t payload_addr_lsw;
	uint32_t payload_addr_msw;
	uint32_t mem_map_handle;
	uint32_t payload_size;
} __packed;

struct avcs_cmd_deregister_topologies {
	struct avcs_cmd_register_topologies mem;
	uint32_t mode;
} __packed;

struct avcs_svc_info {
	uint32_t service_id;
	uint32_t version;
} __packed;

struct avcs_cmdrsp_get_version {
	uint32_t build_id;
	uint32_t num_services;
	struct avcs_svc_info svc_api_info[];
} __packed;

/* for ADSP2.8 and above */
struct avcs_svc_api_info {
	uint32_t service_id;
	uint32_t api_version;
	uint32_t api_branch_version;
} __packed;

struct avcs_cmdrsp_get_fwk_version {
	uint32_t build_major_version;
	uint32_t build_minor_version;
	uint32_t build_branch_version;
	uint32_t build_subbranch_version;
	uint32_t num_services;
	struct avcs_svc_api_info svc_api_info[];
} __packed;

struct q6core {
	struct apr_device *adev;
	wait_queue_head_t wait;
	uint32_t avcs_state;
	struct mutex lock;
	bool resp_received;
	uint32_t num_services;
	struct avcs_cmdrsp_get_fwk_version *fwk_version;
	struct avcs_cmdrsp_get_version *svc_version;
	bool fwk_version_supported;
	bool get_state_supported;
	bool get_version_supported;
	bool is_version_requested;
	struct avcs_load_unload_modules_payload *mod_rsp;
	bool mod_resp_received;
	int mod_status;
	uint32_t mem_map_handle;
	uint32_t cmd_status;
};

static struct q6core *g_core;

static int q6core_callback(struct apr_device *adev, struct apr_resp_pkt *data)
{
	struct q6core *core = dev_get_drvdata(&adev->dev);
	struct aprv2_ibasic_rsp_result_t *result;
	struct apr_hdr *hdr = &data->hdr;

	result = data->payload;
	switch (hdr->opcode) {
	case APR_BASIC_RSP_RESULT:{
		result = data->payload;
		switch (result->opcode) {
		case AVCS_GET_VERSIONS:
			if (result->status == ADSP_EUNSUPPORTED)
				core->get_version_supported = false;
			core->resp_received = true;
			break;
		case AVCS_CMD_GET_FWK_VERSION:
			if (result->status == ADSP_EUNSUPPORTED)
				core->fwk_version_supported = false;
			core->resp_received = true;
			break;
		case AVCS_CMD_ADSP_EVENT_GET_STATE:
			if (result->status == ADSP_EUNSUPPORTED)
				core->get_state_supported = false;
			core->resp_received = true;
			break;
		case AVCS_CMD_REGISTER_TOPOLOGIES:
		case AVCS_CMD_SHARED_MEM_MAP_REGIONS:
		case AVCS_CMD_SHARED_MEM_UNMAP_REGIONS:
		case AVCS_CMD_DEREGISTER_TOPOLOGIES:
			core->cmd_status = result->status;
			core->resp_received = true;
			break;
		case AVCS_CMD_LOAD_MODULES:
		case AVCS_CMD_UNLOAD_MODULES:
			if (result->status) {
				dev_err(&adev->dev,
					"AVCS cmd 0x%x failed status 0x%x\n",
					result->opcode, result->status);
				core->mod_status = -EINVAL;
			} else {
				core->mod_status = 0;
			}
			core->mod_resp_received = true;
			break;
		}
		break;
	}
	case AVCS_CMDRSP_SHARED_MEM_MAP_REGIONS:
		if (data->payload_size < sizeof(uint32_t))
			return -EINVAL;
		core->mem_map_handle = *(uint32_t *)data->payload;
		core->cmd_status = 0;
		core->resp_received = true;
		break;
	case AVCS_CMD_RSP_LOAD_MODULES: {
		size_t expected;

		if (!core->mod_rsp)
			return -EINVAL;
		expected = struct_size(core->mod_rsp, load_unload_info,
				       core->mod_rsp->num_modules);
		if (data->payload_size != expected) {
			dev_err(&adev->dev,
				"AVCS_CMD_RSP_LOAD_MODULES size %u != %zu\n",
				data->payload_size, expected);
			core->mod_status = -EINVAL;
		} else {
			memcpy(core->mod_rsp, data->payload, data->payload_size);
			core->mod_status = 0;
		}
		core->mod_resp_received = true;
		break;
	}
	case AVCS_CMDRSP_GET_FWK_VERSION: {
		struct avcs_cmdrsp_get_fwk_version *fwk;

		fwk = data->payload;

		core->fwk_version = kmemdup(data->payload,
					    struct_size(fwk, svc_api_info,
							fwk->num_services),
					    GFP_ATOMIC);
		if (!core->fwk_version)
			return -ENOMEM;

		core->fwk_version_supported = true;
		core->resp_received = true;

		break;
	}
	case AVCS_GET_VERSIONS_RSP: {
		struct avcs_cmdrsp_get_version *v;

		v = data->payload;

		core->svc_version = kmemdup(data->payload,
					    struct_size(v, svc_api_info,
							v->num_services),
					    GFP_ATOMIC);
		if (!core->svc_version)
			return -ENOMEM;

		core->get_version_supported = true;
		core->resp_received = true;

		break;
	}
	case AVCS_CMDRSP_ADSP_EVENT_GET_STATE:
		core->get_state_supported = true;
		core->avcs_state = result->opcode;

		core->resp_received = true;
		break;
	default:
		dev_err(&adev->dev, "Message id from adsp core svc: 0x%x\n",
			hdr->opcode);
		break;
	}

	if (core->resp_received || core->mod_resp_received)
		wake_up(&core->wait);

	return 0;
}

static int q6core_get_fwk_versions(struct q6core *core)
{
	struct apr_device *adev = core->adev;
	struct apr_pkt pkt = { 0 };
	int rc;

	core->resp_received = false;
	pkt.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
				      APR_HDR_LEN(APR_HDR_SIZE), APR_PKT_VER);
	pkt.hdr.pkt_size = APR_HDR_SIZE;
	pkt.hdr.opcode = AVCS_CMD_GET_FWK_VERSION;

	rc = apr_send_pkt(adev, &pkt);
	if (rc < 0)
		return rc;

	rc = wait_event_timeout(core->wait, (core->resp_received),
				msecs_to_jiffies(Q6_READY_TIMEOUT_MS));
	if (rc > 0 && core->resp_received) {
		core->resp_received = false;

		if (!core->fwk_version_supported)
			return -ENOTSUPP;
		else
			return 0;
	}


	return rc;
}

static int q6core_get_svc_versions(struct q6core *core)
{
	struct apr_device *adev = core->adev;
	struct apr_pkt pkt = { 0 };
	int rc;

	core->resp_received = false;
	pkt.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
				      APR_HDR_LEN(APR_HDR_SIZE), APR_PKT_VER);
	pkt.hdr.pkt_size = APR_HDR_SIZE;
	pkt.hdr.opcode = AVCS_GET_VERSIONS;

	rc = apr_send_pkt(adev, &pkt);
	if (rc < 0)
		return rc;

	rc = wait_event_timeout(core->wait, (core->resp_received),
				msecs_to_jiffies(Q6_READY_TIMEOUT_MS));
	if (rc > 0 && core->resp_received) {
		core->resp_received = false;
		return 0;
	}

	return rc;
}

static bool __q6core_is_adsp_ready(struct q6core *core)
{
	struct apr_device *adev = core->adev;
	struct apr_pkt pkt = { 0 };
	int rc;

	core->get_state_supported = true;
	core->resp_received = false;

	pkt.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
				      APR_HDR_LEN(APR_HDR_SIZE), APR_PKT_VER);
	pkt.hdr.pkt_size = APR_HDR_SIZE;
	pkt.hdr.opcode = AVCS_CMD_ADSP_EVENT_GET_STATE;

	rc = apr_send_pkt(adev, &pkt);
	if (rc < 0)
		return false;

	rc = wait_event_timeout(core->wait, (core->resp_received),
				msecs_to_jiffies(Q6_READY_TIMEOUT_MS));
	if (rc > 0 && core->resp_received) {
		core->resp_received = false;

		/* assume that the adsp is up if it explicitly rejects this command */
		if (!core->get_state_supported || core->avcs_state)
			return true;
	}

	return false;
}

/**
 * q6core_get_svc_api_info() - Get version number of a service.
 *
 * @svc_id: service id of the service.
 * @ainfo: Valid struct pointer to fill svc api information.
 *
 * Return: zero on success and error code on failure or unsupported
 */
int q6core_get_svc_api_info(int svc_id, struct q6core_svc_api_info *ainfo)
{
	int i;
	int ret = -ENOTSUPP;

	if (!g_core || !ainfo)
		return 0;

	mutex_lock(&g_core->lock);
	if (!g_core->is_version_requested) {
		if (q6core_get_fwk_versions(g_core) == -ENOTSUPP)
			q6core_get_svc_versions(g_core);
		g_core->is_version_requested = true;
	}

	if (g_core->fwk_version_supported) {
		for (i = 0; i < g_core->fwk_version->num_services; i++) {
			struct avcs_svc_api_info *info;

			info = &g_core->fwk_version->svc_api_info[i];
			if (svc_id != info->service_id)
				continue;

			ainfo->api_version = info->api_version;
			ainfo->api_branch_version = info->api_branch_version;
			ret = 0;
			break;
		}
	} else if (g_core->get_version_supported) {
		for (i = 0; i < g_core->svc_version->num_services; i++) {
			struct avcs_svc_info *info;

			info = &g_core->svc_version->svc_api_info[i];
			if (svc_id != info->service_id)
				continue;

			ainfo->api_version = info->version;
			ainfo->api_branch_version = 0;
			ret = 0;
			break;
		}
	}

	mutex_unlock(&g_core->lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6core_get_svc_api_info);

/**
 * q6core_is_adsp_ready() - Get status of adsp
 *
 * Return: Will be an true if adsp is ready and false if not.
 */
bool q6core_is_adsp_ready(void)
{
	unsigned long  timeout;
	bool ret = false;

	if (!g_core)
		return false;

	mutex_lock(&g_core->lock);
	timeout = jiffies + msecs_to_jiffies(ADSP_STATE_READY_TIMEOUT_MS);
	for (;;) {
		if (__q6core_is_adsp_ready(g_core)) {
			ret = true;
			break;
		}

		if (!time_after(timeout, jiffies)) {
			ret = false;
			break;
		}
		msleep(20);
	}

	mutex_unlock(&g_core->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6core_is_adsp_ready);

int q6core_avcs_load_unload_modules(
		struct avcs_load_unload_modules_payload *payload, bool load)
{
	struct avcs_load_unload_modules_payload *rsp_payload = NULL;
	struct avcs_load_unload_modules_meminfo *meminfo;
	struct apr_pkt *pkt;
	size_t payload_size, pkt_size;
	void *p;
	int ret;

	if (!g_core || !payload || !payload->num_modules)
		return -EINVAL;

	payload_size = struct_size(payload, load_unload_info,
				   payload->num_modules);
	pkt_size = APR_HDR_SIZE + sizeof(*meminfo) + payload_size;

	p = kzalloc(pkt_size, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	if (load) {
		rsp_payload = kzalloc(payload_size, GFP_KERNEL);
		if (!rsp_payload) {
			kfree(p);
			return -ENOMEM;
		}
		rsp_payload->num_modules = payload->num_modules;
	}

	pkt = p;
	meminfo = p + APR_HDR_SIZE;
	memcpy(p + APR_HDR_SIZE + sizeof(*meminfo), payload, payload_size);

	pkt->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					   APR_HDR_LEN(APR_HDR_SIZE),
					   APR_PKT_VER);
	pkt->hdr.pkt_size = pkt_size;
	pkt->hdr.opcode = load ? AVCS_CMD_LOAD_MODULES : AVCS_CMD_UNLOAD_MODULES;
	meminfo->buffer_size = payload_size;

	mutex_lock(&g_core->lock);
	g_core->mod_rsp = rsp_payload;
	g_core->mod_resp_received = false;
	g_core->mod_status = 0;

	ret = apr_send_pkt(g_core->adev, pkt);
	if (ret < 0)
		goto done;

	ret = wait_event_timeout(g_core->wait, g_core->mod_resp_received,
				 msecs_to_jiffies(1000));
	if (!ret) {
		dev_err(&g_core->adev->dev,
			"AVCS %s modules timed out\n",
			load ? "load" : "unload");
		ret = -ETIMEDOUT;
		goto done;
	}

	ret = g_core->mod_status;
	if (!ret && load)
		memcpy(payload, rsp_payload, payload_size);

done:
	g_core->mod_rsp = NULL;
	mutex_unlock(&g_core->lock);
	kfree(rsp_payload);
	kfree(p);
	return ret;
}
EXPORT_SYMBOL_GPL(q6core_avcs_load_unload_modules);

static int q6core_send_cmd(struct q6core *core, uint32_t opcode,
			   const void *data, size_t size)
{
	struct apr_pkt *pkt;
	int ret;

	lockdep_assert_held(&core->lock);

	pkt = kzalloc(APR_HDR_SIZE + size, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;

	pkt->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					   APR_HDR_LEN(APR_HDR_SIZE), APR_PKT_VER);
	pkt->hdr.pkt_size = APR_HDR_SIZE + size;
	pkt->hdr.opcode = opcode;
	memcpy((void *)pkt + APR_HDR_SIZE, data, size);

	core->resp_received = false;
	core->cmd_status = 0;

	ret = apr_send_pkt(core->adev, pkt);
	kfree(pkt);
	if (ret < 0)
		return ret;

	if (!wait_event_timeout(core->wait, core->resp_received, msecs_to_jiffies(1000)))
		return -ETIMEDOUT;
	core->resp_received = false;
	if (core->cmd_status) {
		dev_err(&core->adev->dev, "command %#x failed: %#x\n",
			opcode, core->cmd_status);
		return -EINVAL;
	}

	return 0;
}

/**
 * q6core_register_topologies() - Replace the custom topologies of the ADSP
 *
 * @addr: address of the definitions in shared memory, with the stream ID
 * @map_size: size of the shared memory
 * @size: size of the definitions
 *
 * Return: Zero on success and error code on failure.
 */
int q6core_register_topologies(u64 addr, u32 map_size, u32 size)
{
	struct avcs_cmd_shared_mem_map_regions map = {
		.mem_pool_id = ADSP_MEMORY_MAP_SHMEM8_4K_POOL,
		.num_regions = 1,
		.shm_addr_lsw = lower_32_bits(addr),
		.shm_addr_msw = upper_32_bits(addr),
		.mem_size_bytes = map_size,
	};
	struct avcs_cmd_deregister_topologies dereg = {
		.mode = AVCS_MODE_DEREGISTER_ALL_CUSTOM_TOPOLOGIES,
	};
	struct avcs_cmd_register_topologies reg = {
		.payload_addr_lsw = lower_32_bits(addr),
		.payload_addr_msw = upper_32_bits(addr),
		.payload_size = size,
	};
	uint32_t handle;
	int ret;

	if (!g_core)
		return -ENODEV;

	mutex_lock(&g_core->lock);
	/* Fails if there are none yet */
	q6core_send_cmd(g_core, AVCS_CMD_DEREGISTER_TOPOLOGIES, &dereg, sizeof(dereg));

	ret = q6core_send_cmd(g_core, AVCS_CMD_SHARED_MEM_MAP_REGIONS, &map, sizeof(map));
	if (ret)
		goto unlock;

	handle = g_core->mem_map_handle;
	reg.mem_map_handle = handle;
	ret = q6core_send_cmd(g_core, AVCS_CMD_REGISTER_TOPOLOGIES, &reg, sizeof(reg));
	q6core_send_cmd(g_core, AVCS_CMD_SHARED_MEM_UNMAP_REGIONS, &handle, sizeof(handle));
unlock:
	mutex_unlock(&g_core->lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6core_register_topologies);

static int q6core_probe(struct apr_device *adev)
{
	g_core = kzalloc(sizeof(*g_core), GFP_KERNEL);
	if (!g_core)
		return -ENOMEM;

	dev_set_drvdata(&adev->dev, g_core);

	mutex_init(&g_core->lock);
	g_core->adev = adev;
	init_waitqueue_head(&g_core->wait);
	return 0;
}

static void q6core_exit(struct apr_device *adev)
{
	struct q6core *core = dev_get_drvdata(&adev->dev);

	if (core->fwk_version_supported)
		kfree(core->fwk_version);
	if (core->get_version_supported)
		kfree(core->svc_version);

	g_core = NULL;
	kfree(core);
}

#ifdef CONFIG_OF
static const struct of_device_id q6core_device_id[]  = {
	{ .compatible = "qcom,q6core" },
	{},
};
MODULE_DEVICE_TABLE(of, q6core_device_id);
#endif

static struct apr_driver qcom_q6core_driver = {
	.probe = q6core_probe,
	.remove = q6core_exit,
	.callback = q6core_callback,
	.driver = {
		.name = "qcom-q6core",
		.of_match_table = of_match_ptr(q6core_device_id),
	},
};

module_apr_driver(qcom_q6core_driver);
MODULE_DESCRIPTION("q6 core");
MODULE_LICENSE("GPL v2");
