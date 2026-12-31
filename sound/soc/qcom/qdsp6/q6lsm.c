// SPDX-License-Identifier: GPL-2.0
/*
 * Qualcomm QDSP6 Listen Session Manager (LSM / SoundTrigger) APR +
 * ASoC FE DAI / PCM / 32-bit compat_ioctl driver for SM8250 Linux 6.18.
 */

#include <linux/atomic.h>
#include <linux/compat.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/soc/qcom/apr.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/wait.h>
#include <sound/asound.h>
#include <sound/control.h>
#include <sound/core.h>
#include <sound/lsm_params.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>
#include <dt-bindings/soc/qcom,apr.h>

#include "q6afe.h"
#include "q6core.h"
#include "q6dsp-common.h"
#include "q6lsm.h"

#define Q6LSM_DRV_NAME			"q6lsm-dai"
#define Q6LSM_TIMEOUT_MS		2000
#define Q6LSM_MAX_SESSIONS		8
#define Q6LSM_MIN_SESSION_ID		1
#define Q6LSM_MAX_CONFIDENCE		20
#define Q6LSM_MAX_STATUS_PAYLOAD_SIZE	256
#define Q6LSM_MAX_MODEL_SIZE		(16 * 1024 * 1024)
#define Q6LSM_MAX_PARAM_SIZE		(64 * 1024)
#define Q6LSM_MAX_APP_TYPES		16
#define Q6LSM_MAX_USR_CTRL_CNT		128
#define Q6LSM_MAX_TOPOLOGIES		16
#define Q6LSM_BE_NAME_MAX_LEN		24

#define Q6LSM_CAPTURE_MIN_PERIODS	2
#define Q6LSM_CAPTURE_MAX_PERIODS	8
#define Q6LSM_CAPTURE_MIN_PERIOD_SIZE	320
#define Q6LSM_CAPTURE_MAX_PERIOD_SIZE	61440

#define Q6LSM_SAMPLE_RATE_DEFAULT	16000
#define Q6LSM_PARAM_MINOR_VER_1		1
#define Q6LSM_PARAM_MINOR_VER_2		2
#define Q6LSM_INSTANCE_ID_0		0
#define Q6LSM_API_VERSION_V3		3
#define Q6LSM_INVALID_PORT_ID		0xFFFF
#define Q6LSM_ADM_LSM_PORT_ID		0xADCB
#define Q6LSM_AFE_VA_CDC_DMA_TX_0	0xB021
#define Q6LSM_AFE_VA_CDC_DMA_TX_1	0xB023
#define Q6LSM_AFE_VA_CDC_DMA_TX_2	0xB025
#define Q6LSM_AFE_TX_CDC_DMA_TX_3	0xB037
#define Q6LSM_AFE_TERT_MI2S_TX		0x1005
#define Q6LSM_AFE_QUAT_MI2S_TX		0x1007

#define Q6LSM_ADSP_MEM_POOL_SHMEM8_4K	3

/* APR LSM service opcodes */
#define LSM_SESSION_CMD_SHARED_MEM_MAP_REGIONS		0x00012A7F
#define LSM_SESSION_CMDRSP_SHARED_MEM_MAP_REGIONS	0x00012A80
#define LSM_SESSION_CMD_SHARED_MEM_UNMAP_REGIONS	0x00012A81
#define LSM_SESSION_CMD_OPEN_TX				0x00012A82
#define LSM_SESSION_CMD_SET_PARAMS			0x00012A83
#define LSM_SESSION_CMD_REGISTER_SOUND_MODEL		0x00012A84
#define LSM_SESSION_CMD_DEREGISTER_SOUND_MODEL		0x00012A85
#define LSM_SESSION_CMD_START				0x00012A86
#define LSM_SESSION_CMD_STOP				0x00012A87
#define LSM_SESSION_CMD_CLOSE_TX			0x00012A88
#define LSM_SESSION_CMD_EOB				0x00012A89
#define LSM_SESSION_CMD_READ				0x00012A8A
#define LSM_SESSION_CMD_OPEN_TX_V2			0x00012A8B
#define LSM_CMD_ADD_TOPOLOGIES				0x00012A8C
#define LSM_SESSION_CMD_SET_PARAMS_V2			0x00012A8F
#define LSM_SESSION_CMD_GET_PARAMS_V2			0x00012A90
#define LSM_SESSION_CMDRSP_GET_PARAMS_V2		0x00012A91
#define LSM_SESSION_CMD_SET_PARAMS_V3			0x00012A92
#define LSM_SESSION_CMD_GET_PARAMS_V3			0x00012A93
#define LSM_SESSION_CMDRSP_GET_PARAMS_V3		0x00012A94
#define LSM_SESSION_CMD_OPEN_TX_V3			0x00012A95

#define LSM_SESSION_EVENT_DETECTION_STATUS		0x00012B00
#define LSM_SESSION_EVENT_DETECTION_STATUS_V2		0x00012B01
#define LSM_DATA_EVENT_READ_DONE			0x00012B02
#define LSM_SESSION_EVENT_DETECTION_STATUS_V3		0x00012B04
#define LSM_SESSION_DETECTION_ENGINE_GENERIC_EVENT	0x00012B06

#define LSM_MODULE_ID_VOICE_WAKEUP			0x00012C00
#define LSM_PARAM_ID_ENDPOINT_DETECT_THRESHOLD		0x00012C01
#define LSM_PARAM_ID_OPERATION_MODE			0x00012C02
#define LSM_PARAM_ID_GAIN				0x00012C03
#define LSM_PARAM_ID_CONNECT_TO_PORT			0x00012C04
#define LSM_PARAM_ID_MIN_CONFIDENCE_LEVELS		0x00012C07
#define LSM_MODULE_ID_LAB				0x00012C08
#define LSM_PARAM_ID_LAB_ENABLE				0x00012C09
#define LSM_PARAM_ID_LAB_CONFIG				0x00012C0A
#define LSM_MODULE_ID_FRAMEWORK				0x00012C0E
#define LSM_PARAM_ID_POLLING_ENABLE			0x00012C1B
#define LSM_PARAM_ID_MEDIA_FMT				0x00012C1E
#define LSM_PARAM_ID_FWK_MODE_CONFIG			0x00012C27
#define LSM_PARAM_ID_LAB_OUTPUT_CHANNEL_CONFIG		0x00012C2D
#define LSM_PARAM_ID_MEDIA_FMT_V2			0x00012C32

#define Q6LSM_TOKEN_MMAP_TAG				0xFE
#define Q6LSM_TOKEN_SESSION(s)				((u32)(s))
#define Q6LSM_TOKEN_MMAP(s)				(((u32)(s) << 8) | Q6LSM_TOKEN_MMAP_TAG)
#define Q6LSM_PORT(s)					((((u16)(s) << 8) & 0xFF00) | (u16)(s))

#define Q6LSM_CHECK_SESSION(s) \
	((s) < Q6LSM_MIN_SESSION_ID || (s) > Q6LSM_MAX_SESSIONS)

enum q6lsm_cmd_state {
	Q6LSM_CMD_CLEARED = 0,
	Q6LSM_CMD_WAIT_RESP = 1,
};

struct q6lsm_mem_mapping_hdr {
	u32 data_payload_addr_lsw;
	u32 data_payload_addr_msw;
	u32 mem_map_handle;
} __packed;

struct q6lsm_param_hdr_v2 {
	u32 module_id;
	u32 param_id;
	u32 param_size;
} __packed;

struct q6lsm_param_hdr_v3 {
	u32 module_id;
	u16 instance_id;
	u16 reserved;
	u32 param_id;
	u32 param_size;
} __packed;

struct q6lsm_mmap_region_payload {
	u32 shm_addr_lsw;
	u32 shm_addr_msw;
	u32 mem_size_bytes;
} __packed;

struct q6lsm_cmd_mmap_regions {
	struct apr_hdr hdr;
	u16 mem_pool_id;
	u16 num_regions;
	u32 property_flag;
	struct q6lsm_mmap_region_payload region;
} __packed;

struct q6lsm_cmd_add_topologies {
	struct apr_hdr hdr;
	u32 data_payload_addr_lsw;
	u32 data_payload_addr_msw;
	u32 mem_map_handle;
	u32 buffer_size;
} __packed;

struct q6lsm_cmd_unmap_regions {
	struct apr_hdr hdr;
	u32 mem_map_handle;
} __packed;

struct q6lsm_cmd_open_tx {
	struct apr_hdr hdr;
	u16 app_id;
	u16 reserved;
	u32 sampling_rate;
} __packed;

struct q6lsm_cmd_open_tx_v2 {
	struct apr_hdr hdr;
	u32 topology_id;
} __packed;

struct q6lsm_stage_open_info {
	u32 topology_id;
	u32 island_enable;
} __packed;

struct q6lsm_cmd_open_tx_v3 {
	struct apr_hdr hdr;
	u32 num_stages;
	struct q6lsm_stage_open_info stages[];
} __packed;

struct q6lsm_cmd_set_params_v2 {
	struct apr_hdr hdr;
	u32 payload_size;
	struct q6lsm_mem_mapping_hdr mem_hdr;
	u8 param_data[];
} __packed;

struct q6lsm_cmd_set_params_v3 {
	struct apr_hdr hdr;
	struct q6lsm_mem_mapping_hdr mem_hdr;
	u32 payload_size;
	u8 param_data[];
} __packed;

struct q6lsm_cmd_get_params_v2 {
	struct apr_hdr hdr;
	struct q6lsm_mem_mapping_hdr mem_hdr;
	struct q6lsm_param_hdr_v2 param_info;
} __packed;

struct q6lsm_cmd_get_params_v3 {
	struct apr_hdr hdr;
	struct q6lsm_mem_mapping_hdr mem_hdr;
	struct q6lsm_param_hdr_v3 param_info;
} __packed;

struct q6lsm_cmd_reg_snd_model {
	struct apr_hdr hdr;
	u32 model_size;
	u32 model_addr_lsw;
	u32 model_addr_msw;
	u32 mem_map_handle;
} __packed;

struct q6lsm_cmd_read {
	struct apr_hdr hdr;
	u32 buf_addr_lsw;
	u32 buf_addr_msw;
	u32 mem_map_handle;
	u32 buf_size;
} __packed;

struct q6lsm_cmd_read_done {
	u32 status;
	u32 buf_addr_lsw;
	u32 buf_addr_msw;
	u32 mem_map_handle;
	u32 total_size;
	u32 offset;
} __packed;

struct q6lsm_param_op_mode {
	u32 minor_version;
	u16 mode;
	u16 reserved;
} __packed;

struct q6lsm_param_connect_to_port {
	u32 minor_version;
	u16 port_id;
	u16 unprocessed_data;
} __packed;

struct q6lsm_param_poll_enable {
	u32 minor_version;
	u32 polling_enable;
} __packed;

struct q6lsm_param_fwk_mode_cfg {
	u32 minor_version;
	u32 mode;
} __packed;

struct q6lsm_param_epd_thres {
	u32 minor_version;
	u32 epd_begin;
	u32 epd_end;
} __packed;

struct q6lsm_param_gain {
	u32 minor_version;
	u16 gain;
	u16 reserved;
} __packed;

struct q6lsm_param_lab_enable {
	u16 enable;
	u16 reserved;
} __packed;

struct q6lsm_param_lab_config {
	u32 minor_version;
	u32 wake_up_latency_ms;
} __packed;

struct q6lsm_param_lab_out_ch_cfg {
	u32 minor_version;
	u32 num_channels;
	u8 channel_indices[];
} __packed;

struct q6lsm_param_det_event_type {
	u32 minor_version;
	u32 event_type;
	u32 mode;
} __packed;

struct q6lsm_param_media_fmt_v2 {
	u32 minor_version;
	u32 sample_rate;
	u16 bit_width;
	u16 num_channels;
	u8 channel_mapping[];
} __packed;

struct q6lsm_dma_buf {
	void *virt;
	dma_addr_t phys;
	u64 dsp_addr;
	size_t size;
	u32 mem_map_handle;
};

struct q6lsm_stage_cfg {
	u32 app_type;
	u32 lpi_enable;
	struct q6lsm_dma_buf model_buf;
	struct q6lsm_dma_buf cal_buf;
};

struct q6lsm_cal_entry {
	u32 app_type;
	void *data;
	size_t size;
};

struct q6lsm_hw_params {
	u32 sample_rate;
	u16 bit_width;
	u16 num_chs;
	u32 period_size;
	u32 period_count;
};

struct q6lsm_topology_entry {
	u32 app_type;
	u32 acdb_id;
	u32 topology_id;
};

struct q6lsm_app_type_entry {
	u32 app_type;
	u32 sample_rate;
	u32 bit_width;
	u32 num_out_channels;
};

struct q6lsm_stream_app_type_cfg {
	u32 app_type;
	u32 acdb_dev_id;
	u32 sample_rate;
	u32 be_id;
};

struct q6lsm_be_dai_name {
	u32 be_id;
	char be_name[Q6LSM_BE_NAME_MAX_LEN];
};

struct q6lsm_client {
	int session;
	int fe_id;
	struct device *dma_dev;
	struct mutex cmd_lock;
	wait_queue_head_t cmd_wait;
	atomic_t cmd_state;
	u32 cmd_err_code;
	u32 mmap_handle_rsp;
	bool opened;
	bool started;
	bool use_topology;
	bool lab_enable;
	bool lab_started;
	bool poll_enable;
	u16 mode;
	u16 connect_to_port;
	u16 unprocessed_data;
	u32 app_id;
	u32 event_mode;
	u32 event_type;
	u32 num_stages;
	u8 num_confidence_levels;
	u8 *confidence_levels;
	struct q6lsm_stage_cfg stage_cfg[LSM_MAX_STAGES_PER_SESSION];
	struct q6lsm_dma_buf lab_buf;
	struct q6lsm_hw_params in_hw_params;
	struct q6lsm_hw_params out_hw_params;
	void *get_param_payload;
	size_t get_param_size;
	void *priv;
};

struct q6lsm_priv {
	struct snd_pcm_substream *substream;
	struct q6lsm_client *client;
	struct snd_lsm_event_status_v3 *event_status;
	struct snd_lsm_event_status *det_event;
	spinlock_t event_lock;
	wait_queue_head_t event_wait;
	unsigned long event_avail;
	atomic_t event_wait_stop;
	spinlock_t lab_lock;
	wait_queue_head_t period_wait;
	atomic_t buf_count;
	atomic_t read_abort;
	u32 dma_write;
	u32 appl_cnt;
	u32 xrun_count;
	u32 xrun_index;
	struct mutex api_lock;
};

struct q6lsm_global {
	struct apr_device *adev;
	struct device *dev;
	struct device *dma_dev;
	u64 smmu_sid;
	struct mutex lock;
	spinlock_t adev_lock;
	spinlock_t session_lock;
	struct q6lsm_client *sessions[Q6LSM_MAX_SESSIONS + 1];

	struct q6lsm_topology_entry topologies[Q6LSM_MAX_TOPOLOGIES];
	u32 num_topologies;
	u32 last_topology_id;

	void *custom_topo;
	size_t custom_topo_size;
	bool custom_topo_pending;


	struct q6lsm_cal_entry lsm_cals[Q6LSM_MAX_TOPOLOGIES];
	u32 num_lsm_cals;

	bool instance_id_supported;

	struct q6lsm_app_type_entry app_types[Q6LSM_MAX_APP_TYPES];
	u32 num_app_types;
	struct q6lsm_stream_app_type_cfg stream_app_cfg[Q6LSM_MAX_SESSIONS];
	u16 stream_unprocessed[Q6LSM_MAX_SESSIONS];

	u32 lsm_port_idx[Q6LSM_MAX_SESSIONS];
	u32 lsm_mixer_en[Q6LSM_MAX_SESSIONS];
	u32 lpi_enable;
	u32 va_tx0_ch;
	u32 va_mic_clk;
	u32 ec_ref_mux;
	u32 ec_ref_ch;
	u32 ec_ref_fmt;
	u32 ec_ref_rate;
};

static struct q6lsm_global g_lsm;

