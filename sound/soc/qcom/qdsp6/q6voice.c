// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal Qualcomm QDSP6 Voice (MVM/CVS/CVP) APR + Voice MHI Mailbox +
 * ASoC FE DAI driver for SM8250 OPLUS / OnePlus devices with external SDX55M on Linux 6.18.
 */

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mhi.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/soc/qcom/apr.h>
#include <linux/workqueue.h>
#include <sound/asound.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <dt-bindings/sound/qcom,q6afe.h>
#include "q6afe.h"

#define Q6VOICE_TIMEOUT_MS	1500
#define Q6VOICE_SESSION_NAME_LEN 20
#define Q6VOICE_MHI_SRC_PORT	((0x01 << 8) | 0x03)
#define Q6VOICE_SMMU_SID_MASK	0xF
#define Q6VOICE_MHI_MAX_RETRIES	25

#define APRV2_IBASIC_CMD_DESTROY_SESSION		0x0001003C

#define VSS_IMVM_CMD_CREATE_PASSIVE_CONTROL_SESSION	0x000110FF
#define VSS_IMVM_CMD_SET_POLICY_DUAL_CONTROL		0x00011327
#define VSS_IMVM_CMD_ATTACH_STREAM			0x0001123C
#define VSS_IMVM_CMD_DETACH_STREAM			0x0001123D
#define VSS_IMVM_CMD_ATTACH_VOCPROC			0x0001123E
#define VSS_IMVM_CMD_DETACH_VOCPROC			0x0001123F
#define VSS_IMVM_CMD_START_VOICE			0x00011190
#define VSS_IMVM_CMD_STOP_VOICE				0x00011192

#define VSS_IPKTEXG_CMD_SET_MAILBOX_MEMORY_CONFIG	0x0001333B

#define VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION	0x00011140

#define VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V2	0x000112BF
#define VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V3	0x00013169
#define VSS_IVOCPROC_CMD_TOPOLOGY_COMMIT		0x00013198
#define VSS_IVOCPROC_CMD_TOPOLOGY_SET_DEV_CHANNELS	0x00013199
#define VSS_IVOCPROC_CMD_ENABLE				0x000100C6
#define VSS_IVOCPROC_CMD_DISABLE			0x000110E1

#define VSS_ICOMMON_CMD_SET_PARAM_V2			0x0001133D
#define VSS_ICOMMON_CMD_SET_PARAM_V3			0x00013245
#define VSS_MODULE_CVD_GENERIC				0x0001316E
#define VSS_PARAM_TX_PORT_ENDPOINT_MEDIA_INFO		0x00013253
#define VSS_PARAM_RX_PORT_ENDPOINT_MEDIA_INFO		0x00013254

#define VSS_IVOLUME_CMD_SET_STEP			0x000112C2
#define VSS_IVOLUME_CMD_MUTE_V2				0x0001138B

#define VSS_IVOCPROC_TOPOLOGY_ID_NONE			0x00010F70
#define VSS_ICOMMON_CAL_NETWORK_ID_NONE			0x0001135E
#define VSS_IVOCPROC_VOCPROC_MODE_EC_INT_MIXING		0x00010F7C
#define VSS_IVOCPROC_PORT_ID_NONE			0xFFFF
#define VSS_IVOCPROC_DIRECTION_RX_TX			2

enum q6voice_path_id {
	Q6VOICE_PATH_MMODE1 = 0,
	Q6VOICE_PATH_MMODE2 = 1,
	Q6VOICE_PATH_COUNT  = 2,
};

struct q6voice_apr_svc {
	struct apr_device *adev;
	struct device *dev;
	struct mutex lock;
	wait_queue_head_t wait;
	u32 rsp_opcode;
	u32 rsp_status;
	u16 rsp_src_port;
	bool rsp_ready;
};

struct q6voice_session {
	enum q6voice_path_id id;
	const char *vsid_name;
	u16 mvm_handle;
	u16 cvs_handle;
	u16 cvp_handle;
	int rx_dai_id;
	int tx_dai_id;
	int open_count;
	bool started;
	bool mhi_voted;
	bool tx_muted;
	bool rx_muted;
	u32 rx_vol_step;
	u16 rx_vol_ramp;
	struct mutex lock;
	struct wakeup_source *ws;
};

struct q6voice_mhi_state {
	struct mutex lock;
	struct delayed_work cfg_work;
	struct mhi_device *mhi_dev;
	struct device *pcie_dma_dev;
	struct device *adsp_dma_dev;
	phys_addr_t phys_addr;
	u32 mem_size;
	dma_addr_t iova_adsp_raw;
	u64 iova_adsp;
	dma_addr_t iova_pcie;
	bool adsp_mapped;
	bool pcie_mapped;
	bool configured;
	int vote_count;
	int retries;
};

struct q6voice_mvm_create_pkt {
	struct apr_hdr hdr;
	char name[Q6VOICE_SESSION_NAME_LEN];
} __packed;

struct q6voice_dual_ctrl_pkt {
	struct apr_hdr hdr;
	u8 enable_flag;
} __packed;

struct q6voice_handle_pkt {
	struct apr_hdr hdr;
	u16 handle;
} __packed;

struct q6voice_mailbox_cfg_pkt {
	struct apr_hdr hdr;
	u64 mailbox_mem_address_adsp;
	u64 mailbox_mem_address_pcie;
	u32 mem_size;
} __packed;

struct q6voice_cvp_create_pkt {
	struct apr_hdr hdr;
	u16 direction;
	u16 tx_port_id;
	u32 tx_topology_id;
	u16 rx_port_id;
	u32 rx_topology_id;
	u32 profile_id;
	u32 vocproc_mode;
	u16 ec_ref_port_id;
	char name[Q6VOICE_SESSION_NAME_LEN];
} __packed;

struct q6voice_mute_v2_pkt {
	struct apr_hdr hdr;
	u16 direction;
	u16 mute_flag;
	u16 ramp_duration;
} __packed;

struct q6voice_vol_step_pkt {
	struct apr_hdr hdr;
	u16 direction;
	u32 value;
	u16 ramp_duration_ms;
} __packed;

bool q6voice_tx_active;
EXPORT_SYMBOL_GPL(q6voice_tx_active);

static bool g_sidetone_enable;

static struct q6voice_apr_svc g_mvm;
static struct q6voice_apr_svc g_cvs;
static struct q6voice_apr_svc g_cvp;
static struct q6voice_mhi_state g_voice_mhi;

static struct q6voice_session g_sessions[Q6VOICE_PATH_COUNT] = {
	[Q6VOICE_PATH_MMODE1] = {
		.id = Q6VOICE_PATH_MMODE1,
		.vsid_name = "11C05000",
		.rx_dai_id = -1,
		.tx_dai_id = -1,
		.rx_vol_ramp = 20,
	},
	[Q6VOICE_PATH_MMODE2] = {
		.id = Q6VOICE_PATH_MMODE2,
		.vsid_name = "11DC5000",
		.rx_dai_id = -1,
		.tx_dai_id = -1,
		.rx_vol_ramp = 20,
	},
};