static const struct q6lsm_be_dai_name q6lsm_be_dai_names[] = {
	{ 0, "VA_CDC_DMA_TX_0" },
	{ 1, "VA_CDC_DMA_TX_1" },
	{ 2, "VA_CDC_DMA_TX_2" },
	{ 3, "TX_CDC_DMA_TX_3" },
	{ 4, "RX_CDC_DMA_RX_0" },
	{ 5, "TERT_MI2S_RX" },
	{ 6, "TERT_MI2S_TX" },
	{ 7, "SLIM_7_RX" },
	{ 8, "SLIM_7_TX" },
	{ 9, "ADM_LSM_TX" },
};

static const char *const q6lsm_port_text[] = {
	"None",
	"SLIMBUS_0_TX",
	"SLIMBUS_1_TX",
	"SLIMBUS_2_TX",
	"SLIMBUS_3_TX",
	"SLIMBUS_4_TX",
	"SLIMBUS_5_TX",
	"TERT_MI2S_TX",
	"QUAT_MI2S_TX",
	"ADM_LSM_TX",
	"INT3_MI2S_TX",
	"VA_CDC_DMA_TX_0",
	"VA_CDC_DMA_TX_1",
	"VA_CDC_DMA_TX_2",
	"TX_CDC_DMA_TX_3",
	"QUIN_TDM_TX_0",
	"TERT_TDM_TX_0",
};

static const char *const q6lsm_ec_mux_text[] = {
	"None", "TERT_MI2S_RX", "RX_CDC_DMA_RX_0", "SLIM_7_RX"
};
static const char *const q6lsm_ec_ch_text[] = {
	"Zero", "One", "Two", "Three", "Four"
};
static const char *const q6lsm_ec_fmt_text[] = {
	"0", "S16_LE", "S24_LE", "S24_3LE", "S32_LE"
};
static const char *const q6lsm_ec_rate_text[] = {
	"0", "8000", "16000", "32000", "44100", "48000"
};

static const unsigned int q6lsm_supported_rates[] = { 16000, 48000 };

static const struct snd_pcm_hw_constraint_list q6lsm_rate_constraints = {
	.count = ARRAY_SIZE(q6lsm_supported_rates),
	.list = q6lsm_supported_rates,
};

static const struct snd_pcm_hardware q6lsm_pcm_hw = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_BLOCK_TRANSFER |
		SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_PAUSE |
		SNDRV_PCM_INFO_RESUME,
	.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE,
	.rates = SNDRV_PCM_RATE_16000 | SNDRV_PCM_RATE_48000,
	.rate_min = 16000,
	.rate_max = 48000,
	.channels_min = LSM_INPUT_NUM_CHANNELS_MIN,
	.channels_max = LSM_INPUT_NUM_CHANNELS_MAX,
	.buffer_bytes_max = Q6LSM_CAPTURE_MAX_PERIODS *
			    Q6LSM_CAPTURE_MAX_PERIOD_SIZE,
	.period_bytes_min = Q6LSM_CAPTURE_MIN_PERIOD_SIZE,
	.period_bytes_max = Q6LSM_CAPTURE_MAX_PERIOD_SIZE,
	.periods_min = Q6LSM_CAPTURE_MIN_PERIODS,
	.periods_max = Q6LSM_CAPTURE_MAX_PERIODS,
};

static u16 q6lsm_port_idx_to_afe_id(u32 idx)
{
	switch (idx) {
	case 7:
		return Q6LSM_AFE_TERT_MI2S_TX;
	case 8:
		return Q6LSM_AFE_QUAT_MI2S_TX;
	case 9:
		return Q6LSM_ADM_LSM_PORT_ID;
	case 11:
		return Q6LSM_AFE_VA_CDC_DMA_TX_0;
	case 12:
		return Q6LSM_AFE_VA_CDC_DMA_TX_1;
	case 13:
		return Q6LSM_AFE_VA_CDC_DMA_TX_2;
	case 14:
		return Q6LSM_AFE_TX_CDC_DMA_TX_3;
	default:
		return Q6LSM_INVALID_PORT_ID;
	}
}

void q6lsm_set_instance_id_support(bool supported)
{
	WRITE_ONCE(g_lsm.instance_id_supported, supported);
}
EXPORT_SYMBOL_GPL(q6lsm_set_instance_id_support);

static bool q6lsm_instance_id_supported(void)
{
	return READ_ONCE(g_lsm.instance_id_supported);
}

static bool q6lsm_multi_stage_supported(void)
{
	struct q6core_svc_api_info ainfo = { 0 };
	int ret;

	ret = q6core_get_svc_api_info(APR_SVC_LSM, &ainfo);
	pr_debug("q6lsm: APR_SVC_LSM api query ret=%d ver=%u branch=%u iid=%d\n",
		 ret, ainfo.api_version, ainfo.api_branch_version,
		 q6lsm_instance_id_supported());
	if (ret == 0 && ainfo.api_version >= Q6LSM_API_VERSION_V3)
		return true;
	return false;
}