static int q6voice_apr_send_sync(struct q6voice_apr_svc *svc, struct apr_pkt *pkt,
				 u16 *out_handle)
{
	u32 opcode = pkt->hdr.opcode;
	long timeout;
	int ret;

	if (!svc->adev) {
		pr_err("q6voice: APR service not bound for opcode 0x%x\n", opcode);
		return -ENODEV;
	}

	mutex_lock(&svc->lock);
	svc->rsp_ready = false;
	svc->rsp_opcode = 0;
	svc->rsp_status = 0;
	svc->rsp_src_port = 0;

	ret = apr_send_pkt(svc->adev, pkt);
	if (ret < 0) {
		dev_err(svc->dev, "q6voice: apr_send_pkt(0x%x) failed: %d\n", opcode, ret);
		mutex_unlock(&svc->lock);
		return ret;
	}

	timeout = wait_event_timeout(svc->wait, svc->rsp_ready && svc->rsp_opcode == opcode,
				     msecs_to_jiffies(Q6VOICE_TIMEOUT_MS));
	if (!timeout) {
		dev_err(svc->dev, "q6voice: APR cmd 0x%x timed out\n", opcode);
		mutex_unlock(&svc->lock);
		return -ETIMEDOUT;
	}

	if (svc->rsp_status != 0) {
		dev_err(svc->dev, "q6voice: APR cmd 0x%x DSP error 0x%x\n",
			opcode, svc->rsp_status);
		mutex_unlock(&svc->lock);
		return -EIO;
	}

	if (out_handle)
		*out_handle = svc->rsp_src_port;

	mutex_unlock(&svc->lock);
	return 0;
}

static int q6voice_apr_callback(struct q6voice_apr_svc *svc, struct apr_resp_pkt *data)
{
	struct aprv2_ibasic_rsp_result_t *res;

	if (!data || !data->payload)
		return 0;

	if (data->hdr.opcode == APR_BASIC_RSP_RESULT) {
		res = data->payload;
		svc->rsp_opcode = res->opcode;
		svc->rsp_status = res->status;
		svc->rsp_src_port = data->hdr.src_port;
		svc->rsp_ready = true;
		wake_up(&svc->wait);
	}
	return 0;
}

static void q6voice_init_hdr(struct apr_hdr *hdr, u16 pkt_size, u16 src_port,
			     u16 dest_port, u32 opcode)
{
	hdr->hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
				       APR_HDR_LEN(APR_HDR_SIZE),
				       APR_PKT_VER);
	hdr->pkt_size = pkt_size;
	hdr->src_port = src_port;
	hdr->dest_port = dest_port;
	hdr->token = 0;
	hdr->opcode = opcode;
}

/* ---- Voice MHI Shared Mailbox (External SDX55M <-> ADSP) ---- */

static struct device *q6voice_mhi_get_pcie_dma_dev(struct mhi_device *mhi_dev)
{
	if (!mhi_dev)
		return NULL;
	if (mhi_dev->mhi_cntrl && mhi_dev->mhi_cntrl->cntrl_dev)
		return mhi_dev->mhi_cntrl->cntrl_dev;
	if (mhi_dev->dev.parent && mhi_dev->dev.parent->parent)
		return mhi_dev->dev.parent->parent;
	return mhi_dev->dev.parent;
}

static int q6voice_mhi_configure_locked(void)
{
	struct q6voice_mhi_state *vm = &g_voice_mhi;
	struct device_node *mvm_np, *mem_np, *adsp_np;
	struct reserved_mem *rmem;
	struct platform_device *adsp_pdev;
	struct of_phandle_args iommu_args;
	struct q6voice_mailbox_cfg_pkt pkt;
	dma_addr_t iova;
	u64 sid = 0;
	int ret;

	if (vm->configured)
		return 0;

	if (!g_mvm.adev || !g_mvm.dev || !vm->mhi_dev)
		return -EAGAIN;

	mvm_np = g_mvm.dev->of_node;
	if (!mvm_np)
		return -ENODEV;

	if (!vm->phys_addr || !vm->mem_size) {
		mem_np = of_parse_phandle(mvm_np, "memory-region", 0);
		if (!mem_np) {
			pr_warn_once("q6voice: voice_mhi no memory-region on q6mvm\n");
			return -ENODEV;
		}
		rmem = of_reserved_mem_lookup(mem_np);
		of_node_put(mem_np);
		if (!rmem || !rmem->base || !rmem->size) {
			pr_err("q6voice: voice_mhi mailbox reserved-memory lookup failed\n");
			return -ENODEV;
		}
		vm->phys_addr = rmem->base;
		vm->mem_size = (u32)rmem->size;
		pr_info("q6voice: voice_mhi mailbox phys=%pa size=0x%x\n",
			&vm->phys_addr, vm->mem_size);
	}

	if (!vm->adsp_mapped) {
		adsp_np = of_parse_phandle(mvm_np, "qcom,adsp-dma-dev", 0);
		if (!adsp_np) {
			pr_err("q6voice: voice_mhi missing qcom,adsp-dma-dev\n");
			return -ENODEV;
		}
		adsp_pdev = of_find_device_by_node(adsp_np);
		if (!adsp_pdev) {
			of_node_put(adsp_np);
			return -EAGAIN;
		}
		if (of_parse_phandle_with_fixed_args(adsp_np, "iommus", 1, 0,
						     &iommu_args) == 0) {
			sid = iommu_args.args[0] & Q6VOICE_SMMU_SID_MASK;
			of_node_put(iommu_args.np);
		}
		of_node_put(adsp_np);

		iova = dma_map_resource(&adsp_pdev->dev, vm->phys_addr,
					vm->mem_size, DMA_BIDIRECTIONAL, 0);
		if (dma_mapping_error(&adsp_pdev->dev, iova)) {
			pr_err("q6voice: voice_mhi ADSP dma_map_resource failed\n");
			put_device(&adsp_pdev->dev);
			return -EIO;
		}
		vm->adsp_dma_dev = &adsp_pdev->dev;
		vm->iova_adsp_raw = iova;
		vm->iova_adsp = (u64)iova | (sid << 32);
		vm->adsp_mapped = true;
		pr_info("q6voice: voice_mhi ADSP mapped iova=0x%llx (raw=0x%llx sid=%llu)\n",
			vm->iova_adsp, (u64)vm->iova_adsp_raw, sid);
	}

	if (!vm->pcie_mapped) {
		struct device *pcie_dev = q6voice_mhi_get_pcie_dma_dev(vm->mhi_dev);

		if (!pcie_dev) {
			pr_err("q6voice: voice_mhi PCIe DMA dev unavailable\n");
			return -ENODEV;
		}
		iova = dma_map_resource(pcie_dev, vm->phys_addr,
					vm->mem_size, DMA_BIDIRECTIONAL, 0);
		if (dma_mapping_error(pcie_dev, iova)) {
			pr_err("q6voice: voice_mhi PCIe dma_map_resource failed\n");
			return -EIO;
		}
		vm->pcie_dma_dev = pcie_dev;
		vm->iova_pcie = iova;
		vm->pcie_mapped = true;
		pr_info("q6voice: voice_mhi PCIe mapped iova=0x%llx on %s\n",
			(u64)vm->iova_pcie, dev_name(pcie_dev));
	}

	memset(&pkt, 0, sizeof(pkt));
	q6voice_init_hdr(&pkt.hdr, sizeof(pkt), Q6VOICE_MHI_SRC_PORT, 0,
			 VSS_IPKTEXG_CMD_SET_MAILBOX_MEMORY_CONFIG);
	pkt.mailbox_mem_address_adsp = vm->iova_adsp;
	pkt.mailbox_mem_address_pcie = (u64)vm->iova_pcie;
	pkt.mem_size = vm->mem_size;

	ret = q6voice_apr_send_sync(&g_mvm, (struct apr_pkt *)&pkt, NULL);
	if (ret) {
		pr_err("q6voice: VSS_IPKTEXG_CMD_SET_MAILBOX_MEMORY_CONFIG failed: %d\n", ret);
		return ret;
	}

	vm->configured = true;
	pr_info("q6voice: voice_mhi mailbox configured (phys=%pa adsp=0x%llx pcie=0x%llx size=0x%x)\n",
		&vm->phys_addr, vm->iova_adsp, (u64)vm->iova_pcie, vm->mem_size);
	return 0;
}

static void q6voice_mhi_cfg_work(struct work_struct *work)
{
	struct q6voice_mhi_state *vm = &g_voice_mhi;
	int ret;

	mutex_lock(&vm->lock);
	ret = q6voice_mhi_configure_locked();
	if (ret == -EAGAIN && vm->retries < Q6VOICE_MHI_MAX_RETRIES) {
		vm->retries++;
		schedule_delayed_work(&vm->cfg_work, msecs_to_jiffies(200));
	}
	mutex_unlock(&vm->lock);
}

static void q6voice_mhi_schedule_cfg(void)
{
	mutex_lock(&g_voice_mhi.lock);
	g_voice_mhi.retries = 0;
	mutex_unlock(&g_voice_mhi.lock);
	schedule_delayed_work(&g_voice_mhi.cfg_work, 0);
}

static int q6voice_mhi_vote_start(struct q6voice_session *s)
{
	struct q6voice_mhi_state *vm = &g_voice_mhi;
	int ret = 0;

	mutex_lock(&vm->lock);
	if (vm->mhi_dev) {
		if (!vm->configured)
			q6voice_mhi_configure_locked();

		if (vm->vote_count == 0) {
			ret = mhi_device_get_sync(vm->mhi_dev);
			if (ret) {
				pr_err("q6voice: mhi_device_get_sync failed: %d\n", ret);
				mutex_unlock(&vm->lock);
				return ret;
			}
			pr_info("q6voice: voice_mhi MHI/PCIe wake voted\n");
		}
		vm->vote_count++;
		s->mhi_voted = true;
	}
	mutex_unlock(&vm->lock);
	return 0;
}

static void q6voice_mhi_vote_end(struct q6voice_session *s)
{
	struct q6voice_mhi_state *vm = &g_voice_mhi;

	if (!s->mhi_voted)
		return;

	mutex_lock(&vm->lock);
	if (vm->mhi_dev && vm->vote_count > 0) {
		if (vm->vote_count == 1) {
			mhi_device_put(vm->mhi_dev);
			pr_info("q6voice: voice_mhi MHI/PCIe wake released\n");
		}
		vm->vote_count--;
	}
	s->mhi_voted = false;
	mutex_unlock(&vm->lock);
}

static int q6voice_mhi_probe(struct mhi_device *mhi_dev,
			     const struct mhi_device_id *id)
{
	dev_info(&mhi_dev->dev, "q6voice: AUDIO_VOICE_0 MHI device bound\n");
	mutex_lock(&g_voice_mhi.lock);
	g_voice_mhi.mhi_dev = mhi_dev;
	g_voice_mhi.configured = false;
	g_voice_mhi.retries = 0;
	mutex_unlock(&g_voice_mhi.lock);

	schedule_delayed_work(&g_voice_mhi.cfg_work, 0);
	return 0;
}

static void q6voice_mhi_remove(struct mhi_device *mhi_dev)
{
	struct q6voice_mhi_state *vm = &g_voice_mhi;

	dev_info(&mhi_dev->dev, "q6voice: AUDIO_VOICE_0 MHI device removed\n");
	cancel_delayed_work_sync(&vm->cfg_work);

	mutex_lock(&vm->lock);
	if (vm->pcie_mapped && vm->pcie_dma_dev) {
		dma_unmap_resource(vm->pcie_dma_dev, vm->iova_pcie,
				   vm->mem_size, DMA_BIDIRECTIONAL, 0);
		vm->pcie_mapped = false;
		vm->iova_pcie = 0;
		vm->pcie_dma_dev = NULL;
	}
	vm->mhi_dev = NULL;
	vm->vote_count = 0;
	vm->configured = false;
	mutex_unlock(&vm->lock);
}

static void q6voice_mhi_status_cb(struct mhi_device *mhi_dev,
				  enum mhi_callback mhi_cb)
{
}

static const struct mhi_device_id q6voice_mhi_match_table[] = {
	{ .chan = "AUDIO_VOICE_0", .driver_data = 0 },
	{},
};

static struct mhi_driver q6voice_mhi_driver = {
	.id_table = q6voice_mhi_match_table,
	.probe = q6voice_mhi_probe,
	.remove = q6voice_mhi_remove,
	.status_cb = q6voice_mhi_status_cb,
	.driver = {
		.name = "voice_mhi_audio",
		.owner = THIS_MODULE,
	},
};

/* ---- MVM / CVS / CVP APR Helpers ---- */

static int q6voice_send_simple(struct q6voice_apr_svc *svc, u16 src_port,
			       u16 dest_port, u32 opcode)
{
	struct apr_pkt pkt;

	memset(&pkt, 0, sizeof(pkt));
	q6voice_init_hdr(&pkt.hdr, sizeof(pkt.hdr), src_port, dest_port, opcode);
	return q6voice_apr_send_sync(svc, &pkt, NULL);
}

static int q6voice_send_handle_cmd(struct q6voice_apr_svc *svc, u16 src_port,
				   u16 dest_port, u32 opcode, u16 handle)
{
	struct q6voice_handle_pkt pkt;

	memset(&pkt, 0, sizeof(pkt));
	q6voice_init_hdr(&pkt.hdr, sizeof(pkt), src_port, dest_port, opcode);
	pkt.handle = handle;
	return q6voice_apr_send_sync(svc, (struct apr_pkt *)&pkt, NULL);
}

static int q6voice_send_vol_step(struct q6voice_session *s)
{
	struct q6voice_vol_step_pkt pkt;

	if (!s->cvp_handle || !g_cvp.adev)
		return 0;

	memset(&pkt, 0, sizeof(pkt));
	q6voice_init_hdr(&pkt.hdr, sizeof(pkt), (u16)s->id, s->cvp_handle,
			 VSS_IVOLUME_CMD_SET_STEP);
	pkt.direction = 1; /* VSS_IVOLUME_DIRECTION_RX */
	pkt.value = s->rx_vol_step;
	pkt.ramp_duration_ms = s->rx_vol_ramp;
	return q6voice_apr_send_sync(&g_cvp, (struct apr_pkt *)&pkt, NULL);
}