int q6lsm_set_custom_topologies(const void *data, size_t size)
{
	void *copy;

	if (!data || !size || size > Q6LSM_MAX_MODEL_SIZE)
		return -EINVAL;

	copy = kmemdup(data, size, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;

	mutex_lock(&g_lsm.lock);
	kfree(g_lsm.custom_topo);
	g_lsm.custom_topo = copy;
	g_lsm.custom_topo_size = size;
	g_lsm.custom_topo_pending = true;
	mutex_unlock(&g_lsm.lock);

	pr_debug("q6lsm: cached LSM custom topologies (%zu bytes)\n", size);
	return 0;
}
EXPORT_SYMBOL_GPL(q6lsm_set_custom_topologies);

int q6lsm_set_lsm_cal(u32 app_type, const void *data, size_t size)
{
	void *copy;
	u32 i;

	if (!data || !size || size > Q6LSM_MAX_MODEL_SIZE)
		return -EINVAL;

	copy = kmemdup(data, size, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;

	mutex_lock(&g_lsm.lock);
	for (i = 0; i < g_lsm.num_lsm_cals; i++) {
		if (g_lsm.lsm_cals[i].app_type == app_type) {
			kfree(g_lsm.lsm_cals[i].data);
			g_lsm.lsm_cals[i].data = copy;
			g_lsm.lsm_cals[i].size = size;
			mutex_unlock(&g_lsm.lock);
			return 0;
		}
	}
	if (g_lsm.num_lsm_cals < Q6LSM_MAX_TOPOLOGIES) {
		i = g_lsm.num_lsm_cals++;
		g_lsm.lsm_cals[i].app_type = app_type;
		g_lsm.lsm_cals[i].data = copy;
		g_lsm.lsm_cals[i].size = size;
		mutex_unlock(&g_lsm.lock);
		pr_debug("q6lsm: cached lsm_cal app_type=%u size=%zu\n",
			 app_type, size);
		return 0;
	}
	mutex_unlock(&g_lsm.lock);
	kfree(copy);
	return -ENOSPC;
}
EXPORT_SYMBOL_GPL(q6lsm_set_lsm_cal);

int q6lsm_set_topology(u32 app_type, u32 acdb_id, u32 topology_id)
{
	u32 i;

	if (!topology_id)
		return -EINVAL;

	mutex_lock(&g_lsm.lock);
	g_lsm.last_topology_id = topology_id;
	for (i = 0; i < g_lsm.num_topologies; i++) {
		if (g_lsm.topologies[i].app_type == app_type) {
			g_lsm.topologies[i].acdb_id = acdb_id;
			g_lsm.topologies[i].topology_id = topology_id;
			mutex_unlock(&g_lsm.lock);
			pr_debug("q6lsm: updated topology app_type=%u acdb=%u topo=0x%x\n",
				 app_type, acdb_id, topology_id);
			return 0;
		}
	}

	if (g_lsm.num_topologies < Q6LSM_MAX_TOPOLOGIES) {
		i = g_lsm.num_topologies++;
		g_lsm.topologies[i].app_type = app_type;
		g_lsm.topologies[i].acdb_id = acdb_id;
		g_lsm.topologies[i].topology_id = topology_id;
		mutex_unlock(&g_lsm.lock);
		pr_debug("q6lsm: cached topology app_type=%u acdb=%u topo=0x%x\n",
			 app_type, acdb_id, topology_id);
		return 0;
	}
	mutex_unlock(&g_lsm.lock);
	return -ENOSPC;
}
EXPORT_SYMBOL_GPL(q6lsm_set_topology);

static int q6lsm_get_topology(u32 app_type, u32 *topology_id)
{
	u32 i;
	int ret = -ENOENT;

	mutex_lock(&g_lsm.lock);
	if (app_type == 0) {
		if (g_lsm.last_topology_id) {
			*topology_id = g_lsm.last_topology_id;
			ret = 0;
		}
		mutex_unlock(&g_lsm.lock);
		return ret;
	}
	for (i = 0; i < g_lsm.num_topologies; i++) {
		if (g_lsm.topologies[i].app_type == app_type) {
			*topology_id = g_lsm.topologies[i].topology_id;
			ret = 0;
			break;
		}
	}
	mutex_unlock(&g_lsm.lock);
	return ret;
}

static void q6lsm_init_hdr(struct q6lsm_client *client, struct apr_hdr *hdr,
			   u16 pkt_size, u32 opcode, u32 token)
{
	hdr->hdr_field = APR_SEQ_CMD_HDR_FIELD;
	hdr->src_port = Q6LSM_PORT(client->session);
	hdr->dest_port = Q6LSM_PORT(client->session);
	hdr->pkt_size = pkt_size;
	hdr->token = token;
	hdr->opcode = opcode;
}

static int q6lsm_apr_send_sync(struct q6lsm_client *client, void *pkt,
			       bool wait_resp)
{
	struct apr_hdr *hdr = pkt;
	unsigned long flags;
	int ret;

	if (!wait_resp) {
		spin_lock_irqsave(&g_lsm.adev_lock, flags);
		if (!g_lsm.adev) {
			spin_unlock_irqrestore(&g_lsm.adev_lock, flags);
			return -ENODEV;
		}
		ret = apr_send_pkt(g_lsm.adev, pkt);
		spin_unlock_irqrestore(&g_lsm.adev_lock, flags);
		return ret < 0 ? ret : 0;
	}

	mutex_lock(&client->cmd_lock);
	client->cmd_err_code = 0;
	atomic_set(&client->cmd_state, Q6LSM_CMD_WAIT_RESP);

	spin_lock_irqsave(&g_lsm.adev_lock, flags);
	if (!g_lsm.adev) {
		spin_unlock_irqrestore(&g_lsm.adev_lock, flags);
		atomic_set(&client->cmd_state, Q6LSM_CMD_CLEARED);
		mutex_unlock(&client->cmd_lock);
		return -ENODEV;
	}
	ret = apr_send_pkt(g_lsm.adev, pkt);
	spin_unlock_irqrestore(&g_lsm.adev_lock, flags);
	if (ret < 0) {
		atomic_set(&client->cmd_state, Q6LSM_CMD_CLEARED);
		mutex_unlock(&client->cmd_lock);
		pr_err("q6lsm: apr_send_pkt(0x%x) failed: %d\n", hdr->opcode, ret);
		return ret;
	}

	ret = wait_event_timeout(client->cmd_wait,
				 atomic_read(&client->cmd_state) == Q6LSM_CMD_CLEARED,
				 msecs_to_jiffies(Q6LSM_TIMEOUT_MS));
	if (!ret) {
		atomic_set(&client->cmd_state, Q6LSM_CMD_CLEARED);
		mutex_unlock(&client->cmd_lock);
		pr_err("q6lsm: APR cmd 0x%x timed out (session %d)\n",
		       hdr->opcode, client->session);
		return -ETIMEDOUT;
	}

	ret = client->cmd_err_code ? -EIO : 0;
	if (ret)
		pr_err("q6lsm: APR cmd 0x%x failed dsp status=0x%x (session %d)\n",
		       hdr->opcode, client->cmd_err_code, client->session);
	mutex_unlock(&client->cmd_lock);
	return ret;
}

static int q6lsm_send_simple_cmd(struct q6lsm_client *client, u32 opcode)
{
	struct apr_pkt pkt;

	memset(&pkt, 0, sizeof(pkt));
	q6lsm_init_hdr(client, &pkt.hdr, sizeof(pkt), opcode,
		       Q6LSM_TOKEN_SESSION(client->session));
	return q6lsm_apr_send_sync(client, &pkt, true);
}

static int q6lsm_dma_alloc_and_map(struct q6lsm_client *client,
				   struct q6lsm_dma_buf *buf, size_t len)
{
	struct q6lsm_cmd_mmap_regions cmd;
	size_t alloc_size = PAGE_ALIGN(len);
	int ret;

	if (!client->dma_dev || !alloc_size)
		return -EINVAL;

	buf->virt = dma_alloc_coherent(client->dma_dev, alloc_size,
				       &buf->phys, GFP_KERNEL);
	if (!buf->virt)
		return -ENOMEM;

	buf->size = alloc_size;
	buf->dsp_addr = (u64)buf->phys | (g_lsm.smmu_sid << 32);
	buf->mem_map_handle = 0;

	memset(&cmd, 0, sizeof(cmd));
	q6lsm_init_hdr(client, &cmd.hdr, sizeof(cmd),
		       LSM_SESSION_CMD_SHARED_MEM_MAP_REGIONS,
		       Q6LSM_TOKEN_MMAP(client->session));
	cmd.hdr.src_port = 0;
	cmd.hdr.dest_port = client->session;
	cmd.mem_pool_id = Q6LSM_ADSP_MEM_POOL_SHMEM8_4K;
	cmd.num_regions = 1;
	cmd.property_flag = 0;
	cmd.region.shm_addr_lsw = lower_32_bits(buf->dsp_addr);
	cmd.region.shm_addr_msw = upper_32_bits(buf->dsp_addr);
	cmd.region.mem_size_bytes = alloc_size;

	client->mmap_handle_rsp = 0;
	ret = q6lsm_apr_send_sync(client, &cmd, true);
	if (ret || !client->mmap_handle_rsp) {
		dma_free_coherent(client->dma_dev, buf->size, buf->virt, buf->phys);
		memset(buf, 0, sizeof(*buf));
		return ret ? ret : -ENOMEM;
	}

	buf->mem_map_handle = client->mmap_handle_rsp;
	return 0;
}

static void q6lsm_dma_unmap_and_free(struct q6lsm_client *client,
				     struct q6lsm_dma_buf *buf)
{
	struct q6lsm_cmd_unmap_regions cmd;

	if (!buf->virt)
		return;

	if (buf->mem_map_handle) {
		memset(&cmd, 0, sizeof(cmd));
		q6lsm_init_hdr(client, &cmd.hdr, sizeof(cmd),
			       LSM_SESSION_CMD_SHARED_MEM_UNMAP_REGIONS,
			       Q6LSM_TOKEN_MMAP(client->session));
		cmd.hdr.src_port = 0;
		cmd.hdr.dest_port = client->session;
		cmd.mem_map_handle = buf->mem_map_handle;
		q6lsm_apr_send_sync(client, &cmd, true);
	}

	dma_free_coherent(client->dma_dev, buf->size, buf->virt, buf->phys);
	memset(buf, 0, sizeof(*buf));
}

static int q6lsm_pack_params(u8 *dest, const struct q6lsm_param_hdr_v3 *info,
			     const u8 *data, size_t *len, u32 opcode)
{
	bool iid = q6lsm_instance_id_supported();
	size_t hdr_size = iid ? sizeof(struct q6lsm_param_hdr_v3) :
				sizeof(struct q6lsm_param_hdr_v2);

	if (*len < hdr_size)
		return -EINVAL;

	if (iid) {
		memcpy(dest, info, hdr_size);
	} else {
		struct q6lsm_param_hdr_v2 v2 = {
			.module_id = info->module_id,
			.param_id = info->param_id,
			.param_size = info->param_size,
		};

		if (opcode == LSM_SESSION_CMD_SET_PARAMS) {
			u16 sz16 = info->param_size;

			if (info->param_size > U16_MAX)
				return -EINVAL;
			v2.param_size = sz16;
		}
		memcpy(dest, &v2, hdr_size);
	}

	*len = hdr_size;
	if (data && info->param_size) {
		memcpy(dest + hdr_size, data, info->param_size);
		*len += info->param_size;
	}
	return 0;
}

static int q6lsm_set_params_raw(struct q6lsm_client *client,
				const struct q6lsm_mem_mapping_hdr *mem_hdr,
				const u8 *param_data, u32 param_size,
				u32 set_param_opcode)
{
	bool iid = q6lsm_instance_id_supported();
	u32 pkt_size;
	void *pkt;
	int ret;

	if (iid) {
		struct q6lsm_cmd_set_params_v3 *p;

		pkt_size = sizeof(*p) + (param_data ? param_size : 0);
		if (pkt_size > U16_MAX)
			return -EINVAL;
		pkt = kzalloc(pkt_size, GFP_KERNEL);
		if (!pkt)
			return -ENOMEM;
		p = pkt;
		q6lsm_init_hdr(client, &p->hdr, pkt_size,
			       LSM_SESSION_CMD_SET_PARAMS_V3,
			       Q6LSM_TOKEN_SESSION(client->session));
		p->payload_size = param_size;
		if (mem_hdr)
			p->mem_hdr = *mem_hdr;
		else if (param_data && param_size)
			memcpy(p->param_data, param_data, param_size);
	} else {
		struct q6lsm_cmd_set_params_v2 *p;

		pkt_size = sizeof(*p) + (param_data ? param_size : 0);
		if (pkt_size > U16_MAX)
			return -EINVAL;
		pkt = kzalloc(pkt_size, GFP_KERNEL);
		if (!pkt)
			return -ENOMEM;
		p = pkt;
		q6lsm_init_hdr(client, &p->hdr, pkt_size, set_param_opcode,
			       Q6LSM_TOKEN_SESSION(client->session));
		p->payload_size = param_size;
		if (mem_hdr)
			p->mem_hdr = *mem_hdr;
		else if (param_data && param_size)
			memcpy(p->param_data, param_data, param_size);
	}

	ret = q6lsm_apr_send_sync(client, pkt, true);
	kfree(pkt);
	return ret;
}

static int q6lsm_pack_and_set_params(struct q6lsm_client *client,
				     const struct q6lsm_param_hdr_v3 *info,
				     const u8 *data, u32 opcode)
{
	size_t max_len = sizeof(*info) + info->param_size;
	u8 *buf;
	int ret;

	buf = kzalloc(max_len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = q6lsm_pack_params(buf, info, data, &max_len, opcode);
	if (!ret)
		ret = q6lsm_set_params_raw(client, NULL, buf, max_len, opcode);

	kfree(buf);
	return ret;
}

static void q6lsm_flush_custom_topologies(struct q6lsm_client *client)
{
	void *lsm_copy = NULL;
	size_t lsm_sz = 0;
	int ret;

	mutex_lock(&g_lsm.lock);
	if (g_lsm.custom_topo_pending && g_lsm.custom_topo &&
	    g_lsm.custom_topo_size) {
		lsm_copy = kmemdup(g_lsm.custom_topo, g_lsm.custom_topo_size,
				   GFP_KERNEL);
		lsm_sz = g_lsm.custom_topo_size;
	}
	mutex_unlock(&g_lsm.lock);

	/* These are shared with the AFE, which knows what the ADSP has */
	ret = q6afe_load_core_topologies();
	if (ret && ret != -ENOENT)
		pr_warn("q6lsm: failed to load the core topologies: %d\n", ret);

	if (lsm_copy) {
		struct q6lsm_dma_buf buf = { 0 };

		ret = q6lsm_dma_alloc_and_map(client, &buf, lsm_sz);
		if (!ret) {
			struct q6lsm_cmd_add_topologies cmd = { 0 };

			memcpy(buf.virt, lsm_copy, lsm_sz);
			q6lsm_init_hdr(client, &cmd.hdr, sizeof(cmd),
				       LSM_CMD_ADD_TOPOLOGIES,
				       Q6LSM_TOKEN_SESSION(client->session));
			cmd.hdr.dest_port = 0;
			cmd.data_payload_addr_lsw = lower_32_bits(buf.dsp_addr);
			cmd.data_payload_addr_msw = upper_32_bits(buf.dsp_addr);
			cmd.mem_map_handle = buf.mem_map_handle;
			cmd.buffer_size = lsm_sz;
			ret = q6lsm_apr_send_sync(client, &cmd, true);
			q6lsm_dma_unmap_and_free(client, &buf);
			if (!ret) {
				mutex_lock(&g_lsm.lock);
				g_lsm.custom_topo_pending = false;
				mutex_unlock(&g_lsm.lock);
				pr_info("q6lsm: added LSM custom topologies (%zu bytes)\n",
					lsm_sz);
			}
		}
	}
	kfree(lsm_copy);
}

static int q6lsm_open_session(struct q6lsm_client *client)
{
	u32 topo_id = 0;
	int ret = -ENOENT;

	q6lsm_flush_custom_topologies(client);

	if (client->stage_cfg[0].app_type && q6lsm_multi_stage_supported() &&
	    client->num_stages >= 1 &&
	    client->num_stages <= LSM_MAX_STAGES_PER_SESSION) {
		size_t sz = sizeof(struct q6lsm_cmd_open_tx_v3) +
			    client->num_stages * sizeof(struct q6lsm_stage_open_info);
		struct q6lsm_cmd_open_tx_v3 *v3;
		u32 i;

		v3 = kzalloc(sz, GFP_KERNEL);
		if (!v3)
			return -ENOMEM;

		for (i = 0; i < client->num_stages; i++) {
			ret = q6lsm_get_topology(client->stage_cfg[i].app_type,
						 &topo_id);
			if (ret)
				break;
			v3->stages[i].topology_id = topo_id;
			v3->stages[i].island_enable = client->stage_cfg[i].lpi_enable;
		}

		if (!ret) {
			q6lsm_init_hdr(client, &v3->hdr, sz,
				       LSM_SESSION_CMD_OPEN_TX_V3,
				       Q6LSM_TOKEN_SESSION(client->session));
			v3->num_stages = client->num_stages;
			ret = q6lsm_apr_send_sync(client, v3, true);
			if (!ret)
				client->use_topology = true;
		}
		kfree(v3);
		if (!ret)
			return 0;
	}

	if (q6lsm_get_topology(client->stage_cfg[0].app_type, &topo_id) == 0 ||
	    q6lsm_get_topology(0, &topo_id) == 0) {
		struct q6lsm_cmd_open_tx_v2 v2;

		memset(&v2, 0, sizeof(v2));
		q6lsm_init_hdr(client, &v2.hdr, sizeof(v2),
			       LSM_SESSION_CMD_OPEN_TX_V2,
			       Q6LSM_TOKEN_SESSION(client->session));
		v2.topology_id = topo_id;
		ret = q6lsm_apr_send_sync(client, &v2, true);
		if (!ret) {
			client->use_topology = true;
			return 0;
		}
	}

	/* Fallback to legacy open_tx when no ACDB topology has been loaded */
	{
		struct q6lsm_cmd_open_tx open;

		memset(&open, 0, sizeof(open));
		q6lsm_init_hdr(client, &open.hdr, sizeof(open),
			       LSM_SESSION_CMD_OPEN_TX,
			       Q6LSM_TOKEN_SESSION(client->session));
		open.app_id = client->app_id;
		open.sampling_rate = Q6LSM_SAMPLE_RATE_DEFAULT;
		ret = q6lsm_apr_send_sync(client, &open, true);
		if (!ret)
			client->use_topology = false;
	}

	return ret;
}

static int q6lsm_queue_lab_buffer(struct q6lsm_priv *prtd, u32 idx)
{
	struct q6lsm_client *c = prtd->client;
	struct q6lsm_cmd_read cmd;
	u64 addr;

	if (!c->lab_buf.virt || idx >= c->out_hw_params.period_count)
		return -EINVAL;

	addr = c->lab_buf.dsp_addr + (idx * c->out_hw_params.period_size);
	memset(&cmd, 0, sizeof(cmd));
	q6lsm_init_hdr(c, &cmd.hdr, sizeof(cmd), LSM_SESSION_CMD_READ,
		       Q6LSM_TOKEN_SESSION(c->session));
	cmd.buf_addr_lsw = lower_32_bits(addr);
	cmd.buf_addr_msw = upper_32_bits(addr);
	cmd.mem_map_handle = c->lab_buf.mem_map_handle;
	cmd.buf_size = c->out_hw_params.period_size;
	return q6lsm_apr_send_sync(c, &cmd, false);
}

static void q6lsm_start_lab_buffers(struct q6lsm_priv *prtd, u16 status)
{
	struct q6lsm_client *c = prtd->client;

	if (status != LSM_VOICE_WAKEUP_STATUS_DETECTED || !c->lab_enable ||
	    !c->lab_buf.virt || c->lab_started)
		return;

	atomic_set(&prtd->read_abort, 0);
	atomic_set(&prtd->buf_count, 0);
	prtd->dma_write = 0;
	prtd->appl_cnt = 0;
	prtd->xrun_count = 0;
	prtd->xrun_index = 0;

	if (!q6lsm_queue_lab_buffer(prtd, 0))
		c->lab_started = true;
}

static void q6lsm_handle_event(struct q6lsm_client *client, u32 opcode,
			       const void *payload, u32 payload_size)
{
	struct q6lsm_priv *prtd = client->priv;
	unsigned long flags;

	if (!prtd)
		return;

	switch (opcode) {
	case LSM_DATA_EVENT_READ_DONE: {
		const struct q6lsm_cmd_read_done *rd = payload;
		u64 addr, base;
		u32 idx, buf_sz;

		if (payload_size < sizeof(*rd) || atomic_read(&prtd->read_abort))
			return;
		if (!client->lab_enable || !client->lab_buf.virt ||
		    !client->out_hw_params.period_size)
			return;

		addr = ((u64)rd->buf_addr_msw << 32) | rd->buf_addr_lsw;
		base = client->lab_buf.dsp_addr;
		buf_sz = client->out_hw_params.period_size;
		if (rd->mem_map_handle != client->lab_buf.mem_map_handle ||
		    addr < base ||
		    addr >= base + buf_sz * client->out_hw_params.period_count ||
		    rd->total_size > buf_sz)
			return;

		idx = (u32)(addr - base) / buf_sz;
		spin_lock_irqsave(&prtd->lab_lock, flags);
		prtd->dma_write += rd->total_size;
		atomic_inc(&prtd->buf_count);
		snd_pcm_period_elapsed(prtd->substream);
		wake_up(&prtd->period_wait);
		if (atomic_read(&prtd->buf_count) <
		    client->out_hw_params.period_count) {
			u32 next = (idx + 1) % client->out_hw_params.period_count;

			q6lsm_queue_lab_buffer(prtd, next);
		} else {
			if (!prtd->xrun_count)
				prtd->xrun_index = idx;
			prtd->xrun_count++;
		}
		spin_unlock_irqrestore(&prtd->lab_lock, flags);
		return;
	}
	case LSM_SESSION_EVENT_DETECTION_STATUS:
	case LSM_SESSION_EVENT_DETECTION_STATUS_V2:
	case LSM_SESSION_EVENT_DETECTION_STATUS_V3: {
		const u8 *b = payload;
		u32 ts_lsw = 0, ts_msw = 0, offset;
		u16 status, ev_sz;
		struct snd_lsm_event_status_v3 *tmp;

		if (opcode == LSM_SESSION_EVENT_DETECTION_STATUS) {
			if (payload_size < 4)
				return;
			status = b[0];
			ev_sz = b[2];
			offset = 4;
		} else if (opcode == LSM_SESSION_EVENT_DETECTION_STATUS_V2) {
			if (payload_size < 2)
				return;
			status = b[0];
			ev_sz = b[1];
			offset = 2;
		} else {
			if (payload_size < 10)
				return;
			ts_lsw = ((const u32 *)payload)[0];
			ts_msw = ((const u32 *)payload)[1];
			status = b[8];
			ev_sz = b[9];
			offset = 10;
		}

		if (ev_sz > Q6LSM_MAX_STATUS_PAYLOAD_SIZE ||
		    payload_size < offset + ev_sz)
			return;

		spin_lock_irqsave(&prtd->event_lock, flags);
		tmp = krealloc(prtd->event_status, sizeof(*tmp) + ev_sz,
			       GFP_ATOMIC);
		if (!tmp) {
			spin_unlock_irqrestore(&prtd->event_lock, flags);
			return;
		}
		prtd->event_status = tmp;
		tmp->timestamp_lsw = ts_lsw;
		tmp->timestamp_msw = ts_msw;
		tmp->status = status;
		tmp->payload_size = ev_sz;
		if (ev_sz)
			memcpy(tmp->payload, b + offset, ev_sz);
		prtd->event_avail = 1;
		spin_unlock_irqrestore(&prtd->event_lock, flags);
		wake_up(&prtd->event_wait);
		return;
	}
	case LSM_SESSION_DETECTION_ENGINE_GENERIC_EVENT: {
		const u16 *h = payload;
		const u8 *b = payload;
		u16 status, ev_sz;
		struct snd_lsm_event_status *tmp;

		if (payload_size < 4)
			return;
		status = h[0];
		ev_sz = h[1];
		if (ev_sz > Q6LSM_MAX_STATUS_PAYLOAD_SIZE ||
		    payload_size < 4 + ev_sz)
			return;

		spin_lock_irqsave(&prtd->event_lock, flags);
		tmp = krealloc(prtd->det_event, sizeof(*tmp) + ev_sz,
			       GFP_ATOMIC);
		if (!tmp) {
			spin_unlock_irqrestore(&prtd->event_lock, flags);
			return;
		}
		prtd->det_event = tmp;
		tmp->status = status;
		tmp->payload_size = ev_sz;
		if (ev_sz)
			memcpy(tmp->payload, b + 4, ev_sz);
		prtd->event_avail = 1;
		spin_unlock_irqrestore(&prtd->event_lock, flags);
		wake_up(&prtd->event_wait);
		return;
	}
	default:
		break;
	}
}

static int q6lsm_apr_callback(struct apr_device *adev, struct apr_resp_pkt *data)
{
	struct q6lsm_client *client = NULL;
	const u32 *payload = data->payload;
	u32 sid, opcode = data->hdr.opcode;
	unsigned long flags;

	if ((data->hdr.token & 0xFF) == Q6LSM_TOKEN_MMAP_TAG)
		sid = (data->hdr.token >> 8) & 0x0F;
	else if (data->hdr.dest_port)
		sid = data->hdr.dest_port & 0x0F;
	else
		sid = data->hdr.token & 0x0F;

	spin_lock_irqsave(&g_lsm.session_lock, flags);
	if (!Q6LSM_CHECK_SESSION(sid))
		client = g_lsm.sessions[sid];
	if (!client) {
		spin_unlock_irqrestore(&g_lsm.session_lock, flags);
		return 0;
	}

	if (opcode == LSM_SESSION_CMDRSP_SHARED_MEM_MAP_REGIONS) {
		if (payload && data->payload_size >= sizeof(u32))
			client->mmap_handle_rsp = payload[0];
		else
			client->cmd_err_code = 1;
		if (atomic_cmpxchg(&client->cmd_state, Q6LSM_CMD_WAIT_RESP,
				   Q6LSM_CMD_CLEARED) == Q6LSM_CMD_WAIT_RESP)
			wake_up(&client->cmd_wait);
	} else if (opcode == LSM_SESSION_CMDRSP_GET_PARAMS_V2 ||
		   opcode == LSM_SESSION_CMDRSP_GET_PARAMS_V3) {
		u32 min_sz = sizeof(u32) + (opcode == LSM_SESSION_CMDRSP_GET_PARAMS_V3 ?
					    sizeof(struct q6lsm_param_hdr_v3) :
					    sizeof(struct q6lsm_param_hdr_v2));
		u32 param_sz;

		if (payload && data->payload_size >= min_sz) {
			param_sz = (opcode == LSM_SESSION_CMDRSP_GET_PARAMS_V3) ?
				   payload[4] : payload[3];
			if (data->payload_size >= min_sz + param_sz &&
			    client->get_param_payload &&
			    client->get_param_size == param_sz) {
				memcpy(client->get_param_payload,
				       (const u8 *)payload + min_sz, param_sz);
				client->cmd_err_code = payload[0];
			} else {
				pr_err("q6lsm: GET_PARAMS rsp mismatch op=0x%x st=0x%x pkt=%u min=%u psz=%u req=%zu\n",
				       opcode, payload[0], data->payload_size,
				       min_sz, param_sz, client->get_param_size);
				client->cmd_err_code = payload[0] ? payload[0] : 1;
			}
		} else {
			client->cmd_err_code = 1;
		}
		if (atomic_cmpxchg(&client->cmd_state, Q6LSM_CMD_WAIT_RESP,
				   Q6LSM_CMD_CLEARED) == Q6LSM_CMD_WAIT_RESP)
			wake_up(&client->cmd_wait);
	} else if (opcode == APR_BASIC_RSP_RESULT) {
		if (payload && data->payload_size >= 2 * sizeof(u32))
			client->cmd_err_code = payload[1];
		if (atomic_cmpxchg(&client->cmd_state, Q6LSM_CMD_WAIT_RESP,
				   Q6LSM_CMD_CLEARED) == Q6LSM_CMD_WAIT_RESP)
			wake_up(&client->cmd_wait);
	} else if (payload && data->payload_size > 0) {
		q6lsm_handle_event(client, opcode, payload, data->payload_size);
	}

	spin_unlock_irqrestore(&g_lsm.session_lock, flags);
	return 0;
}

static struct q6lsm_client *q6lsm_alloc_client(void *priv, int fe_id)
{
	struct q6lsm_client *c;
	unsigned long flags;
	int n;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return NULL;

	mutex_init(&c->cmd_lock);
	init_waitqueue_head(&c->cmd_wait);
	c->priv = priv;
	c->fe_id = fe_id;
	c->event_type = LSM_DET_EVENT_TYPE_LEGACY;
	c->num_stages = 1;
	c->connect_to_port = Q6LSM_INVALID_PORT_ID;
	mutex_lock(&g_lsm.lock);
	c->dma_dev = g_lsm.dma_dev ? get_device(g_lsm.dma_dev) : NULL;
	mutex_unlock(&g_lsm.lock);

	spin_lock_irqsave(&g_lsm.session_lock, flags);
	for (n = Q6LSM_MIN_SESSION_ID; n <= Q6LSM_MAX_SESSIONS; n++) {
		if (!g_lsm.sessions[n]) {
			g_lsm.sessions[n] = c;
			c->session = n;
			break;
		}
	}
	spin_unlock_irqrestore(&g_lsm.session_lock, flags);

	if (!c->session) {
		mutex_destroy(&c->cmd_lock);
		kfree(c);
		return NULL;
	}
	return c;
}

static void q6lsm_free_client(struct q6lsm_client *c)
{
	unsigned long flags;
	u32 i;

	if (!c)
		return;

	/* Unmap while session is still registered so APR replies wake cmd_wait. */
	for (i = 0; i < LSM_MAX_STAGES_PER_SESSION; i++) {
		q6lsm_dma_unmap_and_free(c, &c->stage_cfg[i].model_buf);
		q6lsm_dma_unmap_and_free(c, &c->stage_cfg[i].cal_buf);
	}
	q6lsm_dma_unmap_and_free(c, &c->lab_buf);

	spin_lock_irqsave(&g_lsm.session_lock, flags);
	if (!Q6LSM_CHECK_SESSION(c->session) && g_lsm.sessions[c->session] == c)
		g_lsm.sessions[c->session] = NULL;
	spin_unlock_irqrestore(&g_lsm.session_lock, flags);

	if (c->dma_dev)
		put_device(c->dma_dev);
	kfree(c->confidence_levels);
	kfree(c->get_param_payload);
	mutex_destroy(&c->cmd_lock);
	kfree(c);
}

static int q6lsm_send_media_fmt_v2(struct q6lsm_client *c)
{
	static const u8 ch_map_default[] = {
		PCM_CHANNEL_FL, PCM_CHANNEL_FR, PCM_CHANNEL_FC,
		PCM_CHANNEL_LS, PCM_CHANNEL_RS, PCM_CHANNEL_LFE,
		PCM_CHANNEL_LB, PCM_CHANNEL_RB, PCM_CHANNEL_CS,
	};
	struct q6lsm_param_hdr_v3 hdr = {
		.module_id = LSM_MODULE_ID_FRAMEWORK,
		.instance_id = Q6LSM_INSTANCE_ID_0,
		.param_id = LSM_PARAM_ID_MEDIA_FMT_V2,
	};
	struct q6lsm_param_media_fmt_v2 *fmt;
	u32 ch = c->in_hw_params.num_chs;
	size_t len;
	u32 i;
	int ret;

	if (!c->use_topology || !ch || ch > LSM_INPUT_NUM_CHANNELS_MAX)
		return 0;

	len = ALIGN(sizeof(*fmt) + ch, 4);
	fmt = kzalloc(len, GFP_KERNEL);
	if (!fmt)
		return -ENOMEM;

	fmt->minor_version = Q6LSM_PARAM_MINOR_VER_1;
	fmt->sample_rate = c->in_hw_params.sample_rate;
	fmt->bit_width = c->in_hw_params.bit_width;
	fmt->num_channels = ch;
	if (ch == 1) {
		fmt->channel_mapping[0] = PCM_CHANNEL_FC;
	} else if (ch == 4) {
		fmt->channel_mapping[0] = PCM_CHANNEL_FL;
		fmt->channel_mapping[1] = PCM_CHANNEL_FR;
		fmt->channel_mapping[2] = PCM_CHANNEL_LS;
		fmt->channel_mapping[3] = PCM_CHANNEL_RS;
	} else {
		for (i = 0; i < ch; i++)
			fmt->channel_mapping[i] = ch_map_default[i];
	}

	hdr.param_size = len;
	ret = q6lsm_pack_and_set_params(c, &hdr, (const u8 *)fmt,
					LSM_SESSION_CMD_SET_PARAMS_V2);
	pr_debug("q6lsm: media_fmt_v2 sr=%u bw=%u ch=%u ret=%d\n",
		 fmt->sample_rate, fmt->bit_width, fmt->num_channels, ret);
	kfree(fmt);
	return ret;
}

static int q6lsm_set_lab_control(struct q6lsm_client *c, u32 module_id,
				 u16 instance_id, u32 enable)
{
	struct q6lsm_param_hdr_v3 hdr = {
		.module_id = module_id,
		.instance_id = instance_id,
		.param_id = LSM_PARAM_ID_LAB_ENABLE,
		.param_size = sizeof(struct q6lsm_param_lab_enable),
	};
	struct q6lsm_param_lab_enable en = { .enable = enable ? 1 : 0 };
	struct q6lsm_param_lab_config cfg = {
		.minor_version = Q6LSM_PARAM_MINOR_VER_1,
		.wake_up_latency_ms = 40,
	};
	u32 nch = c->out_hw_params.num_chs;
	int ret, ch_ret = 0;

	ret = q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&en,
					LSM_SESSION_CMD_SET_PARAMS);
	if (ret)
		return ret;
	if (!enable) {
		c->lab_enable = false;
		if (c->lab_buf.virt)
			q6lsm_dma_unmap_and_free(c, &c->lab_buf);
		return 0;
	}

	hdr.param_id = LSM_PARAM_ID_LAB_CONFIG;
	hdr.param_size = sizeof(cfg);
	ret = q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&cfg,
					LSM_SESSION_CMD_SET_PARAMS);
	if (ret) {
		en.enable = 0;
		hdr.param_id = LSM_PARAM_ID_LAB_ENABLE;
		hdr.param_size = sizeof(en);
		q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&en,
					  LSM_SESSION_CMD_SET_PARAMS);
		return ret;
	}

	if (!c->lab_buf.virt &&
	    c->out_hw_params.period_count &&
	    c->out_hw_params.period_size) {
		size_t bsz = (size_t)c->out_hw_params.period_count *
			     c->out_hw_params.period_size;

		ret = q6lsm_dma_alloc_and_map(c, &c->lab_buf, bsz);
		if (ret)
			return ret;
	}
	c->lab_enable = true;

	if (nch && nch <= LSM_INPUT_NUM_CHANNELS_MAX) {
		size_t plen = ALIGN(sizeof(struct q6lsm_param_lab_out_ch_cfg) +
				    nch, 4);
		struct q6lsm_param_lab_out_ch_cfg *chcfg;
		u32 ch_i;

		chcfg = kzalloc(plen, GFP_KERNEL);
		if (chcfg) {
			chcfg->minor_version = Q6LSM_PARAM_MINOR_VER_1;
			chcfg->num_channels = nch;
			chcfg->channel_indices[0] = 0xFF;
			for (ch_i = 1; ch_i < nch; ch_i++)
				chcfg->channel_indices[ch_i] = ch_i - 1;
			hdr.param_id = LSM_PARAM_ID_LAB_OUTPUT_CHANNEL_CONFIG;
			hdr.param_size = plen;
			ch_ret = q6lsm_pack_and_set_params(c, &hdr,
							   (const u8 *)chcfg,
							   LSM_SESSION_CMD_SET_PARAMS_V2);
			kfree(chcfg);
		}
	}
	pr_debug("q6lsm: LAB ctrl en=%u mid=0x%x nch=%u in_ch=%u psz=%u pcnt=%u chcfg_ret=%d\n",
		 enable, module_id, nch, c->in_hw_params.num_chs,
		 c->out_hw_params.period_size, c->out_hw_params.period_count,
		 ch_ret);
	return ret;
}

static int q6lsm_process_param(struct q6lsm_client *c,
			       struct lsm_params_info_v2 *p)
{
	struct q6lsm_param_hdr_v3 hdr = {
		.module_id = p->module_id,
		.instance_id = p->instance_id,
		.param_id = p->param_id,
	};
	int ret = 0;

	if (p->stage_idx >= LSM_MAX_STAGES_PER_SESSION)
		return -EINVAL;

	switch (p->param_type) {
	case LSM_ENDPOINT_DETECT_THRESHOLD: {
		struct snd_lsm_ep_det_thres user;
		struct q6lsm_param_epd_thres epd = {
			.minor_version = Q6LSM_PARAM_MINOR_VER_1,
		};

		if (p->param_size != sizeof(user))
			return -EINVAL;
		if (copy_from_user(&user, p->param_data, sizeof(user)))
			return -EFAULT;
		epd.epd_begin = user.epd_begin;
		epd.epd_end = user.epd_end;
		hdr.param_size = sizeof(epd);
		ret = q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&epd,
						LSM_SESSION_CMD_SET_PARAMS_V2);
		break;
	}
	case LSM_OPERATION_MODE: {
		struct snd_lsm_detect_mode user;
		struct q6lsm_param_op_mode op = {
			.minor_version = Q6LSM_PARAM_MINOR_VER_1,
		};

		if (p->param_size != sizeof(user))
			return -EINVAL;
		if (copy_from_user(&user, p->param_data, sizeof(user)))
			return -EFAULT;
		if (user.mode == LSM_MODE_KEYWORD_ONLY_DETECTION)
			c->mode = 0x01;
		else if (user.mode == LSM_MODE_USER_KEYWORD_DETECTION)
			c->mode = 0x03;
		else
			return -EINVAL;
		c->mode |= (user.detect_failure ? 1 : 0) << 2;
		op.mode = c->mode;
		hdr.param_size = sizeof(op);
		ret = q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&op,
						LSM_SESSION_CMD_SET_PARAMS_V2);
		break;
	}
	case LSM_GAIN: {
		struct snd_lsm_gain user;
		struct q6lsm_param_gain gain = {
			.minor_version = Q6LSM_PARAM_MINOR_VER_1,
		};

		if (p->param_size != sizeof(user))
			return -EINVAL;
		if (copy_from_user(&user, p->param_data, sizeof(user)))
			return -EFAULT;
		gain.gain = user.gain;
		hdr.param_size = sizeof(gain);
		ret = q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&gain,
						LSM_SESSION_CMD_SET_PARAMS_V2);
		break;
	}
	case LSM_MIN_CONFIDENCE_LEVELS: {
		u32 n = p->param_size;
		u32 aligned = ALIGN(1 + n, 4);
		u8 *buf;

		if (!n || n > Q6LSM_MAX_CONFIDENCE)
			return -EINVAL;
		buf = kzalloc(aligned, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
		buf[0] = n;
		if (copy_from_user(buf + 1, p->param_data, n)) {
			kfree(buf);
			return -EFAULT;
		}
		hdr.param_size = aligned;
		ret = q6lsm_pack_and_set_params(c, &hdr, buf,
						LSM_SESSION_CMD_SET_PARAMS_V2);
		kfree(buf);
		break;
	}
	case LSM_POLLING_ENABLE: {
		struct snd_lsm_poll_enable user;
		struct q6lsm_param_poll_enable pe = {
			.minor_version = Q6LSM_PARAM_MINOR_VER_1,
		};

		if (p->param_size != sizeof(user))
			return -EINVAL;
		if (copy_from_user(&user, p->param_data, sizeof(user)))
			return -EFAULT;
		pe.polling_enable = user.poll_en ? 1 : 0;
		c->poll_enable = !!user.poll_en;
		hdr.param_size = sizeof(pe);
		ret = q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&pe,
						LSM_SESSION_CMD_SET_PARAMS_V2);
		break;
	}
	case LSM_DET_EVENT_TYPE: {
		struct snd_lsm_det_event_type user;
		struct q6lsm_param_det_event_type det = {
			.minor_version = Q6LSM_PARAM_MINOR_VER_1,
		};

		if (p->param_size != sizeof(user))
			return -EINVAL;
		if (copy_from_user(&user, p->param_data, sizeof(user)))
			return -EFAULT;
		det.event_type = user.event_type;
		det.mode = user.mode;
		c->event_type = user.event_type;
		c->event_mode = user.mode;
		hdr.param_size = sizeof(det);
		ret = q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&det,
						LSM_SESSION_CMD_SET_PARAMS_V2);
		break;
	}
	case LSM_REG_SND_MODEL: {
		struct q6lsm_dma_buf *mb = &c->stage_cfg[p->stage_idx].model_buf;
		bool iid = q6lsm_instance_id_supported();
		size_t phdr_sz = iid ? sizeof(struct q6lsm_param_hdr_v3) :
				       sizeof(struct q6lsm_param_hdr_v2);
		struct q6lsm_mem_mapping_hdr mhdr;
		size_t off;

		if (!p->param_size || p->param_size > Q6LSM_MAX_MODEL_SIZE)
			return -EINVAL;
		if (mb->virt)
			q6lsm_dma_unmap_and_free(c, mb);

		ret = q6lsm_dma_alloc_and_map(c, mb, p->param_size + phdr_sz);
		if (ret)
			return ret;

		hdr.param_size = p->param_size;
		off = phdr_sz;
		ret = q6lsm_pack_params(mb->virt, &hdr, NULL, &off,
					LSM_SESSION_CMD_SET_PARAMS_V2);
		if (ret || copy_from_user((u8 *)mb->virt + off, p->param_data,
					  p->param_size)) {
			q6lsm_dma_unmap_and_free(c, mb);
			return ret ? ret : -EFAULT;
		}
		mhdr.data_payload_addr_lsw = lower_32_bits(mb->dsp_addr);
		mhdr.data_payload_addr_msw = upper_32_bits(mb->dsp_addr);
		mhdr.mem_map_handle = mb->mem_map_handle;
		ret = q6lsm_set_params_raw(c, &mhdr, NULL, off + p->param_size,
					   LSM_SESSION_CMD_SET_PARAMS_V2);
		if (ret) {
			q6lsm_dma_unmap_and_free(c, mb);
			break;
		}

		/* Send cached ACDB LSM calibration block for this stage if available */
		{
			struct q6lsm_dma_buf *cb = &c->stage_cfg[p->stage_idx].cal_buf;
			u32 app_type = c->stage_cfg[p->stage_idx].app_type;
			void *cal_copy = NULL;
			size_t cal_sz = 0;
			u32 idx;

			mutex_lock(&g_lsm.lock);
			for (idx = 0; idx < g_lsm.num_lsm_cals; idx++) {
				if ((app_type == 0 ||
				     g_lsm.lsm_cals[idx].app_type == app_type) &&
				    g_lsm.lsm_cals[idx].data &&
				    g_lsm.lsm_cals[idx].size) {
					cal_copy = kmemdup(g_lsm.lsm_cals[idx].data,
							   g_lsm.lsm_cals[idx].size,
							   GFP_KERNEL);
					cal_sz = g_lsm.lsm_cals[idx].size;
					break;
				}
			}
			mutex_unlock(&g_lsm.lock);

			if (cal_copy) {
				if (cb->virt)
					q6lsm_dma_unmap_and_free(c, cb);
				if (!q6lsm_dma_alloc_and_map(c, cb, cal_sz)) {
					struct q6lsm_mem_mapping_hdr cmhdr = {
						.data_payload_addr_lsw = lower_32_bits(cb->dsp_addr),
						.data_payload_addr_msw = upper_32_bits(cb->dsp_addr),
						.mem_map_handle = cb->mem_map_handle,
					};

					memcpy(cb->virt, cal_copy, cal_sz);
					pr_debug("q6lsm: sending lsm_cal app_type=%u size=%zu\n",
						 app_type, cal_sz);
					q6lsm_set_params_raw(c, &cmhdr, NULL, cal_sz,
							     LSM_SESSION_CMD_SET_PARAMS);
				}
				kfree(cal_copy);
			} else {
				pr_debug("q6lsm: no lsm_cal found for app_type=%u (cached=%u)\n",
					 app_type, g_lsm.num_lsm_cals);
			}
		}
		break;
	}
	case LSM_DEREG_SND_MODEL: {
		struct q6lsm_dma_buf *mb = &c->stage_cfg[p->stage_idx].model_buf;

		hdr.param_size = 0;
		ret = q6lsm_pack_and_set_params(c, &hdr, NULL,
						LSM_SESSION_CMD_SET_PARAMS_V2);
		q6lsm_dma_unmap_and_free(c, mb);
		break;
	}
	case LSM_CUSTOM_PARAMS: {
		u8 *buf;

		if (p->param_size < sizeof(struct q6lsm_param_hdr_v2) ||
		    p->param_size > Q6LSM_MAX_PARAM_SIZE)
			return -EINVAL;
		buf = kzalloc(p->param_size, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
		if (copy_from_user(buf, p->param_data, p->param_size)) {
			kfree(buf);
			return -EFAULT;
		}
		ret = q6lsm_set_params_raw(c, NULL, buf, p->param_size,
					   LSM_SESSION_CMD_SET_PARAMS_V2);
		kfree(buf);
		break;
	}
	case LSM_LAB_CONTROL: {
		struct snd_lsm_lab_control user;

		if (p->param_size != sizeof(user))
			return -EINVAL;
		if (copy_from_user(&user, p->param_data, sizeof(user)))
			return -EFAULT;
		ret = q6lsm_set_lab_control(c, p->module_id, p->instance_id,
					    user.enable);
		break;
	}
	default:
		pr_debug("q6lsm: unsupported param_type %u\n", p->param_type);
		ret = 0;
		break;
	}

	return ret;
}