static int q6voice_create_passive(struct q6voice_apr_svc *svc, u16 src_port,
				  u32 opcode, const char *name, u16 *out_handle)
{
	struct q6voice_mvm_create_pkt pkt;

	memset(&pkt, 0, sizeof(pkt));
	q6voice_init_hdr(&pkt.hdr, sizeof(pkt), src_port, 0, opcode);
	strscpy(pkt.name, name, sizeof(pkt.name));
	return q6voice_apr_send_sync(svc, (struct apr_pkt *)&pkt, out_handle);
}

static int q6voice_create_cvp(u16 src_port, u16 tx_port_id, u16 rx_port_id,
			      u16 *out_handle, bool *used_v3)
{
	struct q6voice_cvp_create_pkt pkt;
	int ret;

	memset(&pkt, 0, sizeof(pkt));
	q6voice_init_hdr(&pkt.hdr, sizeof(pkt), src_port, 0,
			 VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V3);
	pkt.direction = VSS_IVOCPROC_DIRECTION_RX_TX;
	pkt.tx_port_id = tx_port_id;
	pkt.tx_topology_id = VSS_IVOCPROC_TOPOLOGY_ID_NONE;
	pkt.rx_port_id = rx_port_id;
	pkt.rx_topology_id = VSS_IVOCPROC_TOPOLOGY_ID_NONE;
	pkt.profile_id = VSS_ICOMMON_CAL_NETWORK_ID_NONE;
	pkt.vocproc_mode = VSS_IVOCPROC_VOCPROC_MODE_EC_INT_MIXING;
	pkt.ec_ref_port_id = VSS_IVOCPROC_PORT_ID_NONE;

	ret = q6voice_apr_send_sync(&g_cvp, (struct apr_pkt *)&pkt, out_handle);
	if (!ret) {
		*used_v3 = true;
		return 0;
	}

	pr_warn("q6voice: CVP V3 create failed (%d), retrying V2\n", ret);
	pkt.hdr.opcode = VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V2;
	*used_v3 = false;
	return q6voice_apr_send_sync(&g_cvp, (struct apr_pkt *)&pkt, out_handle);
}

static void q6voice_stop_locked(struct q6voice_session *s)
{
	u16 src = (u16)s->id;

	__pm_relax(s->ws);

	if (!s->started && !s->mvm_handle && !s->cvs_handle &&
	    !s->cvp_handle && !s->mhi_voted)
		return;

	if (s->started && s->mvm_handle)
		q6voice_send_simple(&g_mvm, src, s->mvm_handle, VSS_IMVM_CMD_STOP_VOICE);

	if (s->mvm_handle && s->cvp_handle)
		q6voice_send_handle_cmd(&g_mvm, src, s->mvm_handle,
					VSS_IMVM_CMD_DETACH_VOCPROC, s->cvp_handle);

	if (s->cvp_handle) {
		q6voice_send_simple(&g_cvp, src, s->cvp_handle, VSS_IVOCPROC_CMD_DISABLE);
		q6voice_send_simple(&g_cvp, src, s->cvp_handle, APRV2_IBASIC_CMD_DESTROY_SESSION);
		s->cvp_handle = 0;
	}
	if (s->cvs_handle) {
		q6voice_send_simple(&g_cvs, src, s->cvs_handle, APRV2_IBASIC_CMD_DESTROY_SESSION);
		s->cvs_handle = 0;
	}
	if (s->mvm_handle) {
		q6voice_send_simple(&g_mvm, src, s->mvm_handle, APRV2_IBASIC_CMD_DESTROY_SESSION);
		s->mvm_handle = 0;
	}
	q6voice_mhi_vote_end(s);
	s->started = false;
	pr_info("q6voice: session %s stopped\n", s->vsid_name);
}

static int q6voice_start_locked(struct q6voice_session *s)
{
	u16 src = (u16)s->id;
	int rx_port, tx_port, ret;
	bool used_v3 = false;

	if (s->started)
		return 0;

	if (!g_mvm.adev || !g_cvs.adev || !g_cvp.adev) {
		pr_err("q6voice: APR services not ready (mvm=%d cvs=%d cvp=%d)\n",
		       !!g_mvm.adev, !!g_cvs.adev, !!g_cvp.adev);
		return -ENODEV;
	}

	rx_port = (s->rx_dai_id >= 0) ? q6afe_get_port_id(s->rx_dai_id)
				      : q6afe_get_port_id(TERTIARY_MI2S_RX);
	tx_port = (s->tx_dai_id >= 0) ? q6afe_get_port_id(s->tx_dai_id)
				      : q6afe_get_port_id(TX_CODEC_DMA_TX_3);
	if (rx_port < 0 || tx_port < 0) {
		pr_err("q6voice: invalid AFE port rx=%d tx=%d\n", rx_port, tx_port);
		return -EINVAL;
	}

	/*
	 * The vote for the modem link makes every system suspend fail, but only
	 * after the codecs were stopped. Do not let the system try.
	 */
	__pm_stay_awake(s->ws);

	ret = q6voice_mhi_vote_start(s);
	if (ret)
		pr_warn("q6voice: voice_mhi_vote_start returned %d (continuing)\n", ret);

	pr_info("q6voice: starting session %s rx_port=0x%x tx_port=0x%x (mhi_cfg=%d)\n",
		s->vsid_name, rx_port, tx_port, g_voice_mhi.configured);

	ret = q6voice_create_passive(&g_mvm, src,
				     VSS_IMVM_CMD_CREATE_PASSIVE_CONTROL_SESSION,
				     s->vsid_name, &s->mvm_handle);
	if (ret)
		goto err;

	{
		struct q6voice_dual_ctrl_pkt dc_pkt;

		memset(&dc_pkt, 0, sizeof(dc_pkt));
		q6voice_init_hdr(&dc_pkt.hdr, sizeof(dc_pkt), src, s->mvm_handle,
				 VSS_IMVM_CMD_SET_POLICY_DUAL_CONTROL);
		dc_pkt.enable_flag = 1;
		ret = q6voice_apr_send_sync(&g_mvm, (struct apr_pkt *)&dc_pkt, NULL);
		if (ret)
			pr_warn("q6voice: MVM dual control returned %d\n", ret);
	}

	ret = q6voice_create_passive(&g_cvs, src,
				     VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION,
				     s->vsid_name, &s->cvs_handle);
	if (ret) {
		pr_warn("q6voice: CVS passive attach returned %d (continuing without CVS)\n", ret);
		s->cvs_handle = 0;
	}

	ret = q6voice_create_cvp(src, (u16)tx_port, (u16)rx_port,
				 &s->cvp_handle, &used_v3);
	if (ret)
		goto err;

	if (used_v3) {
		ret = q6voice_send_simple(&g_cvp, src, s->cvp_handle,
					  VSS_IVOCPROC_CMD_TOPOLOGY_COMMIT);
		if (ret)
			pr_warn("q6voice: CVP topology commit returned %d (continuing)\n", ret);
	}

	ret = q6voice_send_simple(&g_cvp, src, s->cvp_handle, VSS_IVOCPROC_CMD_ENABLE);
	if (ret)
		goto err;

	ret = q6voice_send_handle_cmd(&g_mvm, src, s->mvm_handle,
				      VSS_IMVM_CMD_ATTACH_VOCPROC, s->cvp_handle);
	if (ret)
		goto err;

	ret = q6voice_send_vol_step(s);
	if (ret)
		pr_warn("q6voice: RX vol step (%u) returned %d (continuing)\n",
			s->rx_vol_step, ret);

	ret = q6voice_send_simple(&g_mvm, src, s->mvm_handle, VSS_IMVM_CMD_START_VOICE);
	if (ret)
		goto err;

	s->started = true;
	pr_info("q6voice: session %s started (mvm=0x%x cvs=0x%x cvp=0x%x)\n",
		s->vsid_name, s->mvm_handle, s->cvs_handle, s->cvp_handle);
	return 0;

err:
	pr_err("q6voice: session %s start failed: %d\n", s->vsid_name, ret);
	q6voice_stop_locked(s);
	return ret;
}