static int q6lsm_set_port_connected(struct q6lsm_client *c)
{
	struct q6lsm_param_hdr_v3 hdr = {
		.module_id = c->use_topology ? LSM_MODULE_ID_FRAMEWORK :
					       LSM_MODULE_ID_VOICE_WAKEUP,
		.instance_id = Q6LSM_INSTANCE_ID_0,
		.param_id = LSM_PARAM_ID_CONNECT_TO_PORT,
	};
	struct q6lsm_param_connect_to_port cp = {
		.minor_version = Q6LSM_PARAM_MINOR_VER_1,
	};
	u32 opcode = c->use_topology ? LSM_SESSION_CMD_SET_PARAMS_V2 :
				       LSM_SESSION_CMD_SET_PARAMS;
	u16 port_id = Q6LSM_INVALID_PORT_ID;

	if (c->fe_id >= 0 && c->fe_id < Q6LSM_MAX_SESSIONS) {
		port_id = q6lsm_port_idx_to_afe_id(g_lsm.lsm_port_idx[c->fe_id]);
		if (port_id != Q6LSM_ADM_LSM_PORT_ID)
			c->unprocessed_data = g_lsm.stream_unprocessed[c->fe_id];
	}
	c->connect_to_port = port_id;
	cp.port_id = port_id;
	cp.unprocessed_data = c->unprocessed_data;
	hdr.param_size = sizeof(cp);
	pr_debug("q6lsm: set_port fe=%d port=0x%x unproc=%u\n",
		 c->fe_id, port_id, c->unprocessed_data);
	return q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&cp, opcode);
}

static int q6lsm_lab_control_legacy(struct q6lsm_client *c, u32 enable)
{
	return q6lsm_set_lab_control(c, LSM_MODULE_ID_LAB,
				     Q6LSM_INSTANCE_ID_0, enable);
}

static int q6lsm_wait_event(struct q6lsm_priv *prtd, bool generic,
			    u32 *ts_lsw, u32 *ts_msw, u16 *status,
			    u16 *payload_size, u8 *payload_out, u16 max_out)
{
	unsigned long flags;
	int aborted = 0;
	int ret;

	atomic_set(&prtd->event_wait_stop, 0);
	mutex_unlock(&prtd->api_lock);
	ret = wait_event_freezable(prtd->event_wait,
				   cmpxchg(&prtd->event_avail, 1, 0) ||
				   (aborted = atomic_cmpxchg(&prtd->event_wait_stop, 1, 0)));
	mutex_lock(&prtd->api_lock);

	if (ret)
		return ret;
	if (aborted) {
		*status = 0;
		*payload_size = 0;
		return 0;
	}

	spin_lock_irqsave(&prtd->event_lock, flags);
	if (generic) {
		if (!prtd->det_event) {
			spin_unlock_irqrestore(&prtd->event_lock, flags);
			return -EINVAL;
		}
		if (max_out < prtd->det_event->payload_size) {
			spin_unlock_irqrestore(&prtd->event_lock, flags);
			return -ENOMEM;
		}
		*status = prtd->det_event->status;
		*payload_size = prtd->det_event->payload_size;
		if (*payload_size)
			memcpy(payload_out, prtd->det_event->payload,
			       *payload_size);
	} else {
		if (!prtd->event_status) {
			spin_unlock_irqrestore(&prtd->event_lock, flags);
			return -EINVAL;
		}
		if (max_out < prtd->event_status->payload_size) {
			spin_unlock_irqrestore(&prtd->event_lock, flags);
			return -ENOMEM;
		}
		*ts_lsw = prtd->event_status->timestamp_lsw;
		*ts_msw = prtd->event_status->timestamp_msw;
		*status = prtd->event_status->status;
		*payload_size = prtd->event_status->payload_size;
		if (*payload_size)
			memcpy(payload_out, prtd->event_status->payload,
			       *payload_size);
	}
	spin_unlock_irqrestore(&prtd->event_lock, flags);

	q6lsm_start_lab_buffers(prtd, *status);
	return 0;
}

#ifdef CONFIG_COMPAT
struct snd_lsm_sound_model_v2_32 {
	compat_uptr_t data;
	compat_uptr_t confidence_level;
	u32 data_size;
	u32 detection_mode;
	u8 num_confidence_levels;
	u8 detect_failure;
};

struct snd_lsm_detection_params_32 {
	compat_uptr_t conf_level;
	u32 detect_mode;
	u8 num_confidence_levels;
	u8 detect_failure;
	u8 poll_enable;
};

struct lsm_params_info_32 {
	u32 module_id;
	u32 param_id;
	u32 param_size;
	compat_uptr_t param_data;
	u32 param_type;
};

struct lsm_params_info_v2_32 {
	u32 module_id;
	u32 param_id;
	u32 param_size;
	compat_uptr_t param_data;
	u32 param_type;
	u16 instance_id;
	u16 stage_idx;
};

struct snd_lsm_module_params_32 {
	compat_uptr_t params;
	u32 num_params;
	u32 data_size;
};

#define SNDRV_LSM_REG_SND_MODEL_V2_32 \
	_IOW('U', 0x07, struct snd_lsm_sound_model_v2_32)
#define SNDRV_LSM_SET_PARAMS_32 \
	_IOW('U', 0x0A, struct snd_lsm_detection_params_32)
#define SNDRV_LSM_SET_MODULE_PARAMS_32 \
	_IOW('U', 0x0B, struct snd_lsm_module_params_32)
#define SNDRV_LSM_SET_MODULE_PARAMS_V2_32 \
	_IOW('U', 0x13, struct snd_lsm_module_params_32)
#endif

static int q6lsm_handle_module_params(struct q6lsm_client *c,
				      unsigned int cmd, void __user *uarg,
				      bool is_compat)
{
	u32 num_params, data_size, i;
	void __user *params_ptr;
	bool is_v2;
	u8 *buf;
	size_t expected;
	int ret = 0;

	if (!c->opened)
		return -EINVAL;

#ifdef CONFIG_COMPAT
	if (is_compat) {
		struct snd_lsm_module_params_32 mp32;

		if (copy_from_user(&mp32, uarg, sizeof(mp32)))
			return -EFAULT;
		params_ptr = compat_ptr(mp32.params);
		num_params = mp32.num_params;
		data_size = mp32.data_size;
		is_v2 = (cmd == SNDRV_LSM_SET_MODULE_PARAMS_V2_32);
		expected = num_params * (is_v2 ? sizeof(struct lsm_params_info_v2_32) :
						 sizeof(struct lsm_params_info_32));
	} else
#endif
	{
		struct snd_lsm_module_params mp;

		if (copy_from_user(&mp, uarg, sizeof(mp)))
			return -EFAULT;
		params_ptr = mp.params;
		num_params = mp.num_params;
		data_size = mp.data_size;
		is_v2 = (cmd == SNDRV_LSM_SET_MODULE_PARAMS_V2);
		expected = num_params * (is_v2 ? sizeof(struct lsm_params_info_v2) :
						 sizeof(struct lsm_params_info));
	}

	if (!num_params || num_params > LSM_PARAMS_MAX || data_size != expected)
		return -EINVAL;

	buf = kzalloc(data_size, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	if (copy_from_user(buf, params_ptr, data_size)) {
		kfree(buf);
		return -EFAULT;
	}

	for (i = 0; i < num_params; i++) {
		struct lsm_params_info_v2 p = { 0 };

#ifdef CONFIG_COMPAT
		if (is_compat) {
			if (is_v2) {
				struct lsm_params_info_v2_32 *e =
					(struct lsm_params_info_v2_32 *)buf + i;

				p.module_id = e->module_id;
				p.param_id = e->param_id;
				p.param_size = e->param_size;
				p.param_data = compat_ptr(e->param_data);
				p.param_type = e->param_type;
				p.instance_id = e->instance_id;
				p.stage_idx = e->stage_idx;
			} else {
				struct lsm_params_info_32 *e =
					(struct lsm_params_info_32 *)buf + i;

				p.module_id = e->module_id;
				p.param_id = e->param_id;
				p.param_size = e->param_size;
				p.param_data = compat_ptr(e->param_data);
				p.param_type = e->param_type;
				p.instance_id = Q6LSM_INSTANCE_ID_0;
				p.stage_idx = LSM_STAGE_INDEX_FIRST;
			}
		} else
#endif
		{
			if (is_v2) {
				p = ((struct lsm_params_info_v2 *)buf)[i];
			} else {
				struct lsm_params_info *e =
					(struct lsm_params_info *)buf + i;

				p.module_id = e->module_id;
				p.param_id = e->param_id;
				p.param_size = e->param_size;
				p.param_data = e->param_data;
				p.param_type = e->param_type;
				p.instance_id = Q6LSM_INSTANCE_ID_0;
				p.stage_idx = LSM_STAGE_INDEX_FIRST;
			}
		}

		ret = q6lsm_process_param(c, &p);
		if (ret)
			break;
	}

	kfree(buf);
	return ret;
}

static int q6lsm_handle_get_module_params(struct q6lsm_client *c,
					  void __user *uarg)
{
	struct lsm_params_get_info info;
	struct lsm_params_get_info *rsp;
	bool iid = q6lsm_instance_id_supported();
	size_t rsp_sz;
	int ret;

	if (!c->opened || !c->use_topology)
		return -EINVAL;

	if (copy_from_user(&info, uarg, sizeof(info)))
		return -EFAULT;

	if (!info.param_size || info.param_size > Q6LSM_MAX_PARAM_SIZE)
		return -EINVAL;

	kfree(c->get_param_payload);
	c->get_param_payload = kzalloc(info.param_size, GFP_KERNEL);
	if (!c->get_param_payload)
		return -ENOMEM;
	c->get_param_size = info.param_size;

	if (iid) {
		struct q6lsm_cmd_get_params_v3 cmd = { 0 };

		q6lsm_init_hdr(c, &cmd.hdr, sizeof(cmd),
			       LSM_SESSION_CMD_GET_PARAMS_V3,
			       Q6LSM_TOKEN_SESSION(c->session));
		cmd.param_info.module_id = info.module_id;
		cmd.param_info.instance_id = info.instance_id;
		cmd.param_info.param_id = info.param_id;
		cmd.param_info.param_size = info.param_size +
					    sizeof(struct q6lsm_param_hdr_v3);
		ret = q6lsm_apr_send_sync(c, &cmd, true);
	} else {
		struct q6lsm_cmd_get_params_v2 cmd = { 0 };

		q6lsm_init_hdr(c, &cmd.hdr, sizeof(cmd),
			       LSM_SESSION_CMD_GET_PARAMS_V2,
			       Q6LSM_TOKEN_SESSION(c->session));
		cmd.param_info.module_id = info.module_id;
		cmd.param_info.param_id = info.param_id;
		cmd.param_info.param_size = info.param_size +
					    sizeof(struct q6lsm_param_hdr_v2);
		ret = q6lsm_apr_send_sync(c, &cmd, true);
	}

	if (!ret) {
		rsp_sz = sizeof(info) + info.param_size;
		rsp = kzalloc(rsp_sz, GFP_KERNEL);
		if (!rsp) {
			ret = -ENOMEM;
		} else {
			memcpy(rsp, &info, sizeof(info));
			memcpy(rsp->payload, c->get_param_payload,
			       info.param_size);
			if (copy_to_user(uarg, rsp, rsp_sz))
				ret = -EFAULT;
			kfree(rsp);
		}
	}

	kfree(c->get_param_payload);
	c->get_param_payload = NULL;
	c->get_param_size = 0;
	return ret;
}

static int q6lsm_handle_reg_model_legacy(struct q6lsm_client *c,
					 unsigned int cmd, void __user *uarg,
					 bool is_compat)
{
	void __user *data_ptr, *conf_ptr;
	u32 data_size, det_mode;
	u8 num_conf, detect_failure;
	struct q6lsm_dma_buf *mb = &c->stage_cfg[0].model_buf;
	struct q6lsm_cmd_reg_snd_model reg_cmd;
	struct q6lsm_param_hdr_v3 hdr = {
		.module_id = LSM_MODULE_ID_VOICE_WAKEUP,
		.instance_id = Q6LSM_INSTANCE_ID_0,
	};
	struct q6lsm_param_op_mode op = {
		.minor_version = Q6LSM_PARAM_MINOR_VER_1,
	};
	int ret;

	if (!c->opened || c->use_topology)
		return -EINVAL;

#ifdef CONFIG_COMPAT
	if (is_compat && cmd == SNDRV_LSM_REG_SND_MODEL_V2_32) {
		struct snd_lsm_sound_model_v2_32 m32;

		if (copy_from_user(&m32, uarg, sizeof(m32)))
			return -EFAULT;
		data_ptr = compat_ptr(m32.data);
		conf_ptr = compat_ptr(m32.confidence_level);
		data_size = m32.data_size;
		det_mode = m32.detection_mode;
		num_conf = m32.num_confidence_levels;
		detect_failure = m32.detect_failure;
	} else
#endif
	{
		struct snd_lsm_sound_model_v2 m;

		if (copy_from_user(&m, uarg, sizeof(m)))
			return -EFAULT;
		data_ptr = m.data;
		conf_ptr = m.confidence_level;
		data_size = m.data_size;
		det_mode = m.detection_mode;
		num_conf = m.num_confidence_levels;
		detect_failure = m.detect_failure;
	}

	if (!data_size || data_size > Q6LSM_MAX_MODEL_SIZE ||
	    num_conf > Q6LSM_MAX_CONFIDENCE)
		return -EINVAL;

	if (mb->virt)
		q6lsm_dma_unmap_and_free(c, mb);
	ret = q6lsm_dma_alloc_and_map(c, mb, data_size);
	if (ret)
		return ret;
	if (copy_from_user(mb->virt, data_ptr, data_size)) {
		q6lsm_dma_unmap_and_free(c, mb);
		return -EFAULT;
	}

	memset(&reg_cmd, 0, sizeof(reg_cmd));
	q6lsm_init_hdr(c, &reg_cmd.hdr, sizeof(reg_cmd),
		       LSM_SESSION_CMD_REGISTER_SOUND_MODEL,
		       Q6LSM_TOKEN_SESSION(c->session));
	reg_cmd.model_size = data_size;
	reg_cmd.model_addr_lsw = lower_32_bits(mb->dsp_addr);
	reg_cmd.model_addr_msw = upper_32_bits(mb->dsp_addr);
	reg_cmd.mem_map_handle = mb->mem_map_handle;
	ret = q6lsm_apr_send_sync(c, &reg_cmd, true);
	if (ret) {
		q6lsm_dma_unmap_and_free(c, mb);
		return ret;
	}

	if (num_conf && conf_ptr) {
		u32 aligned = ALIGN(1 + num_conf, 4);
		u8 *buf = kzalloc(aligned, GFP_KERNEL);

		if (buf) {
			buf[0] = num_conf;
			if (!copy_from_user(buf + 1, conf_ptr, num_conf)) {
				hdr.param_id = LSM_PARAM_ID_MIN_CONFIDENCE_LEVELS;
				hdr.param_size = aligned;
				q6lsm_pack_and_set_params(c, &hdr, buf,
							  LSM_SESSION_CMD_SET_PARAMS);
			}
			kfree(buf);
		}
	}

	if (det_mode == LSM_MODE_KEYWORD_ONLY_DETECTION)
		c->mode = 0x01;
	else if (det_mode == LSM_MODE_USER_KEYWORD_DETECTION)
		c->mode = 0x03;
	else
		return -EINVAL;
	c->mode |= (detect_failure ? 1 : 0) << 2;
	op.mode = c->mode;
	hdr.param_id = LSM_PARAM_ID_OPERATION_MODE;
	hdr.param_size = sizeof(op);
	return q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&op,
					 LSM_SESSION_CMD_SET_PARAMS);
}