/* ---- ASoC FE DAI & PCM ---- */

static const struct snd_pcm_hardware q6voice_pcm_hw = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_PAUSE |
		SNDRV_PCM_INFO_RESUME,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_8000_48000,
	.rate_min = 8000,
	.rate_max = 48000,
	.channels_min = 1,
	.channels_max = 2,
	.buffer_bytes_max = 8192,
	.period_bytes_min = 128,
	.period_bytes_max = 4096,
	.periods_min = 2,
	.periods_max = 8,
};

static int q6voice_pcm_open(struct snd_soc_component *component,
			    struct snd_pcm_substream *substream)
{
	return snd_soc_set_runtime_hwparams(substream, &q6voice_pcm_hw);
}

static snd_pcm_uframes_t q6voice_pcm_pointer(struct snd_soc_component *component,
					     struct snd_pcm_substream *substream)
{
	return 0;
}

static int q6voice_dai_startup(struct snd_pcm_substream *substream,
			       struct snd_soc_dai *dai)
{
	struct q6voice_session *s;

	if (dai->id < 0 || dai->id >= Q6VOICE_PATH_COUNT)
		return -EINVAL;
	s = &g_sessions[dai->id];
	mutex_lock(&s->lock);
	s->open_count++;
	mutex_unlock(&s->lock);
	return 0;
}

static int q6voice_dai_prepare(struct snd_pcm_substream *substream,
			       struct snd_soc_dai *dai)
{
	struct q6voice_session *s;
	int ret;

	if (dai->id < 0 || dai->id >= Q6VOICE_PATH_COUNT)
		return -EINVAL;
	/* Hostless voice PCM: allow pcm_start() on playback with 0 written frames. */
	if (substream->runtime)
		substream->runtime->stop_threshold = substream->runtime->boundary;
	s = &g_sessions[dai->id];
	mutex_lock(&s->lock);
	ret = q6voice_start_locked(s);
	mutex_unlock(&s->lock);
	return ret;
}

static void q6voice_dai_shutdown(struct snd_pcm_substream *substream,
				 struct snd_soc_dai *dai)
{
	struct q6voice_session *s;

	if (dai->id < 0 || dai->id >= Q6VOICE_PATH_COUNT)
		return;
	s = &g_sessions[dai->id];
	mutex_lock(&s->lock);
	if (s->open_count > 0)
		s->open_count--;
	if (s->open_count == 0)
		q6voice_stop_locked(s);
	mutex_unlock(&s->lock);
}

static const struct snd_soc_dai_ops q6voice_dai_ops = {
	.startup = q6voice_dai_startup,
	.prepare = q6voice_dai_prepare,
	.shutdown = q6voice_dai_shutdown,
};

static struct snd_soc_dai_driver q6voice_dais[] = {
	{
		.id = Q6VOICE_PATH_MMODE1,
		.name = "VoiceMMode1",
		.ops = &q6voice_dai_ops,
		.playback = {
			.stream_name = "VoiceMMode1 Playback",
			.rates = SNDRV_PCM_RATE_8000_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.channels_min = 1,
			.channels_max = 2,
		},
		.capture = {
			.stream_name = "VoiceMMode1 Capture",
			.rates = SNDRV_PCM_RATE_8000_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.channels_min = 1,
			.channels_max = 2,
		},
	},
	{
		.id = Q6VOICE_PATH_MMODE2,
		.name = "VoiceMMode2",
		.ops = &q6voice_dai_ops,
		.playback = {
			.stream_name = "VoiceMMode2 Playback",
			.rates = SNDRV_PCM_RATE_8000_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.channels_min = 1,
			.channels_max = 2,
		},
		.capture = {
			.stream_name = "VoiceMMode2 Capture",
			.rates = SNDRV_PCM_RATE_8000_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.channels_min = 1,
			.channels_max = 2,
		},
	},
};

/* ---- DAPM Voice Mixer Controls ---- */

static int q6voice_rx_mixer_get(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;
	int path = mc->shift & 0x3;
	int dai_id = mc->shift >> 2;

	ucontrol->value.integer.value[0] = (g_sessions[path].rx_dai_id == dai_id) ? 1 : 0;
	return 0;
}

static int q6voice_rx_mixer_put(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_dapm_context *dapm = snd_soc_dapm_kcontrol_to_dapm(kcontrol);
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;
	int path = mc->shift & 0x3;
	int dai_id = mc->shift >> 2;
	int val = !!ucontrol->value.integer.value[0];

	if (val)
		g_sessions[path].rx_dai_id = dai_id;
	else if (g_sessions[path].rx_dai_id == dai_id)
		g_sessions[path].rx_dai_id = -1;

	snd_soc_dapm_mixer_update_power(dapm, kcontrol, val, NULL);
	return 1;
}

static int q6voice_tx_mixer_get(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;
	int path = mc->shift & 0x3;
	int dai_id = mc->shift >> 2;

	ucontrol->value.integer.value[0] = (g_sessions[path].tx_dai_id == dai_id) ? 1 : 0;
	return 0;
}

static int q6voice_tx_mixer_put(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_dapm_context *dapm = snd_soc_dapm_kcontrol_to_dapm(kcontrol);
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;
	int path = mc->shift & 0x3;
	int dai_id = mc->shift >> 2;
	int val = !!ucontrol->value.integer.value[0];

	if (val)
		g_sessions[path].tx_dai_id = dai_id;
	else if (g_sessions[path].tx_dai_id == dai_id)
		g_sessions[path].tx_dai_id = -1;

	q6voice_tx_active = (g_sessions[0].tx_dai_id >= 0 || g_sessions[1].tx_dai_id >= 0);

	snd_soc_dapm_mixer_update_power(dapm, kcontrol, val, NULL);
	return 1;
}

#define Q6VOICE_MIXER_VAL(dai_id, path) (((dai_id) << 2) | ((path) & 0x3))