static int q6lsm_pcm_ioctl(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream,
			   unsigned int cmd, void *arg)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6lsm_priv *prtd;
	struct q6lsm_client *c;
	void __user *uarg = (void __user *)arg;
	bool is_compat = in_compat_syscall();
	int ret = 0;

	if (_IOC_TYPE(cmd) != 'U')
		return snd_pcm_lib_ioctl(substream, cmd, arg);

	if (!runtime || !runtime->private_data)
		return -ENXIO;

	prtd = runtime->private_data;
	c = prtd->client;
	if (!c)
		return -ENODEV;

	mutex_lock(&prtd->api_lock);

	switch (cmd) {
	case SNDRV_LSM_SET_SESSION_DATA:
	case SNDRV_LSM_SET_SESSION_DATA_V2: {
		struct snd_lsm_session_data_v2 sd = { 0 };
		u32 max_stages = q6lsm_multi_stage_supported() ?
				 LSM_MAX_STAGES_PER_SESSION : 1;
		u32 i;

		if (cmd == SNDRV_LSM_SET_SESSION_DATA) {
			struct snd_lsm_session_data s1;

			if (copy_from_user(&s1, uarg, sizeof(s1))) {
				ret = -EFAULT;
				break;
			}
			sd.app_id = s1.app_id;
			sd.num_stages = 1;
		} else {
			if (copy_from_user(&sd, uarg, sizeof(sd))) {
				ret = -EFAULT;
				break;
			}
		}

		if (sd.app_id != LSM_VOICE_WAKEUP_APP_ID_V2 ||
		    !sd.num_stages || sd.num_stages > max_stages) {
			ret = -EINVAL;
			break;
		}

		c->app_id = sd.app_id;
		c->num_stages = sd.num_stages;
		for (i = 0; i < sd.num_stages; i++) {
			c->stage_cfg[i].app_type = sd.stage_info[i].app_type;
			c->stage_cfg[i].lpi_enable = sd.stage_info[i].lpi_enable;
		}
		ret = q6lsm_open_session(c);
		if (!ret)
			c->opened = true;
		break;
	}
	case SNDRV_LSM_REG_SND_MODEL_V2:
#ifdef CONFIG_COMPAT
	case SNDRV_LSM_REG_SND_MODEL_V2_32:
#endif
		ret = q6lsm_handle_reg_model_legacy(c, cmd, uarg, is_compat);
		break;

	case SNDRV_LSM_SET_PARAMS:
#ifdef CONFIG_COMPAT
	case SNDRV_LSM_SET_PARAMS_32:
#endif
		if (!c->opened || c->use_topology) {
			ret = -EINVAL;
			break;
		}
		{
			struct q6lsm_param_hdr_v3 hdr = {
				.module_id = LSM_MODULE_ID_VOICE_WAKEUP,
				.instance_id = Q6LSM_INSTANCE_ID_0,
				.param_id = LSM_PARAM_ID_OPERATION_MODE,
				.param_size = sizeof(struct q6lsm_param_op_mode),
			};
			struct q6lsm_param_op_mode op = {
				.minor_version = Q6LSM_PARAM_MINOR_VER_1,
			};
			void __user *conf_ptr;
			u32 det_mode;
			u8 num_conf, detect_failure, poll_en;

#ifdef CONFIG_COMPAT
			if (is_compat && cmd == SNDRV_LSM_SET_PARAMS_32) {
				struct snd_lsm_detection_params_32 d32;

				if (copy_from_user(&d32, uarg, sizeof(d32))) {
					ret = -EFAULT;
					break;
				}
				conf_ptr = compat_ptr(d32.conf_level);
				det_mode = d32.detect_mode;
				num_conf = d32.num_confidence_levels;
				detect_failure = d32.detect_failure;
				poll_en = d32.poll_enable;
			} else
#endif
			{
				struct snd_lsm_detection_params d;

				if (copy_from_user(&d, uarg, sizeof(d))) {
					ret = -EFAULT;
					break;
				}
				conf_ptr = d.conf_level;
				det_mode = d.detect_mode;
				num_conf = d.num_confidence_levels;
				detect_failure = d.detect_failure;
				poll_en = d.poll_enable;
			}

			if (num_conf > Q6LSM_MAX_CONFIDENCE) {
				ret = -EINVAL;
				break;
			}
			if (num_conf && conf_ptr) {
				u32 aligned = ALIGN(1 + num_conf, 4);
				u8 *buf = kzalloc(aligned, GFP_KERNEL);

				if (!buf) {
					ret = -ENOMEM;
					break;
				}
				buf[0] = num_conf;
				if (copy_from_user(buf + 1, conf_ptr, num_conf)) {
					kfree(buf);
					ret = -EFAULT;
					break;
				}
				hdr.param_id = LSM_PARAM_ID_MIN_CONFIDENCE_LEVELS;
				hdr.param_size = aligned;
				ret = q6lsm_pack_and_set_params(c, &hdr, buf,
								LSM_SESSION_CMD_SET_PARAMS);
				kfree(buf);
				if (ret)
					break;
			}

			if (det_mode == LSM_MODE_KEYWORD_ONLY_DETECTION)
				c->mode = 0x01;
			else if (det_mode == LSM_MODE_USER_KEYWORD_DETECTION)
				c->mode = 0x03;
			else {
				ret = -EINVAL;
				break;
			}
			c->mode |= (detect_failure ? 1 : 0) << 2;
			c->poll_enable = !!poll_en;
			op.mode = c->mode;
			hdr.param_id = LSM_PARAM_ID_OPERATION_MODE;
			hdr.param_size = sizeof(op);
			ret = q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&op,
							LSM_SESSION_CMD_SET_PARAMS);
		}
		break;

	case SNDRV_LSM_SET_MODULE_PARAMS:
	case SNDRV_LSM_SET_MODULE_PARAMS_V2:
#ifdef CONFIG_COMPAT
	case SNDRV_LSM_SET_MODULE_PARAMS_32:
	case SNDRV_LSM_SET_MODULE_PARAMS_V2_32:
#endif
		ret = q6lsm_handle_module_params(c, cmd, uarg, is_compat);
		break;

	case SNDRV_LSM_GET_MODULE_PARAMS:
		ret = q6lsm_handle_get_module_params(c, uarg);
		break;

	case SNDRV_LSM_DEREG_SND_MODEL:
		if (c->opened) {
			ret = q6lsm_send_simple_cmd(c, LSM_SESSION_CMD_DEREGISTER_SOUND_MODEL);
			q6lsm_dma_unmap_and_free(c, &c->stage_cfg[0].model_buf);
		}
		break;

	case SNDRV_LSM_EVENT_STATUS:
	case SNDRV_LSM_EVENT_STATUS_V3:
	case SNDRV_LSM_GENERIC_DET_EVENT: {
		u32 ts_lsw = 0, ts_msw = 0;
		u16 status = 0, ev_sz = 0, max_out;
		u8 *payload_buf;
		bool is_generic = (cmd == SNDRV_LSM_GENERIC_DET_EVENT);
		bool is_v3 = (cmd == SNDRV_LSM_EVENT_STATUS_V3);

		if (is_v3) {
			struct snd_lsm_event_status_v3 ev3;

			if (copy_from_user(&ev3, uarg, sizeof(ev3))) {
				ret = -EFAULT;
				break;
			}
			max_out = ev3.payload_size;
		} else {
			struct snd_lsm_event_status ev;

			if (copy_from_user(&ev, uarg, sizeof(ev))) {
				ret = -EFAULT;
				break;
			}
			max_out = ev.payload_size;
		}

		if (max_out > Q6LSM_MAX_STATUS_PAYLOAD_SIZE) {
			ret = -EINVAL;
			break;
		}
		payload_buf = kzalloc(max_out ? max_out : 1, GFP_KERNEL);
		if (!payload_buf) {
			ret = -ENOMEM;
			break;
		}

		ret = q6lsm_wait_event(prtd, is_generic, &ts_lsw, &ts_msw,
				       &status, &ev_sz, payload_buf, max_out);
		if (!ret) {
			if (is_v3) {
				struct snd_lsm_event_status_v3 *out =
					kzalloc(sizeof(*out) + ev_sz, GFP_KERNEL);
				if (!out) {
					ret = -ENOMEM;
				} else {
					out->timestamp_lsw = ts_lsw;
					out->timestamp_msw = ts_msw;
					out->status = status;
					out->payload_size = ev_sz;
					if (ev_sz)
						memcpy(out->payload, payload_buf, ev_sz);
					if (copy_to_user(uarg, out, sizeof(*out) + ev_sz))
						ret = -EFAULT;
					kfree(out);
				}
			} else {
				struct snd_lsm_event_status *out =
					kzalloc(sizeof(*out) + ev_sz, GFP_KERNEL);
				if (!out) {
					ret = -ENOMEM;
				} else {
					out->status = status;
					out->payload_size = ev_sz;
					if (ev_sz)
						memcpy(out->payload, payload_buf, ev_sz);
					if (copy_to_user(uarg, out, sizeof(*out) + ev_sz))
						ret = -EFAULT;
					kfree(out);
				}
			}
		}
		kfree(payload_buf);
		break;
	}

	case SNDRV_LSM_ABORT_EVENT:
		atomic_set(&prtd->event_wait_stop, 1);
		wake_up(&prtd->event_wait);
		break;

	case SNDRV_LSM_START:
		if (!c->opened) {
			ret = -EINVAL;
			break;
		}
		if (!c->started) {
			ret = q6lsm_send_simple_cmd(c, LSM_SESSION_CMD_START);
			if (!ret)
				c->started = true;
		}
		break;

	case SNDRV_LSM_STOP:
		if (c->started) {
			atomic_set(&prtd->read_abort, 1);
			wake_up(&prtd->period_wait);
			if (c->lab_enable && c->lab_started) {
				q6lsm_send_simple_cmd(c, LSM_SESSION_CMD_EOB);
				c->lab_started = false;
			}
			ret = q6lsm_send_simple_cmd(c, LSM_SESSION_CMD_STOP);
			c->started = false;
		}
		break;

	case SNDRV_LSM_LAB_CONTROL: {
		u32 en = 0;

		if (!c->opened || c->started || c->num_stages > 1) {
			ret = -EINVAL;
			break;
		}
		if (copy_from_user(&en, uarg, sizeof(en))) {
			ret = -EFAULT;
			break;
		}
		ret = q6lsm_lab_control_legacy(c, en);
		break;
	}

	case SNDRV_LSM_STOP_LAB:
		if (c->lab_enable && c->lab_started) {
			atomic_set(&prtd->read_abort, 1);
			wake_up(&prtd->period_wait);
			ret = q6lsm_send_simple_cmd(c, LSM_SESSION_CMD_EOB);
			c->lab_started = false;
		}
		break;

	case SNDRV_LSM_SET_PORT:
		if (!c->opened) {
			ret = -EINVAL;
			break;
		}
		ret = q6lsm_set_port_connected(c);
		break;

	case SNDRV_LSM_SET_FWK_MODE_CONFIG: {
		u32 mode = 0;

		if (!c->opened) {
			ret = -EINVAL;
			break;
		}
		if (copy_from_user(&mode, uarg, sizeof(mode))) {
			ret = -EFAULT;
			break;
		}
		if (c->use_topology && c->event_mode != mode) {
			struct q6lsm_param_hdr_v3 hdr = {
				.module_id = LSM_MODULE_ID_FRAMEWORK,
				.instance_id = Q6LSM_INSTANCE_ID_0,
				.param_id = LSM_PARAM_ID_FWK_MODE_CONFIG,
				.param_size = sizeof(struct q6lsm_param_fwk_mode_cfg),
			};
			struct q6lsm_param_fwk_mode_cfg cfg = {
				.minor_version = Q6LSM_PARAM_MINOR_VER_1,
				.mode = mode,
			};

			ret = q6lsm_pack_and_set_params(c, &hdr, (const u8 *)&cfg,
							LSM_SESSION_CMD_SET_PARAMS_V2);
			if (!ret)
				c->event_mode = mode;
		}
		break;
	}

	case SNDRV_LSM_SET_INPUT_HW_PARAMS: {
		struct snd_lsm_input_hw_params hp;

		if (copy_from_user(&hp, uarg, sizeof(hp))) {
			ret = -EFAULT;
			break;
		}
		if ((hp.sample_rate != LSM_INPUT_SAMPLE_RATE_16K &&
		     hp.sample_rate != LSM_INPUT_SAMPLE_RATE_48K) ||
		    (hp.bit_width != LSM_INPUT_BIT_WIDTH_16 &&
		     hp.bit_width != LSM_INPUT_BIT_WIDTH_24) ||
		    hp.num_channels < LSM_INPUT_NUM_CHANNELS_MIN ||
		    hp.num_channels > LSM_INPUT_NUM_CHANNELS_MAX) {
			ret = -EINVAL;
			break;
		}
		c->in_hw_params.sample_rate = hp.sample_rate;
		c->in_hw_params.bit_width = hp.bit_width;
		c->in_hw_params.num_chs = hp.num_channels;
		break;
	}

	case SNDRV_LSM_OUT_FORMAT_CFG:
		break;

	default:
		ret = -ENOTTY;
		break;
	}

	mutex_unlock(&prtd->api_lock);
	return ret;
}