#define Q6VOICE_RX_MIXER_CONTROLS(dai_id) { \
	SOC_SINGLE_EXT("VoiceMMode1", SND_SOC_NOPM, Q6VOICE_MIXER_VAL(dai_id, Q6VOICE_PATH_MMODE1), 1, 0, \
		       q6voice_rx_mixer_get, q6voice_rx_mixer_put), \
	SOC_SINGLE_EXT("VoiceMMode2", SND_SOC_NOPM, Q6VOICE_MIXER_VAL(dai_id, Q6VOICE_PATH_MMODE2), 1, 0, \
		       q6voice_rx_mixer_get, q6voice_rx_mixer_put), \
}

static const struct snd_kcontrol_new tert_mi2s_rx_voice_mixer[] =
	Q6VOICE_RX_MIXER_CONTROLS(TERTIARY_MI2S_RX);
static const struct snd_kcontrol_new rx_cdc_dma_rx_0_voice_mixer[] =
	Q6VOICE_RX_MIXER_CONTROLS(RX_CODEC_DMA_RX_0);
static const struct snd_kcontrol_new slim_7_rx_voice_mixer[] =
	Q6VOICE_RX_MIXER_CONTROLS(SLIMBUS_7_RX);
static const struct snd_kcontrol_new usb_rx_voice_mixer[] =
	Q6VOICE_RX_MIXER_CONTROLS(USB_RX);

static const struct snd_kcontrol_new mmode1_tx_voice_mixer[] = {
	SOC_SINGLE_EXT("TX_CDC_DMA_TX_3_MMode1", SND_SOC_NOPM, Q6VOICE_MIXER_VAL(TX_CODEC_DMA_TX_3, Q6VOICE_PATH_MMODE1), 1, 0,
		       q6voice_tx_mixer_get, q6voice_tx_mixer_put),
	SOC_SINGLE_EXT("TX_CDC_DMA_TX_4_MMode1", SND_SOC_NOPM, Q6VOICE_MIXER_VAL(TX_CODEC_DMA_TX_3, Q6VOICE_PATH_MMODE1), 1, 0,
		       q6voice_tx_mixer_get, q6voice_tx_mixer_put),
	SOC_SINGLE_EXT("SLIM_7_TX_MMode1", SND_SOC_NOPM, Q6VOICE_MIXER_VAL(SLIMBUS_7_TX, Q6VOICE_PATH_MMODE1), 1, 0,
		       q6voice_tx_mixer_get, q6voice_tx_mixer_put),
	SOC_SINGLE_EXT("USB_AUDIO_TX_MMode1", SND_SOC_NOPM, Q6VOICE_MIXER_VAL(USB_TX, Q6VOICE_PATH_MMODE1), 1, 0,
		       q6voice_tx_mixer_get, q6voice_tx_mixer_put),
};

static const struct snd_kcontrol_new mmode2_tx_voice_mixer[] = {
	SOC_SINGLE_EXT("TX_CDC_DMA_TX_3_MMode2", SND_SOC_NOPM, Q6VOICE_MIXER_VAL(TX_CODEC_DMA_TX_3, Q6VOICE_PATH_MMODE2), 1, 0,
		       q6voice_tx_mixer_get, q6voice_tx_mixer_put),
	SOC_SINGLE_EXT("TX_CDC_DMA_TX_4_MMode2", SND_SOC_NOPM, Q6VOICE_MIXER_VAL(TX_CODEC_DMA_TX_3, Q6VOICE_PATH_MMODE2), 1, 0,
		       q6voice_tx_mixer_get, q6voice_tx_mixer_put),
	SOC_SINGLE_EXT("SLIM_7_TX_MMode2", SND_SOC_NOPM, Q6VOICE_MIXER_VAL(SLIMBUS_7_TX, Q6VOICE_PATH_MMODE2), 1, 0,
		       q6voice_tx_mixer_get, q6voice_tx_mixer_put),
	SOC_SINGLE_EXT("USB_AUDIO_TX_MMode2", SND_SOC_NOPM, Q6VOICE_MIXER_VAL(USB_TX, Q6VOICE_PATH_MMODE2), 1, 0,
		       q6voice_tx_mixer_get, q6voice_tx_mixer_put),
};

static const struct snd_soc_dapm_widget q6voice_dapm_widgets[] = {
	SND_SOC_DAPM_MIXER("TERT_MI2S_RX_Voice Mixer", SND_SOC_NOPM, 0, 0,
			   tert_mi2s_rx_voice_mixer, ARRAY_SIZE(tert_mi2s_rx_voice_mixer)),
	SND_SOC_DAPM_MIXER("RX_CDC_DMA_RX_0_Voice Mixer", SND_SOC_NOPM, 0, 0,
			   rx_cdc_dma_rx_0_voice_mixer, ARRAY_SIZE(rx_cdc_dma_rx_0_voice_mixer)),
	SND_SOC_DAPM_MIXER("SLIM_7_RX_Voice Mixer", SND_SOC_NOPM, 0, 0,
			   slim_7_rx_voice_mixer, ARRAY_SIZE(slim_7_rx_voice_mixer)),
	SND_SOC_DAPM_MIXER("USB_AUDIO_RX_Voice Mixer", SND_SOC_NOPM, 0, 0,
			   usb_rx_voice_mixer, ARRAY_SIZE(usb_rx_voice_mixer)),
	SND_SOC_DAPM_MIXER("VoiceMMode1_Tx Mixer", SND_SOC_NOPM, 0, 0,
			   mmode1_tx_voice_mixer, ARRAY_SIZE(mmode1_tx_voice_mixer)),
	SND_SOC_DAPM_MIXER("VoiceMMode2_Tx Mixer", SND_SOC_NOPM, 0, 0,
			   mmode2_tx_voice_mixer, ARRAY_SIZE(mmode2_tx_voice_mixer)),
};

static const struct snd_soc_dapm_route q6voice_dapm_routes[] = {
	/* RX routes: FE -> Voice Mixer -> BE */
	{"TERT_MI2S_RX_Voice Mixer", "VoiceMMode1", "VoiceMMode1 Playback"},
	{"TERT_MI2S_RX_Voice Mixer", "VoiceMMode2", "VoiceMMode2 Playback"},
	{"TERT_MI2S_RX", NULL, "TERT_MI2S_RX_Voice Mixer"},

	{"RX_CDC_DMA_RX_0_Voice Mixer", "VoiceMMode1", "VoiceMMode1 Playback"},
	{"RX_CDC_DMA_RX_0_Voice Mixer", "VoiceMMode2", "VoiceMMode2 Playback"},
	{"RX_CODEC_DMA_RX_0", NULL, "RX_CDC_DMA_RX_0_Voice Mixer"},

	{"SLIM_7_RX_Voice Mixer", "VoiceMMode1", "VoiceMMode1 Playback"},
	{"SLIM_7_RX_Voice Mixer", "VoiceMMode2", "VoiceMMode2 Playback"},
	{"SLIMBUS_7_RX", NULL, "SLIM_7_RX_Voice Mixer"},

	{"USB_AUDIO_RX_Voice Mixer", "VoiceMMode1", "VoiceMMode1 Playback"},
	{"USB_AUDIO_RX_Voice Mixer", "VoiceMMode2", "VoiceMMode2 Playback"},
	{"USB_RX", NULL, "USB_AUDIO_RX_Voice Mixer"},

	/* TX routes: BE -> Voice Tx Mixer -> FE */
	{"VoiceMMode1_Tx Mixer", "TX_CDC_DMA_TX_3_MMode1", "TX_CODEC_DMA_TX_3"},
	{"VoiceMMode1_Tx Mixer", "TX_CDC_DMA_TX_4_MMode1", "TX_CODEC_DMA_TX_3"},
	{"VoiceMMode1_Tx Mixer", "SLIM_7_TX_MMode1", "SLIMBUS_7_TX"},
	{"VoiceMMode1_Tx Mixer", "USB_AUDIO_TX_MMode1", "USB_TX"},
	{"VoiceMMode1 Capture", NULL, "VoiceMMode1_Tx Mixer"},

	{"VoiceMMode2_Tx Mixer", "TX_CDC_DMA_TX_3_MMode2", "TX_CODEC_DMA_TX_3"},
	{"VoiceMMode2_Tx Mixer", "TX_CDC_DMA_TX_4_MMode2", "TX_CODEC_DMA_TX_3"},
	{"VoiceMMode2_Tx Mixer", "SLIM_7_TX_MMode2", "SLIMBUS_7_TX"},
	{"VoiceMMode2_Tx Mixer", "USB_AUDIO_TX_MMode2", "USB_TX"},
	{"VoiceMMode2 Capture", NULL, "VoiceMMode2_Tx Mixer"},
};

/* ---- Mute/Volume Mixer Controls expected by audio_hw_primary ---- */

static int q6voice_mute_info(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 3;
	uinfo->value.integer.min = -1;
	uinfo->value.integer.max = 0x7fffffff;
	return 0;
}

static struct q6voice_session *q6voice_session_for_vsid(long vsid)
{
	if (vsid == 0x11DC5000)
		return &g_sessions[Q6VOICE_PATH_MMODE2];
	return &g_sessions[Q6VOICE_PATH_MMODE1];
}

static u16 q6voice_extract_ramp(struct snd_ctl_elem_value *ucontrol)
{
	long v2 = ucontrol->value.integer.value[2];
	long v1 = ucontrol->value.integer.value[1];

	if (v2 > 0 && v2 <= 5000)
		return (u16)v2;
	if (v1 > 0 && v1 <= 5000)
		return (u16)v1;
	return 0;
}

static int q6voice_tx_mute_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = g_sessions[0].tx_muted ? 1 : 0;
	ucontrol->value.integer.value[1] = -1;
	ucontrol->value.integer.value[2] = 0;
	return 0;
}

static int q6voice_tx_mute_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct q6voice_session *s = q6voice_session_for_vsid(ucontrol->value.integer.value[1]);
	bool mute = !!ucontrol->value.integer.value[0];
	u16 ramp = q6voice_extract_ramp(ucontrol);

	mutex_lock(&s->lock);
	s->tx_muted = mute;
	if (s->started && s->cvs_handle && g_cvs.adev) {
		struct q6voice_mute_v2_pkt pkt;

		memset(&pkt, 0, sizeof(pkt));
		q6voice_init_hdr(&pkt.hdr, sizeof(pkt), (u16)s->id, s->cvs_handle,
				 VSS_IVOLUME_CMD_MUTE_V2);
		pkt.direction = 0; /* TX */
		pkt.mute_flag = mute ? 1 : 0;
		pkt.ramp_duration = ramp;
		q6voice_apr_send_sync(&g_cvs, (struct apr_pkt *)&pkt, NULL);
	}
	mutex_unlock(&s->lock);
	return 1;
}

static int q6voice_rx_mute_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = g_sessions[0].rx_muted ? 1 : 0;
	ucontrol->value.integer.value[1] = -1;
	ucontrol->value.integer.value[2] = 0;
	return 0;
}

static int q6voice_rx_mute_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct q6voice_session *s = q6voice_session_for_vsid(ucontrol->value.integer.value[1]);
	bool mute = !!ucontrol->value.integer.value[0];
	u16 ramp = q6voice_extract_ramp(ucontrol);

	mutex_lock(&s->lock);
	s->rx_muted = mute;
	if (s->started && s->cvp_handle && g_cvp.adev) {
		struct q6voice_mute_v2_pkt pkt;

		memset(&pkt, 0, sizeof(pkt));
		q6voice_init_hdr(&pkt.hdr, sizeof(pkt), (u16)s->id, s->cvp_handle,
				 VSS_IVOLUME_CMD_MUTE_V2);
		pkt.direction = 1; /* RX */
		pkt.mute_flag = mute ? 1 : 0;
		pkt.ramp_duration = ramp;
		q6voice_apr_send_sync(&g_cvp, (struct apr_pkt *)&pkt, NULL);
	}
	mutex_unlock(&s->lock);
	return 1;
}

static int q6voice_rx_gain_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = g_sessions[0].rx_vol_step;
	ucontrol->value.integer.value[1] = -1;
	ucontrol->value.integer.value[2] = g_sessions[0].rx_vol_ramp;
	return 0;
}

static int q6voice_rx_gain_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct q6voice_session *s = q6voice_session_for_vsid(ucontrol->value.integer.value[1]);
	long vol = ucontrol->value.integer.value[0];
	u16 ramp = q6voice_extract_ramp(ucontrol);

	if (vol < 0)
		vol = 0;

	mutex_lock(&s->lock);
	s->rx_vol_step = (u32)vol;
	s->rx_vol_ramp = ramp;
	pr_info("q6voice: Voice Rx Gain set step=%u vsid=0x%lx ramp=%u (started=%d)\n",
		s->rx_vol_step, ucontrol->value.integer.value[1],
		s->rx_vol_ramp, s->started);
	if (s->started && s->cvp_handle && g_cvp.adev)
		q6voice_send_vol_step(s);
	mutex_unlock(&s->lock);
	return 1;
}

static int q6voice_sidetone_get(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = g_sidetone_enable ? 1 : 0;
	return 0;
}

static int q6voice_sidetone_put(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	g_sidetone_enable = !!ucontrol->value.integer.value[0];
	return 1;
}

static const struct snd_kcontrol_new q6voice_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Voice Tx Mute",
		.info = q6voice_mute_info,
		.get = q6voice_tx_mute_get,
		.put = q6voice_tx_mute_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Voice Rx Device Mute",
		.info = q6voice_mute_info,
		.get = q6voice_rx_mute_get,
		.put = q6voice_rx_mute_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Voice Rx Gain",
		.info = q6voice_mute_info,
		.get = q6voice_rx_gain_get,
		.put = q6voice_rx_gain_put,
	},
	SOC_SINGLE_EXT("Voice Sidetone Enable", SND_SOC_NOPM, 0, 1, 0,
		       q6voice_sidetone_get, q6voice_sidetone_put),
};