static int q6lsm_pcm_open(struct snd_soc_component *component,
			  struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6lsm_priv *prtd;
	int fe_id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	int ret;

	prtd = kzalloc(sizeof(*prtd), GFP_KERNEL);
	if (!prtd)
		return -ENOMEM;

	spin_lock_init(&prtd->event_lock);
	spin_lock_init(&prtd->lab_lock);
	init_waitqueue_head(&prtd->event_wait);
	init_waitqueue_head(&prtd->period_wait);
	mutex_init(&prtd->api_lock);
	prtd->substream = substream;

	prtd->client = q6lsm_alloc_client(prtd, fe_id);
	if (!prtd->client) {
		mutex_destroy(&prtd->api_lock);
		kfree(prtd);
		return -ENOMEM;
	}

	snd_soc_set_runtime_hwparams(substream, &q6lsm_pcm_hw);
	ret = snd_pcm_hw_constraint_list(runtime, 0, SNDRV_PCM_HW_PARAM_RATE,
					 &q6lsm_rate_constraints);
	if (ret) {
		q6lsm_free_client(prtd->client);
		mutex_destroy(&prtd->api_lock);
		kfree(prtd);
		return ret;
	}

	runtime->private_data = prtd;
	return 0;
}

static int q6lsm_pcm_close(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6lsm_priv *prtd = runtime ? runtime->private_data : NULL;
	unsigned long flags;

	if (!prtd)
		return 0;

	atomic_set(&prtd->event_wait_stop, 1);
	atomic_set(&prtd->read_abort, 1);
	wake_up(&prtd->event_wait);
	wake_up(&prtd->period_wait);

	mutex_lock(&prtd->api_lock);
	if (prtd->client) {
		if (prtd->client->started) {
			if (prtd->client->lab_started)
				q6lsm_send_simple_cmd(prtd->client,
						      LSM_SESSION_CMD_EOB);
			q6lsm_send_simple_cmd(prtd->client,
					      LSM_SESSION_CMD_STOP);
			prtd->client->started = false;
			prtd->client->lab_started = false;
		}
		if (prtd->client->opened) {
			q6lsm_send_simple_cmd(prtd->client,
					      LSM_SESSION_CMD_CLOSE_TX);
			prtd->client->opened = false;
		}
		q6lsm_free_client(prtd->client);
		prtd->client = NULL;
	}
	mutex_unlock(&prtd->api_lock);

	spin_lock_irqsave(&prtd->event_lock, flags);
	kfree(prtd->event_status);
	kfree(prtd->det_event);
	prtd->event_status = NULL;
	prtd->det_event = NULL;
	spin_unlock_irqrestore(&prtd->event_lock, flags);

	mutex_destroy(&prtd->api_lock);
	kfree(prtd);
	runtime->private_data = NULL;
	return 0;
}

static int q6lsm_pcm_hw_params(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream,
			       struct snd_pcm_hw_params *params)
{
	struct q6lsm_priv *prtd = substream->runtime->private_data;
	struct q6lsm_client *c;
	u32 rate = params_rate(params);
	u32 ch = params_channels(params);

	if (!prtd || !prtd->client)
		return -EINVAL;
	if ((rate != 16000 && rate != 48000) ||
	    ch < LSM_INPUT_NUM_CHANNELS_MIN || ch > LSM_INPUT_NUM_CHANNELS_MAX)
		return -EINVAL;

	c = prtd->client;
	c->out_hw_params.sample_rate = rate;
	c->out_hw_params.num_chs = ch;
	c->out_hw_params.bit_width = params_format(params) == SNDRV_PCM_FORMAT_S24_LE ? 24 : 16;
	c->out_hw_params.period_count = params_periods(params);
	c->out_hw_params.period_size = params_period_bytes(params);
	c->in_hw_params = c->out_hw_params;
	return 0;
}

static int q6lsm_pcm_prepare(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream)
{
	struct q6lsm_priv *prtd = substream->runtime->private_data;
	struct q6lsm_client *c;
	size_t buf_sz;
	int ret = 0;

	if (!prtd || !prtd->client)
		return -EINVAL;

	c = prtd->client;
	if (c->opened && c->use_topology)
		q6lsm_send_media_fmt_v2(c);

	if (c->opened && c->lab_enable && !c->lab_buf.virt) {
		buf_sz = (size_t)c->out_hw_params.period_count *
			 c->out_hw_params.period_size;
		if (buf_sz)
			ret = q6lsm_dma_alloc_and_map(c, &c->lab_buf, buf_sz);
	}
	return ret;
}

static snd_pcm_uframes_t q6lsm_pcm_pointer(struct snd_soc_component *component,
					   struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6lsm_priv *prtd = runtime ? runtime->private_data : NULL;

	if (!prtd)
		return 0;
	if (prtd->dma_write >= snd_pcm_lib_buffer_bytes(substream))
		prtd->dma_write = 0;
	return bytes_to_frames(runtime, prtd->dma_write);
}

static int q6lsm_pcm_copy(struct snd_soc_component *component,
			  struct snd_pcm_substream *substream, int channel,
			  unsigned long pos, struct iov_iter *iter,
			  unsigned long bytes)
{
	struct q6lsm_priv *prtd = substream->runtime->private_data;
	struct q6lsm_client *c;
	size_t total_sz, src_off, copied;
	unsigned long flags;
	int ret;

	if (!prtd || !prtd->client || !prtd->client->lab_buf.virt)
		return -EIO;

	if (substream->runtime->status->state == SNDRV_PCM_STATE_XRUN ||
	    substream->runtime->status->state == SNDRV_PCM_STATE_PREPARED)
		return 0;

	c = prtd->client;
	total_sz = (size_t)c->out_hw_params.period_count *
		   c->out_hw_params.period_size;
	if (!total_sz || bytes > total_sz)
		return -EINVAL;

	ret = wait_event_timeout(prtd->period_wait,
				 atomic_read(&prtd->buf_count) > 0 ||
				 atomic_read(&prtd->read_abort),
				 msecs_to_jiffies(Q6LSM_TIMEOUT_MS));
	if (atomic_read(&prtd->read_abort))
		return -EIO;
	if (!ret)
		return -EAGAIN;

	prtd->appl_cnt %= c->out_hw_params.period_count;
	src_off = (bytes == c->out_hw_params.period_size) ?
		  ((size_t)prtd->appl_cnt * c->out_hw_params.period_size) : pos;
	if (src_off + bytes > total_sz)
		return -EINVAL;

	copied = copy_to_iter((u8 *)c->lab_buf.virt + src_off, bytes, iter);
	if (copied != bytes)
		return -EFAULT;

	prtd->appl_cnt = (prtd->appl_cnt + 1) % c->out_hw_params.period_count;
	spin_lock_irqsave(&prtd->lab_lock, flags);
	if (prtd->xrun_count > 0) {
		u32 next = (prtd->xrun_index + 1) %
			   c->out_hw_params.period_count;

		prtd->xrun_count--;
		prtd->xrun_index = next;
		q6lsm_queue_lab_buffer(prtd, next);
	}
	atomic_dec_if_positive(&prtd->buf_count);
	spin_unlock_irqrestore(&prtd->lab_lock, flags);
	return 0;
}

/* ---- Mixer Controls required by sound_trigger.primary.kona.so ---- */

static int q6lsm_be_dai_table_info(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_BYTES;
	uinfo->count = sizeof(q6lsm_be_dai_names);
	return 0;
}

static int q6lsm_be_dai_table_tlv_get(struct snd_kcontrol *kcontrol,
				      unsigned int __user *bytes,
				      unsigned int size)
{
	if (size < sizeof(q6lsm_be_dai_names))
		return -EINVAL;
	if (copy_to_user(bytes, q6lsm_be_dai_names, sizeof(q6lsm_be_dai_names)))
		return -EFAULT;
	return 0;
}

static int q6lsm_app_type_cfg_info(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = Q6LSM_MAX_USR_CTRL_CNT;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = INT_MAX;
	return 0;
}

static int q6lsm_app_type_cfg_get(struct snd_kcontrol *kcontrol,
				  struct snd_ctl_elem_value *ucontrol)
{
	bool v2 = !!kcontrol->private_value;
	u32 i, idx = 0;

	mutex_lock(&g_lsm.lock);
	ucontrol->value.integer.value[idx++] = g_lsm.num_app_types;
	for (i = 0; i < g_lsm.num_app_types && idx + 4 <= Q6LSM_MAX_USR_CTRL_CNT; i++) {
		ucontrol->value.integer.value[idx++] = g_lsm.app_types[i].app_type;
		ucontrol->value.integer.value[idx++] = g_lsm.app_types[i].sample_rate;
		ucontrol->value.integer.value[idx++] = g_lsm.app_types[i].bit_width;
		if (v2)
			ucontrol->value.integer.value[idx++] = g_lsm.app_types[i].num_out_channels;
	}
	mutex_unlock(&g_lsm.lock);
	return 0;
}

static int q6lsm_app_type_cfg_put(struct snd_kcontrol *kcontrol,
				  struct snd_ctl_elem_value *ucontrol)
{
	bool v2 = !!kcontrol->private_value;
	long num = ucontrol->value.integer.value[0];
	u32 stride = v2 ? 4 : 3;
	u32 i, idx = 1;

	if (num < 0 || num > Q6LSM_MAX_APP_TYPES ||
	    1 + num * stride > Q6LSM_MAX_USR_CTRL_CNT)
		return -EINVAL;

	mutex_lock(&g_lsm.lock);
	memset(g_lsm.app_types, 0, sizeof(g_lsm.app_types));
	g_lsm.num_app_types = num;
	for (i = 0; i < num; i++) {
		g_lsm.app_types[i].app_type = ucontrol->value.integer.value[idx++];
		g_lsm.app_types[i].sample_rate = ucontrol->value.integer.value[idx++];
		g_lsm.app_types[i].bit_width = ucontrol->value.integer.value[idx++];
		if (v2)
			g_lsm.app_types[i].num_out_channels = ucontrol->value.integer.value[idx++];
	}
	mutex_unlock(&g_lsm.lock);
	return 0;
}

static int q6lsm_port_get(struct snd_kcontrol *kcontrol,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct soc_enum *e = (struct soc_enum *)kcontrol->private_value;
	u32 idx = e->reg;

	if (idx < Q6LSM_MAX_SESSIONS)
		ucontrol->value.enumerated.item[0] = g_lsm.lsm_port_idx[idx];
	return 0;
}

static int q6lsm_port_put(struct snd_kcontrol *kcontrol,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct soc_enum *e = (struct soc_enum *)kcontrol->private_value;
	u32 idx = e->reg;
	u32 val = ucontrol->value.enumerated.item[0];

	if (idx >= Q6LSM_MAX_SESSIONS || val >= ARRAY_SIZE(q6lsm_port_text))
		return -EINVAL;
	g_lsm.lsm_port_idx[idx] = val;
	return 0;
}

static int q6lsm_mixer_get(struct snd_kcontrol *kcontrol,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mc =
		(struct soc_mixer_control *)kcontrol->private_value;
	unsigned int idx = mc->shift;

	if (idx < Q6LSM_MAX_SESSIONS)
		ucontrol->value.integer.value[0] = g_lsm.lsm_mixer_en[idx];
	return 0;
}

static int q6lsm_mixer_put(struct snd_kcontrol *kcontrol,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_dapm_context *dapm = snd_soc_dapm_kcontrol_dapm(kcontrol);
	struct soc_mixer_control *mc =
		(struct soc_mixer_control *)kcontrol->private_value;
	unsigned int idx = mc->shift;
	int val = !!ucontrol->value.integer.value[0];

	if (idx >= Q6LSM_MAX_SESSIONS)
		return -EINVAL;
	g_lsm.lsm_mixer_en[idx] = val;
	snd_soc_dapm_mixer_update_power(dapm, kcontrol, val, NULL);
	return 1;
}

static int q6lsm_lpi_get(struct snd_kcontrol *kcontrol,
			 struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = g_lsm.lpi_enable;
	return 0;
}

static int q6lsm_lpi_put(struct snd_kcontrol *kcontrol,
			 struct snd_ctl_elem_value *ucontrol)
{
	g_lsm.lpi_enable = !!ucontrol->value.integer.value[0];
	return 0;
}

static int q6lsm_u32_enum_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct soc_enum *e = (struct soc_enum *)kcontrol->private_value;
	u32 *field = NULL;

	switch (e->reg) {
	case 0:
		field = &g_lsm.va_tx0_ch;
		break;
	case 1:
		field = &g_lsm.va_mic_clk;
		break;
	case 2:
		field = &g_lsm.ec_ref_mux;
		break;
	case 3:
		field = &g_lsm.ec_ref_ch;
		break;
	case 4:
		field = &g_lsm.ec_ref_fmt;
		break;
	case 5:
		field = &g_lsm.ec_ref_rate;
		break;
	default:
		return -EINVAL;
	}
	ucontrol->value.enumerated.item[0] = *field;
	return 0;
}

static int q6lsm_u32_enum_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct soc_enum *e = (struct soc_enum *)kcontrol->private_value;
	u32 val = ucontrol->value.enumerated.item[0];

	if (val >= e->items)
		return -EINVAL;

	switch (e->reg) {
	case 0:
		g_lsm.va_tx0_ch = val;
		break;
	case 1:
		g_lsm.va_mic_clk = val;
		break;
	case 2:
		g_lsm.ec_ref_mux = val;
		break;
	case 3:
		g_lsm.ec_ref_ch = val;
		break;
	case 4:
		g_lsm.ec_ref_fmt = val;
		break;
	case 5:
		g_lsm.ec_ref_rate = val;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int q6lsm_stream_app_cfg_get(struct snd_kcontrol *kcontrol,
				    struct snd_ctl_elem_value *ucontrol)
{
	u32 idx = kcontrol->private_value;

	if (idx >= Q6LSM_MAX_SESSIONS)
		return -EINVAL;
	ucontrol->value.integer.value[0] = g_lsm.stream_app_cfg[idx].app_type;
	ucontrol->value.integer.value[1] = g_lsm.stream_app_cfg[idx].acdb_dev_id;
	ucontrol->value.integer.value[2] = g_lsm.stream_app_cfg[idx].sample_rate;
	ucontrol->value.integer.value[3] = g_lsm.stream_app_cfg[idx].be_id;
	return 0;
}

static int q6lsm_stream_app_cfg_put(struct snd_kcontrol *kcontrol,
				    struct snd_ctl_elem_value *ucontrol)
{
	u32 idx = kcontrol->private_value;

	if (idx >= Q6LSM_MAX_SESSIONS)
		return -EINVAL;
	g_lsm.stream_app_cfg[idx].app_type = ucontrol->value.integer.value[0];
	g_lsm.stream_app_cfg[idx].acdb_dev_id = ucontrol->value.integer.value[1];
	g_lsm.stream_app_cfg[idx].sample_rate = ucontrol->value.integer.value[2];
	g_lsm.stream_app_cfg[idx].be_id = ucontrol->value.integer.value[3];
	return 0;
}

static int q6lsm_stream_unproc_info(struct snd_kcontrol *kcontrol,
				    struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 1;
	return 0;
}

static int q6lsm_stream_unproc_get(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	u32 idx = kcontrol->private_value;

	if (idx >= Q6LSM_MAX_SESSIONS)
		return -EINVAL;
	ucontrol->value.integer.value[0] = g_lsm.stream_unprocessed[idx];
	return 0;
}

static int q6lsm_stream_unproc_put(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	u32 idx = kcontrol->private_value;

	if (idx >= Q6LSM_MAX_SESSIONS)
		return -EINVAL;
	g_lsm.stream_unprocessed[idx] = !!ucontrol->value.integer.value[0];
	return 0;
}

static int q6lsm_pcm_construct(struct snd_soc_component *component,
			       struct snd_soc_pcm_runtime *rtd)
{
	struct snd_pcm *pcm = rtd->pcm;
	struct snd_card *card = rtd->card->snd_card;
	int fe_id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	struct snd_kcontrol_new knew = { 0 };
	struct snd_kcontrol *kctl;
	char name[64];
	int ret;

	if (!card->dev->coherent_dma_mask)
		card->dev->coherent_dma_mask = DMA_BIT_MASK(32);

	snprintf(name, sizeof(name), "Listen Stream %d App Type Cfg",
		 pcm->device);
	knew.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	knew.access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
	knew.name = name;
	knew.device = pcm->device;
	knew.info = q6lsm_app_type_cfg_info;
	knew.get = q6lsm_stream_app_cfg_get;
	knew.put = q6lsm_stream_app_cfg_put;
	knew.private_value = fe_id;
	kctl = snd_ctl_new1(&knew, NULL);
	if (!kctl)
		return -ENOMEM;
	ret = snd_ctl_add(card, kctl);
	if (ret)
		return ret;

	snprintf(name, sizeof(name), "Listen Stream %d Unprocessed Data",
		 pcm->device);
	knew.name = name;
	knew.info = q6lsm_stream_unproc_info;
	knew.get = q6lsm_stream_unproc_get;
	knew.put = q6lsm_stream_unproc_put;
	kctl = snd_ctl_new1(&knew, NULL);
	if (!kctl)
		return -ENOMEM;
	return snd_ctl_add(card, kctl);
}

#define Q6LSM_PORT_ENUM(i) \
	SOC_ENUM_SINGLE(i, 0, ARRAY_SIZE(q6lsm_port_text), q6lsm_port_text)

static const struct soc_enum q6lsm_port_enums[Q6LSM_MAX_SESSIONS] = {
	Q6LSM_PORT_ENUM(0), Q6LSM_PORT_ENUM(1),
	Q6LSM_PORT_ENUM(2), Q6LSM_PORT_ENUM(3),
	Q6LSM_PORT_ENUM(4), Q6LSM_PORT_ENUM(5),
	Q6LSM_PORT_ENUM(6), Q6LSM_PORT_ENUM(7),
};

static const struct soc_enum q6lsm_ec_mux_enum =
	SOC_ENUM_SINGLE(2, 0, ARRAY_SIZE(q6lsm_ec_mux_text), q6lsm_ec_mux_text);
static const struct soc_enum q6lsm_ec_ch_enum =
	SOC_ENUM_SINGLE(3, 0, ARRAY_SIZE(q6lsm_ec_ch_text), q6lsm_ec_ch_text);
static const struct soc_enum q6lsm_ec_fmt_enum =
	SOC_ENUM_SINGLE(4, 0, ARRAY_SIZE(q6lsm_ec_fmt_text), q6lsm_ec_fmt_text);
static const struct soc_enum q6lsm_ec_rate_enum =
	SOC_ENUM_SINGLE(5, 0, ARRAY_SIZE(q6lsm_ec_rate_text), q6lsm_ec_rate_text);

static const struct snd_kcontrol_new q6lsm_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.access = SNDRV_CTL_ELEM_ACCESS_TLV_READ |
			  SNDRV_CTL_ELEM_ACCESS_TLV_CALLBACK,
		.info = q6lsm_be_dai_table_info,
		.name = "Backend DAI Name Table",
		.tlv.c = snd_soc_bytes_tlv_callback,
		.private_value = (unsigned long)&(struct soc_bytes_ext) {
			.max = sizeof(q6lsm_be_dai_names),
			.get = q6lsm_be_dai_table_tlv_get,
		},
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Listen App Type Config",
		.info = q6lsm_app_type_cfg_info,
		.get = q6lsm_app_type_cfg_get,
		.put = q6lsm_app_type_cfg_put,
		.private_value = 0,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Listen App Type Config V2",
		.info = q6lsm_app_type_cfg_info,
		.get = q6lsm_app_type_cfg_get,
		.put = q6lsm_app_type_cfg_put,
		.private_value = 1,
	},
	SOC_ENUM_EXT("LSM1 Port", q6lsm_port_enums[0], q6lsm_port_get, q6lsm_port_put),
	SOC_ENUM_EXT("LSM2 Port", q6lsm_port_enums[1], q6lsm_port_get, q6lsm_port_put),
	SOC_ENUM_EXT("LSM3 Port", q6lsm_port_enums[2], q6lsm_port_get, q6lsm_port_put),
	SOC_ENUM_EXT("LSM4 Port", q6lsm_port_enums[3], q6lsm_port_get, q6lsm_port_put),
	SOC_ENUM_EXT("LSM5 Port", q6lsm_port_enums[4], q6lsm_port_get, q6lsm_port_put),
	SOC_ENUM_EXT("LSM6 Port", q6lsm_port_enums[5], q6lsm_port_get, q6lsm_port_put),
	SOC_ENUM_EXT("LSM7 Port", q6lsm_port_enums[6], q6lsm_port_get, q6lsm_port_put),
	SOC_ENUM_EXT("LSM8 Port", q6lsm_port_enums[7], q6lsm_port_get, q6lsm_port_put),
	SOC_SINGLE_EXT("LPI Enable", 0, 0, 1, 0, q6lsm_lpi_get, q6lsm_lpi_put),
	SOC_ENUM_EXT("AUDIO_REF_EC_UL1 MUX", q6lsm_ec_mux_enum,
		     q6lsm_u32_enum_get, q6lsm_u32_enum_put),
	SOC_ENUM_EXT("EC Reference Channels", q6lsm_ec_ch_enum,
		     q6lsm_u32_enum_get, q6lsm_u32_enum_put),
	SOC_ENUM_EXT("EC Reference Bit Format", q6lsm_ec_fmt_enum,
		     q6lsm_u32_enum_get, q6lsm_u32_enum_put),
	SOC_ENUM_EXT("EC Reference SampleRate", q6lsm_ec_rate_enum,
		     q6lsm_u32_enum_get, q6lsm_u32_enum_put),
};

#define Q6LSM_FE_DAI(idx, num) {					\
	.name = "LSM" #num,						\
	.id = (idx),							\
	.capture = {							\
		.stream_name = "Listen " #num " Audio Service",		\
		.rates = SNDRV_PCM_RATE_16000 | SNDRV_PCM_RATE_48000,	\
		.formats = SNDRV_PCM_FMTBIT_S16_LE |			\
			   SNDRV_PCM_FMTBIT_S24_LE,			\
		.channels_min = LSM_INPUT_NUM_CHANNELS_MIN,		\
		.channels_max = LSM_INPUT_NUM_CHANNELS_MAX,		\
		.rate_min = 16000,					\
		.rate_max = 48000,					\
	},								\
}

static struct snd_soc_dai_driver q6lsm_dais[Q6LSM_MAX_SESSIONS] = {
	Q6LSM_FE_DAI(0, 1),
	Q6LSM_FE_DAI(1, 2),
	Q6LSM_FE_DAI(2, 3),
	Q6LSM_FE_DAI(3, 4),
	Q6LSM_FE_DAI(4, 5),
	Q6LSM_FE_DAI(5, 6),
	Q6LSM_FE_DAI(6, 7),
	Q6LSM_FE_DAI(7, 8),
};

#define Q6LSM_MIXER_CONTROLS(idx) {					\
	SOC_SINGLE_EXT("VA_CDC_DMA_TX_0", SND_SOC_NOPM, (idx), 1, 0,	\
		       q6lsm_mixer_get, q6lsm_mixer_put),		\
}

static const struct snd_kcontrol_new q6lsm_mixer_ctls[Q6LSM_MAX_SESSIONS][1] = {
	Q6LSM_MIXER_CONTROLS(0),
	Q6LSM_MIXER_CONTROLS(1),
	Q6LSM_MIXER_CONTROLS(2),
	Q6LSM_MIXER_CONTROLS(3),
	Q6LSM_MIXER_CONTROLS(4),
	Q6LSM_MIXER_CONTROLS(5),
	Q6LSM_MIXER_CONTROLS(6),
	Q6LSM_MIXER_CONTROLS(7),
};

#define Q6LSM_DAPM_MIXER_WIDGET(idx, num)				\
	SND_SOC_DAPM_MIXER("LSM" #num " Mixer", SND_SOC_NOPM, 0, 0,	\
			   q6lsm_mixer_ctls[idx],			\
			   ARRAY_SIZE(q6lsm_mixer_ctls[idx]))

static const struct snd_soc_dapm_widget q6lsm_dapm_widgets[] = {
	Q6LSM_DAPM_MIXER_WIDGET(0, 1),
	Q6LSM_DAPM_MIXER_WIDGET(1, 2),
	Q6LSM_DAPM_MIXER_WIDGET(2, 3),
	Q6LSM_DAPM_MIXER_WIDGET(3, 4),
	Q6LSM_DAPM_MIXER_WIDGET(4, 5),
	Q6LSM_DAPM_MIXER_WIDGET(5, 6),
	Q6LSM_DAPM_MIXER_WIDGET(6, 7),
	Q6LSM_DAPM_MIXER_WIDGET(7, 8),
};

static const struct snd_soc_dapm_route q6lsm_dapm_routes[] = {
	{ "LSM1 Mixer", "VA_CDC_DMA_TX_0", "VA_CODEC_DMA_TX_0" },
	{ "Listen 1 Audio Service", NULL, "LSM1 Mixer" },
	{ "LSM2 Mixer", "VA_CDC_DMA_TX_0", "VA_CODEC_DMA_TX_0" },
	{ "Listen 2 Audio Service", NULL, "LSM2 Mixer" },
	{ "LSM3 Mixer", "VA_CDC_DMA_TX_0", "VA_CODEC_DMA_TX_0" },
	{ "Listen 3 Audio Service", NULL, "LSM3 Mixer" },
	{ "LSM4 Mixer", "VA_CDC_DMA_TX_0", "VA_CODEC_DMA_TX_0" },
	{ "Listen 4 Audio Service", NULL, "LSM4 Mixer" },
	{ "LSM5 Mixer", "VA_CDC_DMA_TX_0", "VA_CODEC_DMA_TX_0" },
	{ "Listen 5 Audio Service", NULL, "LSM5 Mixer" },
	{ "LSM6 Mixer", "VA_CDC_DMA_TX_0", "VA_CODEC_DMA_TX_0" },
	{ "Listen 6 Audio Service", NULL, "LSM6 Mixer" },
	{ "LSM7 Mixer", "VA_CDC_DMA_TX_0", "VA_CODEC_DMA_TX_0" },
	{ "Listen 7 Audio Service", NULL, "LSM7 Mixer" },
	{ "LSM8 Mixer", "VA_CDC_DMA_TX_0", "VA_CODEC_DMA_TX_0" },
	{ "Listen 8 Audio Service", NULL, "LSM8 Mixer" },
};

static const struct snd_soc_component_driver q6lsm_dai_component = {
	.name = Q6LSM_DRV_NAME,
	.probe_order = SND_SOC_COMP_ORDER_LATE,
	.use_dai_pcm_id = 1,
	.open = q6lsm_pcm_open,
	.close = q6lsm_pcm_close,
	.hw_params = q6lsm_pcm_hw_params,
	.prepare = q6lsm_pcm_prepare,
	.ioctl = q6lsm_pcm_ioctl,
	.pointer = q6lsm_pcm_pointer,
	.copy = q6lsm_pcm_copy,
	.pcm_construct = q6lsm_pcm_construct,
	.controls = q6lsm_controls,
	.num_controls = ARRAY_SIZE(q6lsm_controls),
	.dapm_widgets = q6lsm_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(q6lsm_dapm_widgets),
	.dapm_routes = q6lsm_dapm_routes,
	.num_dapm_routes = ARRAY_SIZE(q6lsm_dapm_routes),
};

static int q6lsm_dai_probe(struct platform_device *pdev)
{
	return devm_snd_soc_register_component(&pdev->dev,
					       &q6lsm_dai_component,
					       q6lsm_dais,
					       ARRAY_SIZE(q6lsm_dais));
}

static const struct of_device_id q6lsm_dai_of_match[] = {
	{ .compatible = "qcom,q6lsm-dais" },
	{}
};
MODULE_DEVICE_TABLE(of, q6lsm_dai_of_match);

static struct platform_driver q6lsm_dai_driver = {
	.probe = q6lsm_dai_probe,
	.driver = {
		.name = Q6LSM_DRV_NAME,
		.of_match_table = q6lsm_dai_of_match,
	},
};

static int q6lsm_apr_probe(struct apr_device *adev)
{
	struct device_node *dma_np;
	struct platform_device *dma_pdev;
	unsigned long flags;

	spin_lock_irqsave(&g_lsm.adev_lock, flags);
	g_lsm.adev = adev;
	spin_unlock_irqrestore(&g_lsm.adev_lock, flags);

	mutex_lock(&g_lsm.lock);
	g_lsm.dev = &adev->dev;

	dma_np = of_parse_phandle(adev->dev.of_node, "qcom,adsp-dma-dev", 0);
	if (dma_np) {
		struct of_phandle_args iommu_args;

		if (of_parse_phandle_with_fixed_args(dma_np, "iommus", 1, 0,
						     &iommu_args) == 0) {
			g_lsm.smmu_sid = iommu_args.args[0] & 0xF;
			of_node_put(iommu_args.np);
		}
		dma_pdev = of_find_device_by_node(dma_np);
		of_node_put(dma_np);
		if (dma_pdev)
			g_lsm.dma_dev = &dma_pdev->dev;
	}
	if (!g_lsm.dma_dev)
		g_lsm.dma_dev = get_device(&adev->dev);
	mutex_unlock(&g_lsm.lock);

	dev_info(&adev->dev, "q6lsm: APR_SVC_LSM bound (smmu_sid=%llu)\n",
		 g_lsm.smmu_sid);
	return of_platform_populate(adev->dev.of_node, NULL, NULL, &adev->dev);
}

static void q6lsm_apr_remove(struct apr_device *adev)
{
	unsigned long flags;
	int i;

	of_platform_depopulate(&adev->dev);

	spin_lock_irqsave(&g_lsm.adev_lock, flags);
	g_lsm.adev = NULL;
	spin_unlock_irqrestore(&g_lsm.adev_lock, flags);

	mutex_lock(&g_lsm.lock);
	if (g_lsm.dma_dev) {
		put_device(g_lsm.dma_dev);
		g_lsm.dma_dev = NULL;
	}
	mutex_unlock(&g_lsm.lock);

	spin_lock_irqsave(&g_lsm.session_lock, flags);
	for (i = Q6LSM_MIN_SESSION_ID; i <= Q6LSM_MAX_SESSIONS; i++) {
		struct q6lsm_client *c = g_lsm.sessions[i];
		struct q6lsm_priv *prtd;

		if (!c)
			continue;
		c->cmd_err_code = -ENETRESET;
		atomic_set(&c->cmd_state, Q6LSM_CMD_CLEARED);
		wake_up(&c->cmd_wait);
		prtd = c->priv;
		if (prtd) {
			atomic_set(&prtd->event_wait_stop, 1);
			atomic_set(&prtd->read_abort, 1);
			wake_up(&prtd->event_wait);
			wake_up(&prtd->period_wait);
		}
	}
	spin_unlock_irqrestore(&g_lsm.session_lock, flags);
}

static const struct of_device_id q6lsm_apr_of_match[] = {
	{ .compatible = "qcom,q6lsm" },
	{}
};
MODULE_DEVICE_TABLE(of, q6lsm_apr_of_match);

static struct apr_driver q6lsm_apr_driver = {
	.probe = q6lsm_apr_probe,
	.remove = q6lsm_apr_remove,
	.callback = q6lsm_apr_callback,
	.driver = {
		.name = "qcom-q6lsm",
		.of_match_table = q6lsm_apr_of_match,
	},
};

static int __init q6lsm_init(void)
{
	int ret;

	mutex_init(&g_lsm.lock);
	spin_lock_init(&g_lsm.adev_lock);
	spin_lock_init(&g_lsm.session_lock);
	g_lsm.instance_id_supported = true;

	ret = platform_driver_register(&q6lsm_dai_driver);
	if (ret)
		return ret;
	ret = apr_driver_register(&q6lsm_apr_driver);
	if (ret)
		platform_driver_unregister(&q6lsm_dai_driver);
	return ret;
}

static void __exit q6lsm_exit(void)
{
	apr_driver_unregister(&q6lsm_apr_driver);
	platform_driver_unregister(&q6lsm_dai_driver);
}

module_init(q6lsm_init);
module_exit(q6lsm_exit);
MODULE_DESCRIPTION("Qualcomm QDSP6 LSM (SoundTrigger) APR and ASoC FE DAI driver");
MODULE_LICENSE("GPL");