static const struct snd_soc_component_driver q6voice_dai_component = {
	.name = "q6voice-dai",
	.probe_order = SND_SOC_COMP_ORDER_LATE,
	.use_dai_pcm_id = 1,
	.open = q6voice_pcm_open,
	.pointer = q6voice_pcm_pointer,
	.controls = q6voice_controls,
	.num_controls = ARRAY_SIZE(q6voice_controls),
	.dapm_widgets = q6voice_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(q6voice_dapm_widgets),
	.dapm_routes = q6voice_dapm_routes,
	.num_dapm_routes = ARRAY_SIZE(q6voice_dapm_routes),
};

static void q6voice_unregister_ws(void *data)
{
	struct q6voice_session *s = data;

	wakeup_source_unregister(s->ws);
	s->ws = NULL;
}

static int q6voice_dai_probe(struct platform_device *pdev)
{
	int i, ret;

	for (i = 0; i < Q6VOICE_PATH_COUNT; i++) {
		mutex_init(&g_sessions[i].lock);
		g_sessions[i].ws = wakeup_source_register(NULL, "q6voice");
		ret = devm_add_action_or_reset(&pdev->dev, q6voice_unregister_ws,
					       &g_sessions[i]);
		if (ret)
			return ret;
	}

	return devm_snd_soc_register_component(&pdev->dev, &q6voice_dai_component,
					       q6voice_dais, ARRAY_SIZE(q6voice_dais));
}

static const struct of_device_id q6voice_dai_of_match[] = {
	{ .compatible = "qcom,q6voice-dais" },
	{},
};

static struct platform_driver q6voice_dai_driver = {
	.probe = q6voice_dai_probe,
	.driver = {
		.name = "q6voice-dai",
		.of_match_table = q6voice_dai_of_match,
	},
};

/* ---- APR Service Drivers (MVM / CVS / CVP) ---- */

static int q6mvm_probe(struct apr_device *adev)
{
	int ret;

	mutex_init(&g_mvm.lock);
	init_waitqueue_head(&g_mvm.wait);
	g_mvm.adev = adev;
	g_mvm.dev = &adev->dev;
	dev_info(&adev->dev, "q6voice: MVM APR service bound\n");
	ret = of_platform_populate(adev->dev.of_node, NULL, NULL, &adev->dev);
	if (!ret)
		q6voice_mhi_schedule_cfg();
	return ret;
}

static void q6mvm_remove(struct apr_device *adev)
{
	cancel_delayed_work_sync(&g_voice_mhi.cfg_work);
	mutex_lock(&g_voice_mhi.lock);
	g_voice_mhi.configured = false;
	mutex_unlock(&g_voice_mhi.lock);

	of_platform_depopulate(&adev->dev);
	g_mvm.adev = NULL;
}

static int q6mvm_callback(struct apr_device *adev, struct apr_resp_pkt *data)
{
	return q6voice_apr_callback(&g_mvm, data);
}

static int q6cvs_probe(struct apr_device *adev)
{
	mutex_init(&g_cvs.lock);
	init_waitqueue_head(&g_cvs.wait);
	g_cvs.adev = adev;
	g_cvs.dev = &adev->dev;
	dev_info(&adev->dev, "q6voice: CVS APR service bound\n");
	return 0;
}

static void q6cvs_remove(struct apr_device *adev)
{
	g_cvs.adev = NULL;
}

static int q6cvs_callback(struct apr_device *adev, struct apr_resp_pkt *data)
{
	return q6voice_apr_callback(&g_cvs, data);
}

static int q6cvp_probe(struct apr_device *adev)
{
	mutex_init(&g_cvp.lock);
	init_waitqueue_head(&g_cvp.wait);
	g_cvp.adev = adev;
	g_cvp.dev = &adev->dev;
	dev_info(&adev->dev, "q6voice: CVP APR service bound\n");
	return 0;
}

static void q6cvp_remove(struct apr_device *adev)
{
	g_cvp.adev = NULL;
}

static int q6cvp_callback(struct apr_device *adev, struct apr_resp_pkt *data)
{
	return q6voice_apr_callback(&g_cvp, data);
}

static const struct of_device_id q6mvm_of_match[] = {
	{ .compatible = "qcom,q6mvm" },
	{},
};
static const struct of_device_id q6cvs_of_match[] = {
	{ .compatible = "qcom,q6cvs" },
	{},
};
static const struct of_device_id q6cvp_of_match[] = {
	{ .compatible = "qcom,q6cvp" },
	{},
};

static struct apr_driver q6mvm_driver = {
	.probe = q6mvm_probe,
	.remove = q6mvm_remove,
	.callback = q6mvm_callback,
	.driver = { .name = "qcom-q6mvm", .of_match_table = q6mvm_of_match },
};
static struct apr_driver q6cvs_driver = {
	.probe = q6cvs_probe,
	.remove = q6cvs_remove,
	.callback = q6cvs_callback,
	.driver = { .name = "qcom-q6cvs", .of_match_table = q6cvs_of_match },
};
static struct apr_driver q6cvp_driver = {
	.probe = q6cvp_probe,
	.remove = q6cvp_remove,
	.callback = q6cvp_callback,
	.driver = { .name = "qcom-q6cvp", .of_match_table = q6cvp_of_match },
};

static int __init q6voice_init(void)
{
	int ret;

	mutex_init(&g_voice_mhi.lock);
	INIT_DELAYED_WORK(&g_voice_mhi.cfg_work, q6voice_mhi_cfg_work);

	ret = platform_driver_register(&q6voice_dai_driver);
	if (ret)
		return ret;
	ret = apr_driver_register(&q6mvm_driver);
	if (ret)
		return ret;
	ret = apr_driver_register(&q6cvs_driver);
	if (ret)
		return ret;
	ret = apr_driver_register(&q6cvp_driver);
	if (ret)
		return ret;
	ret = mhi_driver_register(&q6voice_mhi_driver);
	if (ret)
		pr_err("q6voice: mhi_driver_register failed: %d\n", ret);
	return 0;
}

static void __exit q6voice_exit(void)
{
	mhi_driver_unregister(&q6voice_mhi_driver);
	cancel_delayed_work_sync(&g_voice_mhi.cfg_work);
	if (g_voice_mhi.adsp_mapped && g_voice_mhi.adsp_dma_dev) {
		dma_unmap_resource(g_voice_mhi.adsp_dma_dev,
				   g_voice_mhi.iova_adsp_raw,
				   g_voice_mhi.mem_size, DMA_BIDIRECTIONAL, 0);
		put_device(g_voice_mhi.adsp_dma_dev);
		g_voice_mhi.adsp_dma_dev = NULL;
		g_voice_mhi.adsp_mapped = false;
	}
	apr_driver_unregister(&q6cvp_driver);
	apr_driver_unregister(&q6cvs_driver);
	apr_driver_unregister(&q6mvm_driver);
	platform_driver_unregister(&q6voice_dai_driver);
}

module_init(q6voice_init);
module_exit(q6voice_exit);
MODULE_DESCRIPTION("Q6Voice APR MVM/CVS/CVP + Voice MHI + ASoC FE DAI driver for SM8250");
MODULE_LICENSE("GPL");
