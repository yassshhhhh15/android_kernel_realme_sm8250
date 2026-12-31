// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2011-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2018, Linaro Limited

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/jiffies.h>
#include <linux/sched.h>
#include <linux/module.h>
#include <linux/kref.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/spinlock.h>
#include <linux/delay.h>
#include <linux/soc/qcom/apr.h>
#include <sound/soc.h>
#include <sound/soc-dai.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/q6afe-tfa.h>
#include "q6dsp-errno.h"
#include "q6core.h"
#include "q6afe.h"
#include "q6cal.h"

/* AFE CMDs */
#define AFE_PORT_CMD_DEVICE_START	0x000100E5
#define AFE_PORT_CMD_DEVICE_STOP	0x000100E6
#define AFE_PORT_CMD_SET_PARAM_V2	0x000100EF
#define AFE_PORT_CMD_SET_PARAM_V3	0x000100FA
#define AFE_SVC_CMD_SET_PARAM		0x000100f3
#define AFE_CMD_ADD_TOPOLOGIES		0x000100f8
#define AFE_CMD_SHARED_MEM_MAP_REGIONS	0x000100ea
#define AFE_CMDRSP_SHARED_MEM_MAP_REGIONS	0x000100eb
#define AFE_PORT_CMDRSP_GET_PARAM_V2	0x00010106
#define AFE_PARAM_ID_HDMI_CONFIG	0x00010210
#define AFE_MODULE_AUDIO_DEV_INTERFACE	0x0001020C
#define AFE_MODULE_TDM			0x0001028A
#define AFE_MODULE_PORT			0x000102A6
#define AFE_PARAM_ID_PORT_MEDIA_TYPE	0x000102A7
#define AFE_PARAM_ID_SET_TOPOLOGY	0x0001025A
#define AFE_PARAM_ID_DEREGISTER_TOPOLOGY	0x000102E8
#define AFE_API_VERSION_TOPOLOGY	0x1
#define AFE_PARAM_ID_RATE_MATCHED_PORT	0x000102BE
#define AFE_API_VERSION_PORT_MEDIA_TYPE	0x1
#define AFE_PORT_DATA_FORMAT_PCM	0x0
#define AFE_MATCHED_PORT_ENABLE		0x1
#define AFE_SB_DATA_FORMAT_GENERIC_COMPRESSED	0x3

#define AFE_MODULE_ID_ENCODER				0x00013229
#define AFE_MODULE_ID_PACKETIZER_COP			0x0001322A
#define AFE_ENCODER_PARAM_ID_ENC_FMT_ID			0x0001322B
#define AFE_ENCODER_PARAM_ID_ENC_CFG_BLK		0x0001322C
#define AFE_ENCODER_PARAM_ID_PACKETIZER_ID		0x0001322E
#define AFE_ENCODER_PARAM_ID_ENABLE_SCRAMBLING		0x0001323C
#define AFE_ENCDEC_PARAM_ID_DEC_TO_ENC_COMMUNICATION	0x0001323D
#define AFE_ENCODER_PARAM_ID_BIT_RATE_LEVEL_MAP		0x000132E1
#define AFE_PARAM_ID_AAC_FRM_SIZE_CONTROL		0x000132EA
#define AFE_PARAM_ID_APTX_SYNC_MODE			0x00013205
#define AFE_ID_APTX_ADAPTIVE_ENC_INIT			0x00013324
#define CAPI_V2_PARAM_ID_APTX_ENC_SWITCH_TO_MONO	0x0001332A
#define CAPI_V2_PARAM_ID_APTX_AD_ENC_SWITCH_TO_MONO	0x00013354

#define AFE_MODULE_ID_DECODER				0x00013231
#define AVS_DECODER_PARAM_ID_DEC_MEDIA_FMT		0x00013232
#define AFE_MODULE_ID_DEPACKETIZER_COP			0x00013233
#define AFE_MODULE_ID_DEPACKETIZER_COP_V1		0x000132E9
#define AFE_DECODER_PARAM_ID_DEC_FMT_ID			0x00013234
#define AFE_DECODER_PARAM_ID_DEPACKETIZER_ID		0x00013235
#define AFE_DECODER_PARAM_ID_CONGESTION_BUFFER_SIZE	0x000132EC
#define AVS_DECODER_PARAM_ID_APTX_AD_SPEECH_ENC_INIT	0x0001332B
#define AVS_DECODER_PARAM_ID_APTX_AD_SPEECH_DEC_INIT	0x0001334D

#define AFE_PARAM_ID_CDC_SLIMBUS_SLAVE_CFG 0x00010235
#define AFE_PARAM_ID_USB_AUDIO_DEV_PARAMS    0x000102A5
#define AFE_PARAM_ID_USB_AUDIO_DEV_LPCM_FMT 0x000102AA

#define AFE_PARAM_ID_LPAIF_CLK_CONFIG	0x00010238
#define AFE_PARAM_ID_INT_DIGITAL_CDC_CLK_CONFIG	0x00010239

#define AFE_PARAM_ID_SLIMBUS_CONFIG    0x00010212
#define AFE_PARAM_ID_I2S_CONFIG	0x0001020D
#define AFE_PARAM_ID_TDM_CONFIG	0x0001029D
#define AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG	0x00010297
#define AFE_PARAM_ID_CODEC_DMA_CONFIG	0x000102B8
#define AFE_PARAM_ID_USB_AUDIO_CONFIG    0x000102A4
#define AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST	0x000100f4
#define AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST   0x000100f5
#define AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST	0x000100f6

/* I2S config specific */
#define AFE_API_VERSION_I2S_CONFIG	0x1
#define AFE_PORT_I2S_SD0		0x1
#define AFE_PORT_I2S_SD1		0x2
#define AFE_PORT_I2S_SD2		0x3
#define AFE_PORT_I2S_SD3		0x4
#define AFE_PORT_I2S_SD0_MASK		BIT(0x0)
#define AFE_PORT_I2S_SD1_MASK		BIT(0x1)
#define AFE_PORT_I2S_SD2_MASK		BIT(0x2)
#define AFE_PORT_I2S_SD3_MASK		BIT(0x3)
#define AFE_PORT_I2S_SD0_1_MASK		GENMASK(1, 0)
#define AFE_PORT_I2S_SD2_3_MASK		GENMASK(3, 2)
#define AFE_PORT_I2S_SD0_1_2_MASK	GENMASK(2, 0)
#define AFE_PORT_I2S_SD0_1_2_3_MASK	GENMASK(3, 0)
#define AFE_PORT_I2S_QUAD01		0x5
#define AFE_PORT_I2S_QUAD23		0x6
#define AFE_PORT_I2S_6CHS		0x7
#define AFE_PORT_I2S_8CHS		0x8
#define AFE_PORT_I2S_MONO		0x0
#define AFE_PORT_I2S_STEREO		0x1
#define AFE_PORT_CONFIG_I2S_WS_SRC_EXTERNAL	0x0
#define AFE_PORT_CONFIG_I2S_WS_SRC_INTERNAL	0x1
#define AFE_LINEAR_PCM_DATA				0x0

#define AFE_API_MINOR_VERSION_USB_AUDIO_CONFIG 0x1

/* Port IDs */
#define AFE_API_VERSION_HDMI_CONFIG	0x1
#define AFE_PORT_ID_MULTICHAN_HDMI_RX	0x100E
#define AFE_PORT_ID_HDMI_OVER_DP_RX	0x6020

/* USB AFE port */
#define AFE_PORT_ID_USB_RX                       0x7000
#define AFE_PORT_ID_USB_TX                       0x7001

#define AFE_API_VERSION_SLIMBUS_CONFIG 0x1
/* Clock set API version */
#define AFE_API_VERSION_CLOCK_SET 1
#define Q6AFE_LPASS_CLK_CONFIG_API_VERSION	0x1
#define AFE_MODULE_CLOCK_SET		0x0001028F
#define AFE_PARAM_ID_CLOCK_SET		0x00010290

/* SLIMbus Rx port on channel 0. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_0_RX      0x4000
/* SLIMbus Tx port on channel 0. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_0_TX      0x4001
/* SLIMbus Rx port on channel 1. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_1_RX      0x4002
/* SLIMbus Tx port on channel 1. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_1_TX      0x4003
/* SLIMbus Rx port on channel 2. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_2_RX      0x4004
/* SLIMbus Tx port on channel 2. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_2_TX      0x4005
/* SLIMbus Rx port on channel 3. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_3_RX      0x4006
/* SLIMbus Tx port on channel 3. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_3_TX      0x4007
/* SLIMbus Rx port on channel 4. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_4_RX      0x4008
/* SLIMbus Tx port on channel 4. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_4_TX      0x4009
/* SLIMbus Rx port on channel 5. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_5_RX      0x400a
/* SLIMbus Tx port on channel 5. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_5_TX      0x400b
/* SLIMbus Rx port on channel 6. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_6_RX      0x400c
/* SLIMbus Tx port on channel 6. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_6_TX      0x400d
/* SLIMbus Rx port on channel 7. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_7_RX      0x400e
/* SLIMbus Tx port on channel 7. */
#define AFE_PORT_ID_SLIMBUS_MULTI_CHAN_7_TX      0x400f
#define AFE_PORT_ID_PRIMARY_MI2S_RX         0x1000
#define AFE_PORT_ID_PRIMARY_MI2S_TX         0x1001
#define AFE_PORT_ID_SECONDARY_MI2S_RX       0x1002
#define AFE_PORT_ID_SECONDARY_MI2S_TX       0x1003
#define AFE_PORT_ID_TERTIARY_MI2S_RX        0x1004
#define AFE_PORT_ID_TERTIARY_MI2S_TX        0x1005
#define AFE_PORT_ID_QUATERNARY_MI2S_RX      0x1006
#define AFE_PORT_ID_QUATERNARY_MI2S_TX      0x1007
#define AFE_PORT_ID_QUINARY_MI2S_RX	    0x1016
#define AFE_PORT_ID_QUINARY_MI2S_TX	    0x1017

/* Start of the range of port IDs for TDM devices. */
#define AFE_PORT_ID_TDM_PORT_RANGE_START	0x9000

/* End of the range of port IDs for TDM devices. */
#define AFE_PORT_ID_TDM_PORT_RANGE_END \
	(AFE_PORT_ID_TDM_PORT_RANGE_START+0x50-1)

/* Size of the range of port IDs for TDM ports. */
#define AFE_PORT_ID_TDM_PORT_RANGE_SIZE \
	(AFE_PORT_ID_TDM_PORT_RANGE_END - \
	AFE_PORT_ID_TDM_PORT_RANGE_START+1)

#define AFE_PORT_ID_PRIMARY_TDM_RX \
	(AFE_PORT_ID_TDM_PORT_RANGE_START + 0x00)
#define AFE_PORT_ID_PRIMARY_TDM_RX_1 \
	(AFE_PORT_ID_PRIMARY_TDM_RX + 0x02)
#define AFE_PORT_ID_PRIMARY_TDM_RX_2 \
	(AFE_PORT_ID_PRIMARY_TDM_RX + 0x04)
#define AFE_PORT_ID_PRIMARY_TDM_RX_3 \
	(AFE_PORT_ID_PRIMARY_TDM_RX + 0x06)
#define AFE_PORT_ID_PRIMARY_TDM_RX_4 \
	(AFE_PORT_ID_PRIMARY_TDM_RX + 0x08)
#define AFE_PORT_ID_PRIMARY_TDM_RX_5 \
	(AFE_PORT_ID_PRIMARY_TDM_RX + 0x0A)
#define AFE_PORT_ID_PRIMARY_TDM_RX_6 \
	(AFE_PORT_ID_PRIMARY_TDM_RX + 0x0C)
#define AFE_PORT_ID_PRIMARY_TDM_RX_7 \
	(AFE_PORT_ID_PRIMARY_TDM_RX + 0x0E)

#define AFE_PORT_ID_PRIMARY_TDM_TX \
	(AFE_PORT_ID_TDM_PORT_RANGE_START + 0x01)
#define AFE_PORT_ID_PRIMARY_TDM_TX_1 \
	(AFE_PORT_ID_PRIMARY_TDM_TX + 0x02)
#define AFE_PORT_ID_PRIMARY_TDM_TX_2 \
	(AFE_PORT_ID_PRIMARY_TDM_TX + 0x04)
#define AFE_PORT_ID_PRIMARY_TDM_TX_3 \
	(AFE_PORT_ID_PRIMARY_TDM_TX + 0x06)
#define AFE_PORT_ID_PRIMARY_TDM_TX_4 \
	(AFE_PORT_ID_PRIMARY_TDM_TX + 0x08)
#define AFE_PORT_ID_PRIMARY_TDM_TX_5 \
	(AFE_PORT_ID_PRIMARY_TDM_TX + 0x0A)
#define AFE_PORT_ID_PRIMARY_TDM_TX_6 \
	(AFE_PORT_ID_PRIMARY_TDM_TX + 0x0C)
#define AFE_PORT_ID_PRIMARY_TDM_TX_7 \
	(AFE_PORT_ID_PRIMARY_TDM_TX + 0x0E)

#define AFE_PORT_ID_SECONDARY_TDM_RX \
	(AFE_PORT_ID_TDM_PORT_RANGE_START + 0x10)
#define AFE_PORT_ID_SECONDARY_TDM_RX_1 \
	(AFE_PORT_ID_SECONDARY_TDM_RX + 0x02)
#define AFE_PORT_ID_SECONDARY_TDM_RX_2 \
	(AFE_PORT_ID_SECONDARY_TDM_RX + 0x04)
#define AFE_PORT_ID_SECONDARY_TDM_RX_3 \
	(AFE_PORT_ID_SECONDARY_TDM_RX + 0x06)
#define AFE_PORT_ID_SECONDARY_TDM_RX_4 \
	(AFE_PORT_ID_SECONDARY_TDM_RX + 0x08)
#define AFE_PORT_ID_SECONDARY_TDM_RX_5 \
	(AFE_PORT_ID_SECONDARY_TDM_RX + 0x0A)
#define AFE_PORT_ID_SECONDARY_TDM_RX_6 \
	(AFE_PORT_ID_SECONDARY_TDM_RX + 0x0C)
#define AFE_PORT_ID_SECONDARY_TDM_RX_7 \
	(AFE_PORT_ID_SECONDARY_TDM_RX + 0x0E)

#define AFE_PORT_ID_SECONDARY_TDM_TX \
	(AFE_PORT_ID_TDM_PORT_RANGE_START + 0x11)
#define AFE_PORT_ID_SECONDARY_TDM_TX_1 \
	(AFE_PORT_ID_SECONDARY_TDM_TX + 0x02)
#define AFE_PORT_ID_SECONDARY_TDM_TX_2 \
	(AFE_PORT_ID_SECONDARY_TDM_TX + 0x04)
#define AFE_PORT_ID_SECONDARY_TDM_TX_3 \
	(AFE_PORT_ID_SECONDARY_TDM_TX + 0x06)
#define AFE_PORT_ID_SECONDARY_TDM_TX_4 \
	(AFE_PORT_ID_SECONDARY_TDM_TX + 0x08)
#define AFE_PORT_ID_SECONDARY_TDM_TX_5 \
	(AFE_PORT_ID_SECONDARY_TDM_TX + 0x0A)
#define AFE_PORT_ID_SECONDARY_TDM_TX_6 \
	(AFE_PORT_ID_SECONDARY_TDM_TX + 0x0C)
#define AFE_PORT_ID_SECONDARY_TDM_TX_7 \
	(AFE_PORT_ID_SECONDARY_TDM_TX + 0x0E)

#define AFE_PORT_ID_TERTIARY_TDM_RX \
	(AFE_PORT_ID_TDM_PORT_RANGE_START + 0x20)
#define AFE_PORT_ID_TERTIARY_TDM_RX_1 \
	(AFE_PORT_ID_TERTIARY_TDM_RX + 0x02)
#define AFE_PORT_ID_TERTIARY_TDM_RX_2 \
	(AFE_PORT_ID_TERTIARY_TDM_RX + 0x04)
#define AFE_PORT_ID_TERTIARY_TDM_RX_3 \
	(AFE_PORT_ID_TERTIARY_TDM_RX + 0x06)
#define AFE_PORT_ID_TERTIARY_TDM_RX_4 \
	(AFE_PORT_ID_TERTIARY_TDM_RX + 0x08)
#define AFE_PORT_ID_TERTIARY_TDM_RX_5 \
	(AFE_PORT_ID_TERTIARY_TDM_RX + 0x0A)
#define AFE_PORT_ID_TERTIARY_TDM_RX_6 \
	(AFE_PORT_ID_TERTIARY_TDM_RX + 0x0C)
#define AFE_PORT_ID_TERTIARY_TDM_RX_7 \
	(AFE_PORT_ID_TERTIARY_TDM_RX + 0x0E)

#define AFE_PORT_ID_TERTIARY_TDM_TX \
	(AFE_PORT_ID_TDM_PORT_RANGE_START + 0x21)
#define AFE_PORT_ID_TERTIARY_TDM_TX_1 \
	(AFE_PORT_ID_TERTIARY_TDM_TX + 0x02)
#define AFE_PORT_ID_TERTIARY_TDM_TX_2 \
	(AFE_PORT_ID_TERTIARY_TDM_TX + 0x04)
#define AFE_PORT_ID_TERTIARY_TDM_TX_3 \
	(AFE_PORT_ID_TERTIARY_TDM_TX + 0x06)
#define AFE_PORT_ID_TERTIARY_TDM_TX_4 \
	(AFE_PORT_ID_TERTIARY_TDM_TX + 0x08)
#define AFE_PORT_ID_TERTIARY_TDM_TX_5 \
	(AFE_PORT_ID_TERTIARY_TDM_TX + 0x0A)
#define AFE_PORT_ID_TERTIARY_TDM_TX_6 \
	(AFE_PORT_ID_TERTIARY_TDM_TX + 0x0C)
#define AFE_PORT_ID_TERTIARY_TDM_TX_7 \
	(AFE_PORT_ID_TERTIARY_TDM_TX + 0x0E)

#define AFE_PORT_ID_QUATERNARY_TDM_RX \
	(AFE_PORT_ID_TDM_PORT_RANGE_START + 0x30)
#define AFE_PORT_ID_QUATERNARY_TDM_RX_1 \
	(AFE_PORT_ID_QUATERNARY_TDM_RX + 0x02)
#define AFE_PORT_ID_QUATERNARY_TDM_RX_2 \
	(AFE_PORT_ID_QUATERNARY_TDM_RX + 0x04)
#define AFE_PORT_ID_QUATERNARY_TDM_RX_3 \
	(AFE_PORT_ID_QUATERNARY_TDM_RX + 0x06)
#define AFE_PORT_ID_QUATERNARY_TDM_RX_4 \
	(AFE_PORT_ID_QUATERNARY_TDM_RX + 0x08)
#define AFE_PORT_ID_QUATERNARY_TDM_RX_5 \
	(AFE_PORT_ID_QUATERNARY_TDM_RX + 0x0A)
#define AFE_PORT_ID_QUATERNARY_TDM_RX_6 \
	(AFE_PORT_ID_QUATERNARY_TDM_RX + 0x0C)
#define AFE_PORT_ID_QUATERNARY_TDM_RX_7 \
	(AFE_PORT_ID_QUATERNARY_TDM_RX + 0x0E)

#define AFE_PORT_ID_QUATERNARY_TDM_TX \
	(AFE_PORT_ID_TDM_PORT_RANGE_START + 0x31)
#define AFE_PORT_ID_QUATERNARY_TDM_TX_1 \
	(AFE_PORT_ID_QUATERNARY_TDM_TX + 0x02)
#define AFE_PORT_ID_QUATERNARY_TDM_TX_2 \
	(AFE_PORT_ID_QUATERNARY_TDM_TX + 0x04)
#define AFE_PORT_ID_QUATERNARY_TDM_TX_3 \
	(AFE_PORT_ID_QUATERNARY_TDM_TX + 0x06)
#define AFE_PORT_ID_QUATERNARY_TDM_TX_4 \
	(AFE_PORT_ID_QUATERNARY_TDM_TX + 0x08)
#define AFE_PORT_ID_QUATERNARY_TDM_TX_5 \
	(AFE_PORT_ID_QUATERNARY_TDM_TX + 0x0A)
#define AFE_PORT_ID_QUATERNARY_TDM_TX_6 \
	(AFE_PORT_ID_QUATERNARY_TDM_TX + 0x0C)
#define AFE_PORT_ID_QUATERNARY_TDM_TX_7 \
	(AFE_PORT_ID_QUATERNARY_TDM_TX + 0x0E)

#define AFE_PORT_ID_QUINARY_TDM_RX \
	(AFE_PORT_ID_TDM_PORT_RANGE_START + 0x40)
#define AFE_PORT_ID_QUINARY_TDM_RX_1 \
	(AFE_PORT_ID_QUINARY_TDM_RX + 0x02)
#define AFE_PORT_ID_QUINARY_TDM_RX_2 \
	(AFE_PORT_ID_QUINARY_TDM_RX + 0x04)
#define AFE_PORT_ID_QUINARY_TDM_RX_3 \
	(AFE_PORT_ID_QUINARY_TDM_RX + 0x06)
#define AFE_PORT_ID_QUINARY_TDM_RX_4 \
	(AFE_PORT_ID_QUINARY_TDM_RX + 0x08)
#define AFE_PORT_ID_QUINARY_TDM_RX_5 \
	(AFE_PORT_ID_QUINARY_TDM_RX + 0x0A)
#define AFE_PORT_ID_QUINARY_TDM_RX_6 \
	(AFE_PORT_ID_QUINARY_TDM_RX + 0x0C)
#define AFE_PORT_ID_QUINARY_TDM_RX_7 \
	(AFE_PORT_ID_QUINARY_TDM_RX + 0x0E)

#define AFE_PORT_ID_QUINARY_TDM_TX \
	(AFE_PORT_ID_TDM_PORT_RANGE_START + 0x41)
#define AFE_PORT_ID_QUINARY_TDM_TX_1 \
	(AFE_PORT_ID_QUINARY_TDM_TX + 0x02)
#define AFE_PORT_ID_QUINARY_TDM_TX_2 \
	(AFE_PORT_ID_QUINARY_TDM_TX + 0x04)
#define AFE_PORT_ID_QUINARY_TDM_TX_3 \
	(AFE_PORT_ID_QUINARY_TDM_TX + 0x06)
#define AFE_PORT_ID_QUINARY_TDM_TX_4 \
	(AFE_PORT_ID_QUINARY_TDM_TX + 0x08)
#define AFE_PORT_ID_QUINARY_TDM_TX_5 \
	(AFE_PORT_ID_QUINARY_TDM_TX + 0x0A)
#define AFE_PORT_ID_QUINARY_TDM_TX_6 \
	(AFE_PORT_ID_QUINARY_TDM_TX + 0x0C)
#define AFE_PORT_ID_QUINARY_TDM_TX_7 \
	(AFE_PORT_ID_QUINARY_TDM_TX + 0x0E)

/* AFE WSA Codec DMA Rx port 0 */
#define AFE_PORT_ID_WSA_CODEC_DMA_RX_0	0xB000
/* AFE WSA Codec DMA Tx port 0 */
#define AFE_PORT_ID_WSA_CODEC_DMA_TX_0	0xB001
/* AFE WSA Codec DMA Rx port 1 */
#define AFE_PORT_ID_WSA_CODEC_DMA_RX_1	0xB002
/* AFE WSA Codec DMA Tx port 1 */
#define AFE_PORT_ID_WSA_CODEC_DMA_TX_1	0xB003
/* AFE WSA Codec DMA Tx port 2 */
#define AFE_PORT_ID_WSA_CODEC_DMA_TX_2	0xB005
/* AFE VA Codec DMA Tx port 0 */
#define AFE_PORT_ID_VA_CODEC_DMA_TX_0	0xB021
/* AFE VA Codec DMA Tx port 1 */
#define AFE_PORT_ID_VA_CODEC_DMA_TX_1	0xB023
/* AFE VA Codec DMA Tx port 2 */
#define AFE_PORT_ID_VA_CODEC_DMA_TX_2	0xB025
/* AFE Rx Codec DMA Rx port 0 */
#define AFE_PORT_ID_RX_CODEC_DMA_RX_0	0xB030
/* AFE Tx Codec DMA Tx port 0 */
#define AFE_PORT_ID_TX_CODEC_DMA_TX_0	0xB031
/* AFE Rx Codec DMA Rx port 1 */
#define AFE_PORT_ID_RX_CODEC_DMA_RX_1	0xB032
/* AFE Tx Codec DMA Tx port 1 */
#define AFE_PORT_ID_TX_CODEC_DMA_TX_1	0xB033
/* AFE Rx Codec DMA Rx port 2 */
#define AFE_PORT_ID_RX_CODEC_DMA_RX_2	0xB034
/* AFE Tx Codec DMA Tx port 2 */
#define AFE_PORT_ID_TX_CODEC_DMA_TX_2	0xB035
/* AFE Rx Codec DMA Rx port 3 */
#define AFE_PORT_ID_RX_CODEC_DMA_RX_3	0xB036
/* AFE Tx Codec DMA Tx port 3 */
#define AFE_PORT_ID_TX_CODEC_DMA_TX_3	0xB037
/* AFE Rx Codec DMA Rx port 4 */
#define AFE_PORT_ID_RX_CODEC_DMA_RX_4	0xB038
/* AFE Tx Codec DMA Tx port 4 */
#define AFE_PORT_ID_TX_CODEC_DMA_TX_4	0xB039
/* AFE Rx Codec DMA Rx port 5 */
#define AFE_PORT_ID_RX_CODEC_DMA_RX_5	0xB03A
/* AFE Tx Codec DMA Tx port 5 */
#define AFE_PORT_ID_TX_CODEC_DMA_TX_5	0xB03B
/* AFE Rx Codec DMA Rx port 6 */
#define AFE_PORT_ID_RX_CODEC_DMA_RX_6	0xB03C
/* AFE Rx Codec DMA Rx port 7 */
#define AFE_PORT_ID_RX_CODEC_DMA_RX_7	0xB03E

#define Q6AFE_LPASS_MODE_CLK1_VALID 1
#define Q6AFE_LPASS_MODE_CLK2_VALID 2
#define Q6AFE_LPASS_CLK_SRC_INTERNAL 1
#define Q6AFE_LPASS_CLK_ROOT_DEFAULT 0
#define AFE_API_VERSION_TDM_CONFIG              1
#define AFE_API_VERSION_SLOT_MAPPING_CONFIG	1
#define AFE_API_VERSION_CODEC_DMA_CONFIG	1

/*
 * The TFA9874 has no DSP. The algorithm that protects the speakers runs in the
 * ADSP and gets current and voltage from the amplifiers through the TX port.
 */
#define AFE_TOPOLOGY_ID_TFADSP_RX	0x1000B910
#define AFE_TOPOLOGY_ID_TFADSP_TX	0x1000B909
#define AFE_MODULE_ID_TFADSP_RX		0x1000B911
#define AFE_PARAM_ID_TFADSP_RX_CFG	0x1000B921
#define AFE_TFADSP_CFG_SIZE		32

/* Memory that is shared with the ADSP, with the stream ID above the address */
#define AFE_SHM_SIZE			SZ_256K
#define AFE_SHM_SID			1ULL
#define ADSP_MEMORY_MAP_SHMEM8_4K_POOL	3

#define TIMEOUT_MS 3000
#define AFE_CMD_RESP_AVAIL	0
#define AFE_CMD_RESP_NONE	1
#define AFE_CLK_TOKEN		1024

struct q6afe {
	struct apr_device *apr;
	struct device *dev;
	struct q6core_svc_api_info ainfo;
	struct mutex lock;
	struct mutex vote_lock;
	struct aprv2_ibasic_rsp_result_t result;
	uint32_t vote_handle[5];
	bool vote_ready;
	bool clk_ready;
	wait_queue_head_t wait;
	struct list_head port_list;
	spinlock_t port_list_lock;
	struct mutex shm_lock;		/* protects the shared memory */
	struct device *shm_dev;
	void *shm;
	dma_addr_t shm_dma;
	u32 shm_handle;
	bool shm_mapped;
	unsigned int afe_topologies;	/* generation that the ADSP has */
	unsigned int core_topologies;
};

static DEFINE_MUTEX(q6afe_tfa_lock);
static struct q6afe *q6afe_tfa;

struct afe_cmd_shared_mem_map_regions {
	u16 mem_pool_id;
	u16 num_regions;
	u32 property_flag;
	u32 shm_addr_lsw;
	u32 shm_addr_msw;
	u32 mem_size_bytes;
} __packed;

struct afe_cmd_add_topologies {
	u32 payload_addr_lsw;
	u32 payload_addr_msw;
	u32 mem_map_handle;
	u32 payload_size;
} __packed;

struct afe_param_id_set_topology_cfg {
	u32 minor_version;
	u32 topology_id;
} __packed;

struct afe_port_cmd_device_start {
	u16 port_id;
	u16 reserved;
} __packed;

struct afe_port_cmd_device_stop {
	u16 port_id;
	u16 reserved;
/* Reserved for 32-bit alignment. This field must be set to 0.*/
} __packed;

struct afe_port_param_data_v2 {
	u32 module_id;
	u32 param_id;
	u16 param_size;
	u16 reserved;
} __packed;

struct afe_svc_cmd_set_param {
	uint32_t payload_size;
	uint32_t payload_address_lsw;
	uint32_t payload_address_msw;
	uint32_t mem_map_handle;
} __packed;

struct afe_port_cmd_set_param_v2 {
	u16 port_id;
	u16 payload_size;
	u32 payload_address_lsw;
	u32 payload_address_msw;
	u32 mem_map_handle;
} __packed;

struct afe_param_id_hdmi_multi_chan_audio_cfg {
	u32 hdmi_cfg_minor_version;
	u16 datatype;
	u16 channel_allocation;
	u32 sample_rate;
	u16 bit_width;
	u16 reserved;
} __packed;

struct afe_param_id_slimbus_cfg {
	u32                  sb_cfg_minor_version;
/* Minor version used for tracking the version of the SLIMBUS
 * configuration interface.
 * Supported values: #AFE_API_VERSION_SLIMBUS_CONFIG
 */

	u16                  slimbus_dev_id;
/* SLIMbus hardware device ID, which is required to handle
 * multiple SLIMbus hardware blocks.
 * Supported values: - #AFE_SLIMBUS_DEVICE_1 - #AFE_SLIMBUS_DEVICE_2
 */
	u16                  bit_width;
/* Bit width of the sample.
 * Supported values: 16, 24
 */
	u16                  data_format;
/* Data format supported by the SLIMbus hardware. The default is
 * 0 (#AFE_SB_DATA_FORMAT_NOT_INDICATED), which indicates the
 * hardware does not perform any format conversions before the data
 * transfer.
 */
	u16                  num_channels;
/* Number of channels.
 * Supported values: 1 to #AFE_PORT_MAX_AUDIO_CHAN_CNT
 */
	u8  shared_ch_mapping[AFE_PORT_MAX_AUDIO_CHAN_CNT];
/* Mapping of shared channel IDs (128 to 255) to which the
 * master port is to be connected.
 * Shared_channel_mapping[i] represents the shared channel assigned
 * for audio channel i in multichannel audio data.
 */
	u32              sample_rate;
/* Sampling rate of the port.
 * Supported values:
 * - #AFE_PORT_SAMPLE_RATE_8K
 * - #AFE_PORT_SAMPLE_RATE_16K
 * - #AFE_PORT_SAMPLE_RATE_48K
 * - #AFE_PORT_SAMPLE_RATE_96K
 * - #AFE_PORT_SAMPLE_RATE_192K
 */
} __packed;

struct afe_clk_cfg {
	u32                  i2s_cfg_minor_version;
	u32                  clk_val1;
	u32                  clk_val2;
	u16                  clk_src;
	u16                  clk_root;
	u16                  clk_set_mode;
	u16                  reserved;
} __packed;

struct afe_digital_clk_cfg {
	u32                  i2s_cfg_minor_version;
	u32                  clk_val;
	u16                  clk_root;
	u16                  reserved;
} __packed;

struct afe_param_id_i2s_cfg {
	u32	i2s_cfg_minor_version;
	u16	bit_width;
	u16	channel_mode;
	u16	mono_stereo;
	u16	ws_src;
	u32	sample_rate;
	u16	data_format;
	u16	reserved;
} __packed;

struct afe_param_id_tdm_cfg {
	u32	tdm_cfg_minor_version;
	u32	num_channels;
	u32	sample_rate;
	u32	bit_width;
	u16	data_format;
	u16	sync_mode;
	u16	sync_src;
	u16	nslots_per_frame;
	u16	ctrl_data_out_enable;
	u16	ctrl_invert_sync_pulse;
	u16	ctrl_sync_data_delay;
	u16	slot_width;
	u32	slot_mask;
} __packed;

struct afe_param_id_cdc_dma_cfg {
	u32	cdc_dma_cfg_minor_version;
	u32	sample_rate;
	u16	bit_width;
	u16	data_format;
	u16	num_channels;
	u16	active_channels_mask;
} __packed;

struct afe_param_id_usb_cfg {
/* Minor version used for tracking USB audio device configuration.
 * Supported values: AFE_API_MINOR_VERSION_USB_AUDIO_CONFIG
 */
	u32	cfg_minor_version;
/* Sampling rate of the port.
 * Supported values:
 * - AFE_PORT_SAMPLE_RATE_8K
 * - AFE_PORT_SAMPLE_RATE_11025
 * - AFE_PORT_SAMPLE_RATE_12K
 * - AFE_PORT_SAMPLE_RATE_16K
 * - AFE_PORT_SAMPLE_RATE_22050
 * - AFE_PORT_SAMPLE_RATE_24K
 * - AFE_PORT_SAMPLE_RATE_32K
 * - AFE_PORT_SAMPLE_RATE_44P1K
 * - AFE_PORT_SAMPLE_RATE_48K
 * - AFE_PORT_SAMPLE_RATE_96K
 * - AFE_PORT_SAMPLE_RATE_192K
 */
	u32	sample_rate;
/* Bit width of the sample.
 * Supported values: 16, 24
 */
	u16	bit_width;
/* Number of channels.
 * Supported values: 1 and 2
 */
	u16	num_channels;
/* Data format supported by the USB. The supported value is
 * 0 (#AFE_USB_AUDIO_DATA_FORMAT_LINEAR_PCM).
 */
	u16	data_format;
/* this field must be 0 */
	u16	reserved;
/* device token of actual end USB audio device */
	u32	dev_token;
/* endianness of this interface */
	u32	endian;
/* service interval */
	u32	service_interval;
} __packed;

/**
 * struct afe_param_id_usb_audio_dev_params
 * @cfg_minor_version: Minor version used for tracking USB audio device
 * configuration.
 * Supported values:
 *     AFE_API_MINOR_VERSION_USB_AUDIO_CONFIG
 * @dev_token: device token of actual end USB audio device
 **/
struct afe_param_id_usb_audio_dev_params {
	u32	cfg_minor_version;
	u32	dev_token;
} __packed;

/**
 * struct afe_param_id_usb_audio_dev_lpcm_fmt
 * @cfg_minor_version: Minor version used for tracking USB audio device
 * configuration.
 * Supported values:
 *     AFE_API_MINOR_VERSION_USB_AUDIO_CONFIG
 * @endian: endianness of this interface
 **/
struct afe_param_id_usb_audio_dev_lpcm_fmt {
	u32	cfg_minor_version;
	u32	endian;
} __packed;

#define AFE_PARAM_ID_USB_AUDIO_SVC_INTERVAL     0x000102B7

/**
 * struct afe_param_id_usb_audio_svc_interval
 * @cfg_minor_version: Minor version used for tracking USB audio device
 * configuration.
 * Supported values:
 *     AFE_API_MINOR_VERSION_USB_AUDIO_CONFIG
 * @svc_interval: service interval
 **/
struct afe_param_id_usb_audio_svc_interval {
	u32	cfg_minor_version;
	u32	svc_interval;
} __packed;

union afe_port_config {
	struct afe_param_id_hdmi_multi_chan_audio_cfg hdmi_multi_ch;
	struct afe_param_id_slimbus_cfg           slim_cfg;
	struct afe_param_id_i2s_cfg	i2s_cfg;
	struct afe_param_id_tdm_cfg	tdm_cfg;
	struct afe_param_id_cdc_dma_cfg	dma_cfg;
	struct afe_param_id_usb_cfg usb_cfg;
} __packed;


struct afe_clk_set {
	uint32_t clk_set_minor_version;
	uint32_t clk_id;
	uint32_t clk_freq_in_hz;
	uint16_t clk_attri;
	uint16_t clk_root;
	uint32_t enable;
};

struct afe_param_id_slot_mapping_cfg {
	u32	minor_version;
	u16	num_channels;
	u16	bitwidth;
	u32	data_align_type;
	u16	ch_mapping[AFE_PORT_MAX_AUDIO_CHAN_CNT];
} __packed;

struct afe_port_cmd_set_param_v3 {
	u16 port_id;
	u16 reserved;
	u32 payload_address_lsw;
	u32 payload_address_msw;
	u32 mem_map_handle;
	u32 payload_size;
} __packed;

struct afe_port_param_data_v3 {
	u32 module_id;
	u16 instance_id;
	u16 reserved;
	u32 param_id;
	u32 param_size;
} __packed;

struct afe_enc_cfg_blk_param {
	u32 enc_cfg_blk_size;
	union q6afe_enc_config_data enc_blk_config;
};

struct afe_enc_aptx_ad_speech_cfg_blk_param {
	u32 enc_cfg_blk_size;
	struct q6afe_custom_enc_cfg custom_cfg;
};

struct afe_port_media_type {
	u32 minor_version;
	u32 sample_rate;
	u16 bit_width;
	u16 num_channels;
	u16 data_format;
	u16 reserved;
} __packed;

struct afe_matched_port {
	u32 minor_version;
	u32 enable;
} __packed;

struct avs_dec_congestion_buffer_param {
	u32 version;
	u16 max_nr_buffers;
	u16 pre_buffer_size;
};

struct q6afe_port {
	wait_queue_head_t wait;
	union afe_port_config port_cfg;
	struct afe_param_id_slot_mapping_cfg *scfg;
	struct q6afe_enc_config a2dp_enc_cfg;
	struct q6afe_dec_config a2dp_dec_cfg;
	u16 a2dp_in_channels;
	u16 a2dp_in_bit_width;
	struct avcs_load_unload_modules_payload *avcs_mod_payload;
	struct aprv2_ibasic_rsp_result_t result;
	int token;
	int id;
	int cfg_type;
	bool tfa_active;
	struct q6afe *afe;
	struct kref refcount;
	struct list_head node;
};

struct afe_cmd_remote_lpass_core_hw_vote_request {
	uint32_t  hw_block_id;
	char client_name[8];
} __packed;

struct afe_cmd_remote_lpass_core_hw_devote_request {
	uint32_t  hw_block_id;
	uint32_t client_handle;
} __packed;



struct afe_port_map {
	int port_id;
	int token;
	int is_rx;
	int is_dig_pcm;
};

/*
 * Mapping between Virtual Port IDs to DSP AFE Port ID
 * On B Family SoCs DSP Port IDs are consistent across multiple SoCs
 * on A Family SoCs DSP port IDs are same as virtual Port IDs.
 */

static struct afe_port_map port_maps[AFE_PORT_MAX] = {
	[HDMI_RX] = { AFE_PORT_ID_MULTICHAN_HDMI_RX, HDMI_RX, 1, 1},
	[SLIMBUS_0_RX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_0_RX,
				SLIMBUS_0_RX, 1, 1},
	[SLIMBUS_1_RX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_1_RX,
				SLIMBUS_1_RX, 1, 1},
	[SLIMBUS_2_RX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_2_RX,
				SLIMBUS_2_RX, 1, 1},
	[SLIMBUS_3_RX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_3_RX,
				SLIMBUS_3_RX, 1, 1},
	[SLIMBUS_4_RX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_4_RX,
				SLIMBUS_4_RX, 1, 1},
	[SLIMBUS_5_RX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_5_RX,
				SLIMBUS_5_RX, 1, 1},
	[SLIMBUS_6_RX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_6_RX,
				SLIMBUS_6_RX, 1, 1},
	[SLIMBUS_7_RX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_7_RX,
				SLIMBUS_7_RX, 1, 1},
	[SLIMBUS_0_TX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_0_TX,
				SLIMBUS_0_TX, 0, 1},
	[SLIMBUS_1_TX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_1_TX,
				SLIMBUS_1_TX, 0, 1},
	[SLIMBUS_2_TX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_2_TX,
				SLIMBUS_2_TX, 0, 1},
	[SLIMBUS_3_TX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_3_TX,
				SLIMBUS_3_TX, 0, 1},
	[SLIMBUS_4_TX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_4_TX,
				SLIMBUS_4_TX, 0, 1},
	[SLIMBUS_5_TX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_5_TX,
				SLIMBUS_5_TX, 0, 1},
	[SLIMBUS_6_TX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_6_TX,
				SLIMBUS_6_TX, 0, 1},
	[SLIMBUS_7_TX] = { AFE_PORT_ID_SLIMBUS_MULTI_CHAN_7_TX,
				SLIMBUS_7_TX, 0, 1},
	[PRIMARY_MI2S_RX] = { AFE_PORT_ID_PRIMARY_MI2S_RX,
				PRIMARY_MI2S_RX, 1, 1},
	[PRIMARY_MI2S_TX] = { AFE_PORT_ID_PRIMARY_MI2S_TX,
				PRIMARY_MI2S_RX, 0, 1},
	[SECONDARY_MI2S_RX] = { AFE_PORT_ID_SECONDARY_MI2S_RX,
				SECONDARY_MI2S_RX, 1, 1},
	[SECONDARY_MI2S_TX] = { AFE_PORT_ID_SECONDARY_MI2S_TX,
				SECONDARY_MI2S_TX, 0, 1},
	[TERTIARY_MI2S_RX] = { AFE_PORT_ID_TERTIARY_MI2S_RX,
				TERTIARY_MI2S_RX, 1, 1},
	[TERTIARY_MI2S_TX] = { AFE_PORT_ID_TERTIARY_MI2S_TX,
				TERTIARY_MI2S_TX, 0, 1},
	[QUATERNARY_MI2S_RX] = { AFE_PORT_ID_QUATERNARY_MI2S_RX,
				QUATERNARY_MI2S_RX, 1, 1},
	[QUATERNARY_MI2S_TX] = { AFE_PORT_ID_QUATERNARY_MI2S_TX,
				QUATERNARY_MI2S_TX, 0, 1},
	[QUINARY_MI2S_RX]  =  { AFE_PORT_ID_QUINARY_MI2S_RX,
				QUINARY_MI2S_RX, 1, 1},
	[QUINARY_MI2S_TX] =   { AFE_PORT_ID_QUINARY_MI2S_TX,
				QUINARY_MI2S_TX, 0, 1},
	[PRIMARY_TDM_RX_0] =  { AFE_PORT_ID_PRIMARY_TDM_RX,
				PRIMARY_TDM_RX_0, 1, 1},
	[PRIMARY_TDM_TX_0] =  { AFE_PORT_ID_PRIMARY_TDM_TX,
				PRIMARY_TDM_TX_0, 0, 1},
	[PRIMARY_TDM_RX_1] =  { AFE_PORT_ID_PRIMARY_TDM_RX_1,
				PRIMARY_TDM_RX_1, 1, 1},
	[PRIMARY_TDM_TX_1] =  { AFE_PORT_ID_PRIMARY_TDM_TX_1,
				PRIMARY_TDM_TX_1, 0, 1},
	[PRIMARY_TDM_RX_2] =  { AFE_PORT_ID_PRIMARY_TDM_RX_2,
				PRIMARY_TDM_RX_2, 1, 1},
	[PRIMARY_TDM_TX_2] =  { AFE_PORT_ID_PRIMARY_TDM_TX_2,
				PRIMARY_TDM_TX_2, 0, 1},
	[PRIMARY_TDM_RX_3] =  { AFE_PORT_ID_PRIMARY_TDM_RX_3,
				PRIMARY_TDM_RX_3, 1, 1},
	[PRIMARY_TDM_TX_3] =  { AFE_PORT_ID_PRIMARY_TDM_TX_3,
				PRIMARY_TDM_TX_3, 0, 1},
	[PRIMARY_TDM_RX_4] =  { AFE_PORT_ID_PRIMARY_TDM_RX_4,
				PRIMARY_TDM_RX_4, 1, 1},
	[PRIMARY_TDM_TX_4] =  { AFE_PORT_ID_PRIMARY_TDM_TX_4,
				PRIMARY_TDM_TX_4, 0, 1},
	[PRIMARY_TDM_RX_5] =  { AFE_PORT_ID_PRIMARY_TDM_RX_5,
				PRIMARY_TDM_RX_5, 1, 1},
	[PRIMARY_TDM_TX_5] =  { AFE_PORT_ID_PRIMARY_TDM_TX_5,
				PRIMARY_TDM_TX_5, 0, 1},
	[PRIMARY_TDM_RX_6] =  { AFE_PORT_ID_PRIMARY_TDM_RX_6,
				PRIMARY_TDM_RX_6, 1, 1},
	[PRIMARY_TDM_TX_6] =  { AFE_PORT_ID_PRIMARY_TDM_TX_6,
				PRIMARY_TDM_TX_6, 0, 1},
	[PRIMARY_TDM_RX_7] =  { AFE_PORT_ID_PRIMARY_TDM_RX_7,
				PRIMARY_TDM_RX_7, 1, 1},
	[PRIMARY_TDM_TX_7] =  { AFE_PORT_ID_PRIMARY_TDM_TX_7,
				PRIMARY_TDM_TX_7, 0, 1},
	[SECONDARY_TDM_RX_0] =  { AFE_PORT_ID_SECONDARY_TDM_RX,
				SECONDARY_TDM_RX_0, 1, 1},
	[SECONDARY_TDM_TX_0] =  { AFE_PORT_ID_SECONDARY_TDM_TX,
				SECONDARY_TDM_TX_0, 0, 1},
	[SECONDARY_TDM_RX_1] =  { AFE_PORT_ID_SECONDARY_TDM_RX_1,
				SECONDARY_TDM_RX_1, 1, 1},
	[SECONDARY_TDM_TX_1] =  { AFE_PORT_ID_SECONDARY_TDM_TX_1,
				SECONDARY_TDM_TX_1, 0, 1},
	[SECONDARY_TDM_RX_2] =  { AFE_PORT_ID_SECONDARY_TDM_RX_2,
				SECONDARY_TDM_RX_2, 1, 1},
	[SECONDARY_TDM_TX_2] =  { AFE_PORT_ID_SECONDARY_TDM_TX_2,
				SECONDARY_TDM_TX_2, 0, 1},
	[SECONDARY_TDM_RX_3] =  { AFE_PORT_ID_SECONDARY_TDM_RX_3,
				SECONDARY_TDM_RX_3, 1, 1},
	[SECONDARY_TDM_TX_3] =  { AFE_PORT_ID_SECONDARY_TDM_TX_3,
				SECONDARY_TDM_TX_3, 0, 1},
	[SECONDARY_TDM_RX_4] =  { AFE_PORT_ID_SECONDARY_TDM_RX_4,
				SECONDARY_TDM_RX_4, 1, 1},
	[SECONDARY_TDM_TX_4] =  { AFE_PORT_ID_SECONDARY_TDM_TX_4,
				SECONDARY_TDM_TX_4, 0, 1},
	[SECONDARY_TDM_RX_5] =  { AFE_PORT_ID_SECONDARY_TDM_RX_5,
				SECONDARY_TDM_RX_5, 1, 1},
	[SECONDARY_TDM_TX_5] =  { AFE_PORT_ID_SECONDARY_TDM_TX_5,
				SECONDARY_TDM_TX_5, 0, 1},
	[SECONDARY_TDM_RX_6] =  { AFE_PORT_ID_SECONDARY_TDM_RX_6,
				SECONDARY_TDM_RX_6, 1, 1},
	[SECONDARY_TDM_TX_6] =  { AFE_PORT_ID_SECONDARY_TDM_TX_6,
				SECONDARY_TDM_TX_6, 0, 1},
	[SECONDARY_TDM_RX_7] =  { AFE_PORT_ID_SECONDARY_TDM_RX_7,
				SECONDARY_TDM_RX_7, 1, 1},
	[SECONDARY_TDM_TX_7] =  { AFE_PORT_ID_SECONDARY_TDM_TX_7,
				SECONDARY_TDM_TX_7, 0, 1},
	[TERTIARY_TDM_RX_0] =  { AFE_PORT_ID_TERTIARY_TDM_RX,
				TERTIARY_TDM_RX_0, 1, 1},
	[TERTIARY_TDM_TX_0] =  { AFE_PORT_ID_TERTIARY_TDM_TX,
				TERTIARY_TDM_TX_0, 0, 1},
	[TERTIARY_TDM_RX_1] =  { AFE_PORT_ID_TERTIARY_TDM_RX_1,
				TERTIARY_TDM_RX_1, 1, 1},
	[TERTIARY_TDM_TX_1] =  { AFE_PORT_ID_TERTIARY_TDM_TX_1,
				TERTIARY_TDM_TX_1, 0, 1},
	[TERTIARY_TDM_RX_2] =  { AFE_PORT_ID_TERTIARY_TDM_RX_2,
				TERTIARY_TDM_RX_2, 1, 1},
	[TERTIARY_TDM_TX_2] =  { AFE_PORT_ID_TERTIARY_TDM_TX_2,
				TERTIARY_TDM_TX_2, 0, 1},
	[TERTIARY_TDM_RX_3] =  { AFE_PORT_ID_TERTIARY_TDM_RX_3,
				TERTIARY_TDM_RX_3, 1, 1},
	[TERTIARY_TDM_TX_3] =  { AFE_PORT_ID_TERTIARY_TDM_TX_3,
				TERTIARY_TDM_TX_3, 0, 1},
	[TERTIARY_TDM_RX_4] =  { AFE_PORT_ID_TERTIARY_TDM_RX_4,
				TERTIARY_TDM_RX_4, 1, 1},
	[TERTIARY_TDM_TX_4] =  { AFE_PORT_ID_TERTIARY_TDM_TX_4,
				TERTIARY_TDM_TX_4, 0, 1},
	[TERTIARY_TDM_RX_5] =  { AFE_PORT_ID_TERTIARY_TDM_RX_5,
				TERTIARY_TDM_RX_5, 1, 1},
	[TERTIARY_TDM_TX_5] =  { AFE_PORT_ID_TERTIARY_TDM_TX_5,
				TERTIARY_TDM_TX_5, 0, 1},
	[TERTIARY_TDM_RX_6] =  { AFE_PORT_ID_TERTIARY_TDM_RX_6,
				TERTIARY_TDM_RX_6, 1, 1},
	[TERTIARY_TDM_TX_6] =  { AFE_PORT_ID_TERTIARY_TDM_TX_6,
				TERTIARY_TDM_TX_6, 0, 1},
	[TERTIARY_TDM_RX_7] =  { AFE_PORT_ID_TERTIARY_TDM_RX_7,
				TERTIARY_TDM_RX_7, 1, 1},
	[TERTIARY_TDM_TX_7] =  { AFE_PORT_ID_TERTIARY_TDM_TX_7,
				TERTIARY_TDM_TX_7, 0, 1},
	[QUATERNARY_TDM_RX_0] =  { AFE_PORT_ID_QUATERNARY_TDM_RX,
				QUATERNARY_TDM_RX_0, 1, 1},
	[QUATERNARY_TDM_TX_0] =  { AFE_PORT_ID_QUATERNARY_TDM_TX,
				QUATERNARY_TDM_TX_0, 0, 1},
	[QUATERNARY_TDM_RX_1] =  { AFE_PORT_ID_QUATERNARY_TDM_RX_1,
				QUATERNARY_TDM_RX_1, 1, 1},
	[QUATERNARY_TDM_TX_1] =  { AFE_PORT_ID_QUATERNARY_TDM_TX_1,
				QUATERNARY_TDM_TX_1, 0, 1},
	[QUATERNARY_TDM_RX_2] =  { AFE_PORT_ID_QUATERNARY_TDM_RX_2,
				QUATERNARY_TDM_RX_2, 1, 1},
	[QUATERNARY_TDM_TX_2] =  { AFE_PORT_ID_QUATERNARY_TDM_TX_2,
				QUATERNARY_TDM_TX_2, 0, 1},
	[QUATERNARY_TDM_RX_3] =  { AFE_PORT_ID_QUATERNARY_TDM_RX_3,
				QUATERNARY_TDM_RX_3, 1, 1},
	[QUATERNARY_TDM_TX_3] =  { AFE_PORT_ID_QUATERNARY_TDM_TX_3,
				QUATERNARY_TDM_TX_3, 0, 1},
	[QUATERNARY_TDM_RX_4] =  { AFE_PORT_ID_QUATERNARY_TDM_RX_4,
				QUATERNARY_TDM_RX_4, 1, 1},
	[QUATERNARY_TDM_TX_4] =  { AFE_PORT_ID_QUATERNARY_TDM_TX_4,
				QUATERNARY_TDM_TX_4, 0, 1},
	[QUATERNARY_TDM_RX_5] =  { AFE_PORT_ID_QUATERNARY_TDM_RX_5,
				QUATERNARY_TDM_RX_5, 1, 1},
	[QUATERNARY_TDM_TX_5] =  { AFE_PORT_ID_QUATERNARY_TDM_TX_5,
				QUATERNARY_TDM_TX_5, 0, 1},
	[QUATERNARY_TDM_RX_6] =  { AFE_PORT_ID_QUATERNARY_TDM_RX_6,
				QUATERNARY_TDM_RX_6, 1, 1},
	[QUATERNARY_TDM_TX_6] =  { AFE_PORT_ID_QUATERNARY_TDM_TX_6,
				QUATERNARY_TDM_TX_6, 0, 1},
	[QUATERNARY_TDM_RX_7] =  { AFE_PORT_ID_QUATERNARY_TDM_RX_7,
				QUATERNARY_TDM_RX_7, 1, 1},
	[QUATERNARY_TDM_TX_7] =  { AFE_PORT_ID_QUATERNARY_TDM_TX_7,
				QUATERNARY_TDM_TX_7, 0, 1},
	[QUINARY_TDM_RX_0] =  { AFE_PORT_ID_QUINARY_TDM_RX,
				QUINARY_TDM_RX_0, 1, 1},
	[QUINARY_TDM_TX_0] =  { AFE_PORT_ID_QUINARY_TDM_TX,
				QUINARY_TDM_TX_0, 0, 1},
	[QUINARY_TDM_RX_1] =  { AFE_PORT_ID_QUINARY_TDM_RX_1,
				QUINARY_TDM_RX_1, 1, 1},
	[QUINARY_TDM_TX_1] =  { AFE_PORT_ID_QUINARY_TDM_TX_1,
				QUINARY_TDM_TX_1, 0, 1},
	[QUINARY_TDM_RX_2] =  { AFE_PORT_ID_QUINARY_TDM_RX_2,
				QUINARY_TDM_RX_2, 1, 1},
	[QUINARY_TDM_TX_2] =  { AFE_PORT_ID_QUINARY_TDM_TX_2,
				QUINARY_TDM_TX_2, 0, 1},
	[QUINARY_TDM_RX_3] =  { AFE_PORT_ID_QUINARY_TDM_RX_3,
				QUINARY_TDM_RX_3, 1, 1},
	[QUINARY_TDM_TX_3] =  { AFE_PORT_ID_QUINARY_TDM_TX_3,
				QUINARY_TDM_TX_3, 0, 1},
	[QUINARY_TDM_RX_4] =  { AFE_PORT_ID_QUINARY_TDM_RX_4,
				QUINARY_TDM_RX_4, 1, 1},
	[QUINARY_TDM_TX_4] =  { AFE_PORT_ID_QUINARY_TDM_TX_4,
				QUINARY_TDM_TX_4, 0, 1},
	[QUINARY_TDM_RX_5] =  { AFE_PORT_ID_QUINARY_TDM_RX_5,
				QUINARY_TDM_RX_5, 1, 1},
	[QUINARY_TDM_TX_5] =  { AFE_PORT_ID_QUINARY_TDM_TX_5,
				QUINARY_TDM_TX_5, 0, 1},
	[QUINARY_TDM_RX_6] =  { AFE_PORT_ID_QUINARY_TDM_RX_6,
				QUINARY_TDM_RX_6, 1, 1},
	[QUINARY_TDM_TX_6] =  { AFE_PORT_ID_QUINARY_TDM_TX_6,
				QUINARY_TDM_TX_6, 0, 1},
	[QUINARY_TDM_RX_7] =  { AFE_PORT_ID_QUINARY_TDM_RX_7,
				QUINARY_TDM_RX_7, 1, 1},
	[QUINARY_TDM_TX_7] =  { AFE_PORT_ID_QUINARY_TDM_TX_7,
				QUINARY_TDM_TX_7, 0, 1},
	[DISPLAY_PORT_RX] = { AFE_PORT_ID_HDMI_OVER_DP_RX,
				DISPLAY_PORT_RX, 1, 1},
	[WSA_CODEC_DMA_RX_0] = { AFE_PORT_ID_WSA_CODEC_DMA_RX_0,
				WSA_CODEC_DMA_RX_0, 1, 1},
	[WSA_CODEC_DMA_TX_0] = { AFE_PORT_ID_WSA_CODEC_DMA_TX_0,
				WSA_CODEC_DMA_TX_0, 0, 1},
	[WSA_CODEC_DMA_RX_1] = { AFE_PORT_ID_WSA_CODEC_DMA_RX_1,
				WSA_CODEC_DMA_RX_1, 1, 1},
	[WSA_CODEC_DMA_TX_1] = { AFE_PORT_ID_WSA_CODEC_DMA_TX_1,
				WSA_CODEC_DMA_TX_1, 0, 1},
	[WSA_CODEC_DMA_TX_2] = { AFE_PORT_ID_WSA_CODEC_DMA_TX_2,
				WSA_CODEC_DMA_TX_2, 0, 1},
	[VA_CODEC_DMA_TX_0] = { AFE_PORT_ID_VA_CODEC_DMA_TX_0,
				VA_CODEC_DMA_TX_0, 0, 1},
	[VA_CODEC_DMA_TX_1] = { AFE_PORT_ID_VA_CODEC_DMA_TX_1,
				VA_CODEC_DMA_TX_1, 0, 1},
	[VA_CODEC_DMA_TX_2] = { AFE_PORT_ID_VA_CODEC_DMA_TX_2,
				VA_CODEC_DMA_TX_2, 0, 1},
	[RX_CODEC_DMA_RX_0] = { AFE_PORT_ID_RX_CODEC_DMA_RX_0,
				RX_CODEC_DMA_RX_0, 1, 1},
	[TX_CODEC_DMA_TX_0] = { AFE_PORT_ID_TX_CODEC_DMA_TX_0,
				TX_CODEC_DMA_TX_0, 0, 1},
	[RX_CODEC_DMA_RX_1] = { AFE_PORT_ID_RX_CODEC_DMA_RX_1,
				RX_CODEC_DMA_RX_1, 1, 1},
	[TX_CODEC_DMA_TX_1] = { AFE_PORT_ID_TX_CODEC_DMA_TX_1,
				TX_CODEC_DMA_TX_1, 0, 1},
	[RX_CODEC_DMA_RX_2] = { AFE_PORT_ID_RX_CODEC_DMA_RX_2,
				RX_CODEC_DMA_RX_2, 1, 1},
	[TX_CODEC_DMA_TX_2] = { AFE_PORT_ID_TX_CODEC_DMA_TX_2,
				TX_CODEC_DMA_TX_2, 0, 1},
	[RX_CODEC_DMA_RX_3] = { AFE_PORT_ID_RX_CODEC_DMA_RX_3,
				RX_CODEC_DMA_RX_3, 1, 1},
	[TX_CODEC_DMA_TX_3] = { AFE_PORT_ID_TX_CODEC_DMA_TX_3,
				TX_CODEC_DMA_TX_3, 0, 1},
	[RX_CODEC_DMA_RX_4] = { AFE_PORT_ID_RX_CODEC_DMA_RX_4,
				RX_CODEC_DMA_RX_4, 1, 1},
	[TX_CODEC_DMA_TX_4] = { AFE_PORT_ID_TX_CODEC_DMA_TX_4,
				TX_CODEC_DMA_TX_4, 0, 1},
	[RX_CODEC_DMA_RX_5] = { AFE_PORT_ID_RX_CODEC_DMA_RX_5,
				RX_CODEC_DMA_RX_5, 1, 1},
	[TX_CODEC_DMA_TX_5] = { AFE_PORT_ID_TX_CODEC_DMA_TX_5,
				TX_CODEC_DMA_TX_5, 0, 1},
	[RX_CODEC_DMA_RX_6] = { AFE_PORT_ID_RX_CODEC_DMA_RX_6,
				RX_CODEC_DMA_RX_6, 1, 1},
	[RX_CODEC_DMA_RX_7] = { AFE_PORT_ID_RX_CODEC_DMA_RX_7,
				RX_CODEC_DMA_RX_7, 1, 1},
	[USB_RX] = { AFE_PORT_ID_USB_RX, USB_RX, 1, 1},
	[USB_TX] = { AFE_PORT_ID_USB_TX, USB_TX, 0, 1},
};

static void q6afe_port_free(struct kref *ref)
{
	struct q6afe_port *port;
	struct q6afe *afe;
	unsigned long flags;

	port = container_of(ref, struct q6afe_port, refcount);
	afe = port->afe;
	spin_lock_irqsave(&afe->port_list_lock, flags);
	list_del(&port->node);
	spin_unlock_irqrestore(&afe->port_list_lock, flags);
	kfree(port->avcs_mod_payload);
	kfree(port->scfg);
	kfree(port);
}

static struct q6afe_port *q6afe_find_port(struct q6afe *afe, int token)
{
	struct q6afe_port *p;
	struct q6afe_port *ret = NULL;
	unsigned long flags;

	spin_lock_irqsave(&afe->port_list_lock, flags);
	list_for_each_entry(p, &afe->port_list, node)
		if (p->token == token) {
			ret = p;
			kref_get(&p->refcount);
			break;
		}

	spin_unlock_irqrestore(&afe->port_list_lock, flags);
	return ret;
}

static int q6afe_callback(struct apr_device *adev, struct apr_resp_pkt *data)
{
	struct q6afe *afe = dev_get_drvdata(&adev->dev);
	struct aprv2_ibasic_rsp_result_t *res;
	struct apr_hdr *hdr = &data->hdr;
	struct q6afe_port *port;

	if (!data->payload_size)
		return 0;

	res = data->payload;
	switch (hdr->opcode) {
	case APR_BASIC_RSP_RESULT: {
		if (res->status) {
			dev_err(afe->dev, "cmd = 0x%x returned error = 0x%x\n",
				res->opcode, res->status);
		}
		switch (res->opcode) {
		case AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST:
		case AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST:
		case AFE_CMD_SHARED_MEM_MAP_REGIONS:
		case AFE_CMD_ADD_TOPOLOGIES:
			afe->result = *res;
			wake_up(&afe->wait);
			break;
		case AFE_PORT_CMD_SET_PARAM_V2:
		case AFE_PORT_CMD_SET_PARAM_V3:
		case AFE_PORT_CMD_DEVICE_STOP:
		case AFE_PORT_CMD_DEVICE_START:
		case AFE_SVC_CMD_SET_PARAM:
			port = q6afe_find_port(afe, hdr->token);
			if (port) {
				port->result = *res;
				wake_up(&port->wait);
				kref_put(&port->refcount, q6afe_port_free);
			} else if (hdr->token == AFE_CLK_TOKEN) {
				afe->result = *res;
				wake_up(&afe->wait);
			}
			break;
		default:
			dev_err(afe->dev, "Unknown cmd 0x%x\n",	res->opcode);
			break;
		}
	}
		break;
	case AFE_CMDRSP_SHARED_MEM_MAP_REGIONS:
		if (data->payload_size < sizeof(u32))
			return -EINVAL;
		afe->shm_handle = *(u32 *)data->payload;
		afe->result.opcode = hdr->opcode;
		afe->result.status = 0;
		wake_up(&afe->wait);
		break;
	case AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST:
		if (data->payload_size < sizeof(u32) ||
		    hdr->token >= ARRAY_SIZE(afe->vote_handle))
			return -EINVAL;
		afe->vote_handle[hdr->token] = *(u32 *)data->payload;
		afe->result.opcode = hdr->opcode;
		afe->result.status = 0;
		wake_up(&afe->wait);
		break;
	default:
		break;
	}

	return 0;
}

/**
 * q6afe_get_port_id() - Get port id from a given port index
 *
 * @index: port index
 *
 * Return: Will be an negative on error or valid port_id on success
 */
int q6afe_get_port_id(int index)
{
	if (index < 0 || index >= AFE_PORT_MAX)
		return -EINVAL;

	return port_maps[index].port_id;
}
EXPORT_SYMBOL_GPL(q6afe_get_port_id);

static int afe_apr_send_pkt(struct q6afe *afe, struct apr_pkt *pkt,
			    struct q6afe_port *port, uint32_t rsp_opcode)
{
	wait_queue_head_t *wait;
	struct aprv2_ibasic_rsp_result_t *result;
	int ret;

	mutex_lock(&afe->lock);
	if (port) {
		wait = &port->wait;
		result = &port->result;
	} else {
		result = &afe->result;
		wait = &afe->wait;
	}

	result->opcode = 0;
	result->status = 0;

	for (int tries = 0; tries < 25; tries++) {
		ret = apr_send_pkt(afe->apr, pkt);
		if (ret >= 0 || (ret != -EAGAIN && ret != -EBUSY))
			break;
		msleep(20);
	}
	if (ret < 0) {
		dev_err(afe->dev, "packet not transmitted (%d)\n", ret);
		if (ret != -EAGAIN && ret != -EBUSY)
			ret = -EINVAL;
		goto err;
	}

	ret = wait_event_timeout(*wait, (result->opcode == rsp_opcode ||
				 (result->opcode == pkt->hdr.opcode && result->status)),
				 msecs_to_jiffies(TIMEOUT_MS));
	if (!ret) {
		ret = -ETIMEDOUT;
	} else if (result->status > 0) {
		dev_err(afe->dev, "DSP returned error[%x]\n",
			result->status);
		ret = -EINVAL;
	} else {
		ret = 0;
	}

err:
	mutex_unlock(&afe->lock);

	return ret;
}

static int q6afe_set_param(struct q6afe *afe, struct q6afe_port *port,
			   void *data, int param_id, int module_id, int psize,
			   int token)
{
	struct afe_svc_cmd_set_param *param;
	struct afe_port_param_data_v2 *pdata;
	struct apr_pkt *pkt;
	int ret, pkt_size;
	void *p, *pl;

	pkt_size = APR_HDR_SIZE + sizeof(*param) + sizeof(*pdata) + psize;
	p = kzalloc(pkt_size, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	pkt = p;
	param = p + APR_HDR_SIZE;
	pdata = p + APR_HDR_SIZE + sizeof(*param);
	pl = p + APR_HDR_SIZE + sizeof(*param) + sizeof(*pdata);
	memcpy(pl, data, psize);

	pkt->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					   APR_HDR_LEN(APR_HDR_SIZE),
					   APR_PKT_VER);
	pkt->hdr.pkt_size = pkt_size;
	pkt->hdr.src_port = 0;
	pkt->hdr.dest_port = 0;
	pkt->hdr.token = token;
	pkt->hdr.opcode = AFE_SVC_CMD_SET_PARAM;

	param->payload_size = sizeof(*pdata) + psize;
	param->payload_address_lsw = 0x00;
	param->payload_address_msw = 0x00;
	param->mem_map_handle = 0x00;
	pdata->module_id = module_id;
	pdata->param_id = param_id;
	pdata->param_size = psize;

	ret = afe_apr_send_pkt(afe, pkt, port, AFE_SVC_CMD_SET_PARAM);
	if (ret)
		dev_err(afe->dev, "AFE set params failed %d\n", ret);

	kfree(pkt);
	return ret;
}

static int q6afe_port_set_param(struct q6afe_port *port, void *data,
				int param_id, int module_id, int psize)
{
	return q6afe_set_param(port->afe, port, data, param_id, module_id,
			       psize, port->token);
}

static int q6afe_port_set_param_v2(struct q6afe_port *port, void *data,
				   int param_id, int module_id, int psize)
{
	struct afe_port_cmd_set_param_v2 *param;
	struct afe_port_param_data_v2 *pdata;
	struct q6afe *afe = port->afe;
	struct apr_pkt *pkt;
	u16 port_id = port->id;
	int ret, pkt_size;
	void *p, *pl;

	pkt_size = APR_HDR_SIZE + sizeof(*param) + sizeof(*pdata) + psize;
	p = kzalloc(pkt_size, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	pkt = p;
	param = p + APR_HDR_SIZE;
	pdata = p + APR_HDR_SIZE + sizeof(*param);
	pl = p + APR_HDR_SIZE + sizeof(*param) + sizeof(*pdata);
	memcpy(pl, data, psize);

	pkt->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					   APR_HDR_LEN(APR_HDR_SIZE),
					   APR_PKT_VER);
	pkt->hdr.pkt_size = pkt_size;
	pkt->hdr.src_port = 0;
	pkt->hdr.dest_port = 0;
	pkt->hdr.token = port->token;
	pkt->hdr.opcode = AFE_PORT_CMD_SET_PARAM_V2;

	param->port_id = port_id;
	param->payload_size = sizeof(*pdata) + psize;
	param->payload_address_lsw = 0x00;
	param->payload_address_msw = 0x00;
	param->mem_map_handle = 0x00;
	pdata->module_id = module_id;
	pdata->param_id = param_id;
	pdata->param_size = psize;

	ret = afe_apr_send_pkt(afe, pkt, port, AFE_PORT_CMD_SET_PARAM_V2);
	if (ret)
		dev_err(afe->dev, "AFE enable for port 0x%x failed %d\n",
		       port_id, ret);

	kfree(pkt);
	return ret;
}

static int q6afe_port_set_param_v3(struct q6afe_port *port, const void *data,
				   u32 param_id, u32 module_id,
				   u16 instance_id, u32 psize)
{
	struct afe_port_cmd_set_param_v3 *param;
	struct afe_port_param_data_v3 *pdata;
	struct q6afe *afe = port->afe;
	struct apr_pkt *pkt;
	u16 port_id = port->id;
	int ret, pkt_size;
	void *p, *pl;

	pkt_size = APR_HDR_SIZE + sizeof(*param) + sizeof(*pdata) + psize;
	p = kzalloc(pkt_size, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	pkt = p;
	param = p + APR_HDR_SIZE;
	pdata = p + APR_HDR_SIZE + sizeof(*param);
	pl = p + APR_HDR_SIZE + sizeof(*param) + sizeof(*pdata);
	if (psize)
		memcpy(pl, data, psize);

	pkt->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					   APR_HDR_LEN(APR_HDR_SIZE),
					   APR_PKT_VER);
	pkt->hdr.pkt_size = pkt_size;
	pkt->hdr.src_port = 0;
	pkt->hdr.dest_port = 0;
	pkt->hdr.token = port->token;
	pkt->hdr.opcode = AFE_PORT_CMD_SET_PARAM_V3;

	param->port_id = port_id;
	param->payload_size = sizeof(*pdata) + psize;
	pdata->module_id = module_id;
	pdata->instance_id = instance_id;
	pdata->param_id = param_id;
	pdata->param_size = psize;

	ret = afe_apr_send_pkt(afe, pkt, port, AFE_PORT_CMD_SET_PARAM_V3);
	if (ret)
		dev_err(afe->dev,
			"AFE set_param_v3 port 0x%x mod 0x%x param 0x%x failed %d\n",
			port_id, module_id, param_id, ret);

	kfree(pkt);
	return ret;
}

static void q6afe_unload_avcs_modules(struct q6afe_port *port)
{
	if (!port || !port->avcs_mod_payload)
		return;

	q6core_avcs_load_unload_modules(port->avcs_mod_payload, false);
	kfree(port->avcs_mod_payload);
	port->avcs_mod_payload = NULL;
}

static int q6afe_load_avcs_modules(struct q6afe_port *port, bool is_enc,
				   u32 format_id)
{
	struct q6core_svc_api_info ainfo = {0};
	struct avcs_load_unload_modules_payload *payload;
	u32 num_modules = 2;
	int ret;

	if (q6core_get_svc_api_info(APR_SVC_ADSP_CORE, &ainfo) == 0 &&
	    ainfo.api_version < AVCS_API_VERSION_V5)
		return 0;

	q6afe_unload_avcs_modules(port);

	if (!is_enc && (format_id == Q6AFE_CODEC_TYPE_LDAC ||
			format_id == Q6AFE_MEDIA_FMT_APTX_ADAPTIVE))
		num_modules = 1;

	payload = kzalloc(struct_size(payload, load_unload_info, num_modules),
			  GFP_KERNEL);
	if (!payload)
		return -ENOMEM;

	payload->num_modules = num_modules;
	if (is_enc) {
		payload->load_unload_info[0].module_type = AMDB_MODULE_TYPE_PACKETIZER;
		payload->load_unload_info[0].id1 = AFE_MODULE_ID_PACKETIZER_COP;
		payload->load_unload_info[1].module_type = AMDB_MODULE_TYPE_ENCODER;
		payload->load_unload_info[1].id1 = format_id;
	} else {
		payload->load_unload_info[0].module_type = AMDB_MODULE_TYPE_DEPACKETIZER;
		payload->load_unload_info[0].id1 =
			(format_id == Q6AFE_CODEC_TYPE_LDAC) ?
			AFE_MODULE_ID_DEPACKETIZER_COP :
			AFE_MODULE_ID_DEPACKETIZER_COP_V1;
		if (num_modules > 1) {
			payload->load_unload_info[1].module_type = AMDB_MODULE_TYPE_DECODER;
			payload->load_unload_info[1].id1 = format_id;
		}
	}

	ret = q6core_avcs_load_unload_modules(payload, true);
	if (ret < 0) {
		dev_err(port->afe->dev,
			"AVCS load modules failed for port 0x%x fmt 0x%x: %d\n",
			port->id, format_id, ret);
		kfree(payload);
		return ret;
	}

	port->avcs_mod_payload = payload;
	return 0;
}

static int q6afe_send_enc_config(struct q6afe_port *port)
{
	const struct q6afe_enc_config *ecfg = &port->a2dp_enc_cfg;
	const union q6afe_enc_config_data *cfg = &ecfg->data;
	u32 format = ecfg->format;
	struct afe_enc_cfg_blk_param *enc_blk;
	struct afe_port_media_type media_type = {0};
	u32 pkt_id = AFE_MODULE_ID_PACKETIZER_COP;
	u32 scrambler = ecfg->scrambler_mode;
	u32 blk_param_size;
	int ret;

	switch (format) {
	case Q6AFE_MEDIA_FMT_SBC:
	case Q6AFE_MEDIA_FMT_AAC_V2:
	case Q6AFE_MEDIA_FMT_APTX:
	case Q6AFE_MEDIA_FMT_APTX_HD:
	case Q6AFE_MEDIA_FMT_CELT:
	case Q6AFE_MEDIA_FMT_LDAC:
	case Q6AFE_MEDIA_FMT_APTX_ADAPTIVE:
	case Q6AFE_MEDIA_FMT_APTX_AD_SPEECH:
		break;
	default:
		return 0;
	}

	enc_blk = kzalloc(sizeof(*enc_blk), GFP_KERNEL);
	if (!enc_blk)
		return -ENOMEM;

	ret = q6afe_port_set_param_v3(port, &format,
				      AFE_ENCODER_PARAM_ID_ENC_FMT_ID,
				      AFE_MODULE_ID_ENCODER, 0, sizeof(format));
	if (ret)
		goto out;

	enc_blk->enc_blk_config = *cfg;
	if (format == Q6AFE_MEDIA_FMT_LDAC) {
		blk_param_size = sizeof(*enc_blk) - sizeof(struct q6afe_abr_enc_cfg);
		enc_blk->enc_cfg_blk_size = sizeof(enc_blk->enc_blk_config) -
					    sizeof(struct q6afe_abr_enc_cfg);
	} else if (format == Q6AFE_MEDIA_FMT_AAC_V2) {
		blk_param_size = sizeof(*enc_blk) -
				 sizeof(struct q6afe_aac_frame_size_control);
		enc_blk->enc_cfg_blk_size = sizeof(enc_blk->enc_blk_config) -
					    sizeof(struct q6afe_aac_frame_size_control);
	} else if (format == Q6AFE_MEDIA_FMT_APTX_AD_SPEECH) {
		blk_param_size = sizeof(struct afe_enc_aptx_ad_speech_cfg_blk_param);
		enc_blk->enc_cfg_blk_size = sizeof(struct q6afe_custom_enc_cfg);
	} else {
		blk_param_size = sizeof(*enc_blk);
		enc_blk->enc_cfg_blk_size = sizeof(enc_blk->enc_blk_config);
	}

	ret = q6afe_port_set_param_v3(port, enc_blk,
				      AFE_ENCODER_PARAM_ID_ENC_CFG_BLK,
				      AFE_MODULE_ID_ENCODER, 0, blk_param_size);
	if (ret)
		goto out;

	if (format == Q6AFE_MEDIA_FMT_AAC_V2) {
		if (cfg->aac_config.frame_ctl.ctl_value > 0) {
			ret = q6afe_port_set_param_v3(port,
						      &cfg->aac_config.frame_ctl,
						      AFE_PARAM_ID_AAC_FRM_SIZE_CONTROL,
						      AFE_MODULE_ID_ENCODER, 0,
						      sizeof(cfg->aac_config.frame_ctl));
			if (ret)
				goto out;
		}
		if (cfg->aac_config.frame_ctl_v2.ctl_value > 0) {
			ret = q6afe_port_set_param_v3(port,
						      &cfg->aac_config.frame_ctl_v2,
						      AFE_PARAM_ID_AAC_FRM_SIZE_CONTROL,
						      AFE_MODULE_ID_ENCODER, 0,
						      sizeof(cfg->aac_config.frame_ctl_v2));
			if (ret)
				goto out;
		}
	}

	if (format == Q6AFE_MEDIA_FMT_APTX) {
		u32 sync_mode = cfg->aptx_config.aptx_v2_cfg.sync_mode;

		ret = q6afe_port_set_param_v3(port, &sync_mode,
					      AFE_PARAM_ID_APTX_SYNC_MODE,
					      AFE_MODULE_ID_ENCODER, 0,
					      sizeof(sync_mode));
		if (ret)
			goto out;
	}

	if (format == Q6AFE_MEDIA_FMT_APTX_ADAPTIVE) {
		ret = q6afe_port_set_param_v3(port, &cfg->aptx_ad_config.aptx_ad_cfg,
					      AFE_ID_APTX_ADAPTIVE_ENC_INIT,
					      AFE_MODULE_ID_ENCODER, 0,
					      sizeof(cfg->aptx_ad_config.aptx_ad_cfg));
		if (ret)
			goto out;
	}

	if (format == Q6AFE_MEDIA_FMT_APTX_AD_SPEECH) {
		ret = q6afe_port_set_param_v3(port, &cfg->aptx_ad_speech_config.speech_mode,
					      AVS_DECODER_PARAM_ID_APTX_AD_SPEECH_ENC_INIT,
					      AFE_MODULE_ID_ENCODER, 0,
					      sizeof(cfg->aptx_ad_speech_config.speech_mode));
		if (ret)
			goto out;
	}

	ret = q6afe_port_set_param_v3(port, &pkt_id,
				      AFE_ENCODER_PARAM_ID_PACKETIZER_ID,
				      AFE_MODULE_ID_ENCODER, 0, sizeof(pkt_id));
	if (ret)
		goto out;

	if (format != Q6AFE_MEDIA_FMT_APTX_AD_SPEECH) {
		ret = q6afe_port_set_param_v3(port, &scrambler,
					      AFE_ENCODER_PARAM_ID_ENABLE_SCRAMBLING,
					      AFE_MODULE_ID_ENCODER, 0, sizeof(scrambler));
		if (ret)
			goto out;
	}

	if (format == Q6AFE_MEDIA_FMT_APTX) {
		u32 mono_mode = ecfg->mono_mode;

		q6afe_port_set_param_v3(port, &mono_mode,
					CAPI_V2_PARAM_ID_APTX_ENC_SWITCH_TO_MONO,
					AFE_MODULE_ID_ENCODER, 0, sizeof(mono_mode));
	}

	if ((format == Q6AFE_MEDIA_FMT_LDAC &&
	     cfg->ldac_config.abr_config.is_abr_enabled) ||
	    format == Q6AFE_MEDIA_FMT_APTX_ADAPTIVE ||
	    format == Q6AFE_MEDIA_FMT_APTX_AD_SPEECH) {
		const struct q6afe_imc_dec_enc_info *imc;

		if (format != Q6AFE_MEDIA_FMT_APTX_AD_SPEECH) {
			const struct q6afe_quality_level_to_bitrate_info *map =
				(format == Q6AFE_MEDIA_FMT_APTX_ADAPTIVE) ?
				&cfg->aptx_ad_config.abr_cfg.mapping_info :
				&cfg->ldac_config.abr_config.mapping_info;

			ret = q6afe_port_set_param_v3(port, map,
						      AFE_ENCODER_PARAM_ID_BIT_RATE_LEVEL_MAP,
						      AFE_MODULE_ID_ENCODER, 0,
						      sizeof(*map));
			if (ret)
				goto out;
		}

		if (format == Q6AFE_MEDIA_FMT_APTX_ADAPTIVE)
			imc = &cfg->aptx_ad_config.abr_cfg.imc_info;
		else if (format == Q6AFE_MEDIA_FMT_APTX_AD_SPEECH)
			imc = &cfg->aptx_ad_speech_config.imc_info;
		else
			imc = &cfg->ldac_config.abr_config.imc_info;

		ret = q6afe_port_set_param_v3(port, imc,
					      AFE_ENCDEC_PARAM_ID_DEC_TO_ENC_COMMUNICATION,
					      AFE_MODULE_ID_ENCODER, 0, sizeof(*imc));
		if (ret)
			goto out;
	}

	media_type.minor_version = AFE_API_VERSION_PORT_MEDIA_TYPE;
	if (format == Q6AFE_MEDIA_FMT_LDAC)
		media_type.sample_rate = cfg->ldac_config.custom_config.sample_rate;
	else if (format == Q6AFE_MEDIA_FMT_APTX_ADAPTIVE)
		media_type.sample_rate = cfg->aptx_ad_config.custom_cfg.sample_rate;
	else if (format == Q6AFE_MEDIA_FMT_APTX_AD_SPEECH)
		media_type.sample_rate = cfg->aptx_ad_speech_config.custom_cfg.sample_rate;
	else
		media_type.sample_rate = port->port_cfg.slim_cfg.sample_rate;

	media_type.bit_width = port->a2dp_in_bit_width ?
			       port->a2dp_in_bit_width :
			       port->port_cfg.slim_cfg.bit_width;
	media_type.num_channels = port->a2dp_in_channels ?
				  port->a2dp_in_channels :
				  port->port_cfg.slim_cfg.num_channels;
	media_type.data_format = AFE_PORT_DATA_FORMAT_PCM;

	ret = q6afe_port_set_param_v3(port, &media_type,
				      AFE_PARAM_ID_PORT_MEDIA_TYPE,
				      AFE_MODULE_PORT, 0, sizeof(media_type));
	if (ret)
		goto out;

	if (format == Q6AFE_MEDIA_FMT_APTX_AD_SPEECH) {
		struct afe_matched_port mp = {
			.minor_version = AFE_API_VERSION_PORT_MEDIA_TYPE,
			.enable = AFE_MATCHED_PORT_ENABLE,
		};

		ret = q6afe_port_set_param_v3(port, &mp,
					      AFE_PARAM_ID_RATE_MATCHED_PORT,
					      AFE_MODULE_PORT, 0, sizeof(mp));
	}

out:
	kfree(enc_blk);
	return ret;
}

static int q6afe_send_dec_config(struct q6afe_port *port)
{
	const struct q6afe_dec_config *cfg = &port->a2dp_dec_cfg;
	u32 format = cfg->format;
	u32 depkt_id = (format == Q6AFE_CODEC_TYPE_LDAC) ?
		       AFE_MODULE_ID_DEPACKETIZER_COP :
		       AFE_MODULE_ID_DEPACKETIZER_COP_V1;
	struct afe_port_media_type media_type = {0};
	int ret;

	ret = q6afe_port_set_param_v3(port, &depkt_id,
				      AFE_DECODER_PARAM_ID_DEPACKETIZER_ID,
				      AFE_MODULE_ID_DECODER, 0, sizeof(depkt_id));
	if (ret)
		return ret;

	switch (format) {
	case Q6AFE_MEDIA_FMT_SBC:
	case Q6AFE_MEDIA_FMT_AAC_V2:
	case Q6AFE_MEDIA_FMT_MP3: {
		struct avs_dec_congestion_buffer_param buf_param = {0};

		ret = q6afe_port_set_param_v3(port, &buf_param,
					      AFE_DECODER_PARAM_ID_CONGESTION_BUFFER_SIZE,
					      AFE_MODULE_ID_DECODER, 0,
					      sizeof(buf_param));
		if (ret)
			return ret;
		break;
	}
	default:
		ret = q6afe_port_set_param_v3(port, &cfg->abr_dec_cfg.imc_info,
					      AFE_ENCDEC_PARAM_ID_DEC_TO_ENC_COMMUNICATION,
					      AFE_MODULE_ID_DECODER, 0,
					      sizeof(cfg->abr_dec_cfg.imc_info));
		if (ret)
			return ret;
		break;
	}

	media_type.minor_version = AFE_API_VERSION_PORT_MEDIA_TYPE;
	switch (format) {
	case Q6AFE_MEDIA_FMT_AAC_V2:
		media_type.sample_rate = cfg->data.aac_config.sample_rate;
		break;
	case Q6AFE_MEDIA_FMT_SBC:
		media_type.sample_rate = cfg->data.sbc_config.sample_rate;
		break;
	case Q6AFE_MEDIA_FMT_APTX_AD_SPEECH:
		media_type.sample_rate = 32000;
		break;
	default:
		media_type.sample_rate = port->port_cfg.slim_cfg.sample_rate;
		break;
	}
	media_type.bit_width = port->a2dp_in_bit_width ?
			       port->a2dp_in_bit_width :
			       port->port_cfg.slim_cfg.bit_width;
	media_type.num_channels = port->a2dp_in_channels ?
				  port->a2dp_in_channels :
				  port->port_cfg.slim_cfg.num_channels;
	media_type.data_format = AFE_PORT_DATA_FORMAT_PCM;

	ret = q6afe_port_set_param_v3(port, &media_type,
				      AFE_PARAM_ID_PORT_MEDIA_TYPE,
				      AFE_MODULE_PORT, 0, sizeof(media_type));
	if (ret)
		return ret;

	if (format != Q6AFE_MEDIA_FMT_SBC && format != Q6AFE_MEDIA_FMT_AAC_V2 &&
	    format != Q6AFE_MEDIA_FMT_APTX_ADAPTIVE &&
	    format != Q6AFE_MEDIA_FMT_APTX_AD_SPEECH)
		return 0;

	if (format == Q6AFE_MEDIA_FMT_APTX_ADAPTIVE &&
	    cfg->abr_dec_cfg.is_abr_enabled)
		return 0;

	if (format == Q6AFE_MEDIA_FMT_APTX_AD_SPEECH) {
		struct afe_matched_port mp = {
			.minor_version = AFE_API_VERSION_PORT_MEDIA_TYPE,
			.enable = AFE_MATCHED_PORT_ENABLE,
		};

		ret = q6afe_port_set_param_v3(port, &mp,
					      AFE_PARAM_ID_RATE_MATCHED_PORT,
					      AFE_MODULE_PORT, 0, sizeof(mp));
		if (ret)
			return ret;
	}

	ret = q6afe_port_set_param_v3(port, &format,
				      AFE_DECODER_PARAM_ID_DEC_FMT_ID,
				      AFE_MODULE_ID_DECODER, 0, sizeof(format));
	if (ret)
		return ret;

	if (format == Q6AFE_MEDIA_FMT_AAC_V2 ||
	    format == Q6AFE_MEDIA_FMT_APTX_ADAPTIVE) {
		ret = q6afe_port_set_param_v3(port, &cfg->data,
					      AVS_DECODER_PARAM_ID_DEC_MEDIA_FMT,
					      AFE_MODULE_ID_DECODER, 0,
					      sizeof(cfg->data));
	} else if (format == Q6AFE_MEDIA_FMT_APTX_AD_SPEECH) {
		ret = q6afe_port_set_param_v3(port,
					      &cfg->data.aptx_ad_speech_config.speech_mode,
					      AVS_DECODER_PARAM_ID_APTX_AD_SPEECH_DEC_INIT,
					      AFE_MODULE_ID_DECODER, 0,
					      sizeof(cfg->data.aptx_ad_speech_config.speech_mode));
	}

	return ret;
}

void q6afe_port_set_a2dp_enc_cfg(struct q6afe_port *port,
				 const struct q6afe_enc_config *enc_cfg,
				 u16 in_channels, u16 in_bit_width)
{
	if (!port)
		return;

	if (enc_cfg)
		port->a2dp_enc_cfg = *enc_cfg;
	else
		memset(&port->a2dp_enc_cfg, 0, sizeof(port->a2dp_enc_cfg));
	port->a2dp_in_channels = in_channels;
	port->a2dp_in_bit_width = in_bit_width;
}
EXPORT_SYMBOL_GPL(q6afe_port_set_a2dp_enc_cfg);

void q6afe_port_set_a2dp_dec_cfg(struct q6afe_port *port,
				 const struct q6afe_dec_config *dec_cfg,
				 u16 out_channels, u16 out_bit_width)
{
	if (!port)
		return;

	if (dec_cfg)
		port->a2dp_dec_cfg = *dec_cfg;
	else
		memset(&port->a2dp_dec_cfg, 0, sizeof(port->a2dp_dec_cfg));
	port->a2dp_in_channels = out_channels;
	port->a2dp_in_bit_width = out_bit_width;
}
EXPORT_SYMBOL_GPL(q6afe_port_set_a2dp_dec_cfg);

int q6afe_set_tws_channel_mode(struct q6afe_port *port, u32 format,
			       u32 channel_mode)
{
	u32 param_id;

	if (!port)
		return -EINVAL;

	if (format == Q6AFE_MEDIA_FMT_APTX)
		param_id = CAPI_V2_PARAM_ID_APTX_ENC_SWITCH_TO_MONO;
	else if (format == Q6AFE_MEDIA_FMT_APTX_ADAPTIVE)
		param_id = CAPI_V2_PARAM_ID_APTX_AD_ENC_SWITCH_TO_MONO;
	else
		return -EINVAL;

	return q6afe_port_set_param_v3(port, &channel_mode, param_id,
				       AFE_MODULE_ID_ENCODER, 0,
				       sizeof(channel_mode));
}
EXPORT_SYMBOL_GPL(q6afe_set_tws_channel_mode);

static int q6afe_port_set_lpass_clock(struct q6afe_port *port,
				 struct afe_clk_cfg *cfg)
{
	return q6afe_port_set_param_v2(port, cfg,
				       AFE_PARAM_ID_LPAIF_CLK_CONFIG,
				       AFE_MODULE_AUDIO_DEV_INTERFACE,
				       sizeof(*cfg));
}

static int q6afe_set_lpass_clock_v2(struct q6afe_port *port,
				 struct afe_clk_set *cfg)
{
	return q6afe_port_set_param(port, cfg, AFE_PARAM_ID_CLOCK_SET,
				    AFE_MODULE_CLOCK_SET, sizeof(*cfg));
}

static int q6afe_set_digital_codec_core_clock(struct q6afe_port *port,
					      struct afe_digital_clk_cfg *cfg)
{
	return q6afe_port_set_param_v2(port, cfg,
				       AFE_PARAM_ID_INT_DIGITAL_CDC_CLK_CONFIG,
				       AFE_MODULE_AUDIO_DEV_INTERFACE,
				       sizeof(*cfg));
}

int q6afe_set_lpass_clock(struct device *dev, int clk_id, int attri,
			  int clk_root, unsigned int freq)
{
	struct q6afe *afe = dev_get_drvdata(dev->parent);
	struct afe_clk_set cset = {0,};
	int ret, tries;

	if (!q6core_is_adsp_ready())
		return -EPROBE_DEFER;

	cset.clk_set_minor_version = AFE_API_VERSION_CLOCK_SET;
	cset.clk_id = clk_id;
	cset.clk_freq_in_hz = freq;
	cset.clk_attri = attri;
	cset.clk_root = clk_root;
	cset.enable = !!freq;

	for (tries = 0; tries < 3; tries++) {
		ret = q6afe_set_param(afe, NULL, &cset, AFE_PARAM_ID_CLOCK_SET,
				      AFE_MODULE_CLOCK_SET, sizeof(cset),
				      AFE_CLK_TOKEN);
		if (!ret) {
			afe->clk_ready = true;
			return 0;
		}
		if (afe->clk_ready)
			break;
		msleep(50);
	}

	return afe->clk_ready ? ret : -EPROBE_DEFER;
}
EXPORT_SYMBOL_GPL(q6afe_set_lpass_clock);

int q6afe_port_set_sysclk(struct q6afe_port *port, int clk_id,
			  int clk_src, int clk_root,
			  unsigned int freq, int dir)
{
	struct afe_clk_cfg ccfg = {0,};
	struct afe_clk_set cset = {0,};
	struct afe_digital_clk_cfg dcfg = {0,};
	int ret;

	switch (clk_id) {
	case LPAIF_DIG_CLK:
		dcfg.i2s_cfg_minor_version = AFE_API_VERSION_I2S_CONFIG;
		dcfg.clk_val = freq;
		dcfg.clk_root = clk_root;
		ret = q6afe_set_digital_codec_core_clock(port, &dcfg);
		break;
	case LPAIF_BIT_CLK:
		ccfg.i2s_cfg_minor_version = AFE_API_VERSION_I2S_CONFIG;
		ccfg.clk_val1 = freq;
		ccfg.clk_src = clk_src;
		ccfg.clk_root = clk_root;
		ccfg.clk_set_mode = Q6AFE_LPASS_MODE_CLK1_VALID;
		ret = q6afe_port_set_lpass_clock(port, &ccfg);
		break;

	case LPAIF_OSR_CLK:
		ccfg.i2s_cfg_minor_version = AFE_API_VERSION_I2S_CONFIG;
		ccfg.clk_val2 = freq;
		ccfg.clk_src = clk_src;
		ccfg.clk_root = clk_root;
		ccfg.clk_set_mode = Q6AFE_LPASS_MODE_CLK2_VALID;
		ret = q6afe_port_set_lpass_clock(port, &ccfg);
		break;
	case Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT ... Q6AFE_LPASS_CLK_ID_QUI_MI2S_OSR:
	case Q6AFE_LPASS_CLK_ID_MCLK_1 ... Q6AFE_LPASS_CLK_ID_INT_MCLK_1:
	case Q6AFE_LPASS_CLK_ID_PRI_TDM_IBIT ... Q6AFE_LPASS_CLK_ID_QUIN_TDM_EBIT:
	case Q6AFE_LPASS_CLK_ID_WSA_CORE_MCLK ... Q6AFE_LPASS_CLK_ID_VA_CORE_2X_MCLK:
		cset.clk_set_minor_version = AFE_API_VERSION_CLOCK_SET;
		cset.clk_id = clk_id;
		cset.clk_freq_in_hz = freq;
		cset.clk_attri = clk_src;
		cset.clk_root = clk_root;
		cset.enable = !!freq;
		ret = q6afe_set_lpass_clock_v2(port, &cset);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}
EXPORT_SYMBOL_GPL(q6afe_port_set_sysclk);

/**
 * q6afe_port_stop() - Stop a afe port
 *
 * @port: Instance of port to stop
 *
 * Return: Will be an negative on packet size on success.
 */
int q6afe_port_stop(struct q6afe_port *port)
{
	struct afe_port_cmd_device_stop *stop;
	struct q6afe *afe = port->afe;
	struct apr_pkt *pkt;
	int port_id = port->id;
	int ret = 0;
	int index, pkt_size;
	void *p;

	index = port->token;
	if (index < 0 || index >= AFE_PORT_MAX) {
		dev_err(afe->dev, "AFE port index[%d] invalid!\n", index);
		return -EINVAL;
	}

	pkt_size = APR_HDR_SIZE + sizeof(*stop);
	p = kzalloc(pkt_size, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	pkt = p;
	stop = p + APR_HDR_SIZE;

	pkt->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					   APR_HDR_LEN(APR_HDR_SIZE),
					   APR_PKT_VER);
	pkt->hdr.pkt_size = pkt_size;
	pkt->hdr.src_port = 0;
	pkt->hdr.dest_port = 0;
	pkt->hdr.token = index;
	pkt->hdr.opcode = AFE_PORT_CMD_DEVICE_STOP;
	stop->port_id = port_id;
	stop->reserved = 0;

	ret = afe_apr_send_pkt(afe, pkt, port, AFE_PORT_CMD_DEVICE_STOP);
	if (ret)
		dev_err(afe->dev, "AFE close failed %d\n", ret);

	q6afe_unload_avcs_modules(port);

	kfree(pkt);
	return ret;
}
EXPORT_SYMBOL_GPL(q6afe_port_stop);

/**
 * q6afe_slim_port_prepare() - Prepare slim afe port.
 *
 * @port: Instance of afe port
 * @cfg: SLIM configuration for the afe port
 *
 */
void q6afe_slim_port_prepare(struct q6afe_port *port,
			     struct q6afe_slim_cfg *cfg)
{
	union afe_port_config *pcfg = &port->port_cfg;

	pcfg->slim_cfg.sb_cfg_minor_version = AFE_API_VERSION_SLIMBUS_CONFIG;
	pcfg->slim_cfg.sample_rate = cfg->sample_rate;
	pcfg->slim_cfg.bit_width = cfg->bit_width;
	pcfg->slim_cfg.num_channels = cfg->num_channels;
	pcfg->slim_cfg.data_format = cfg->data_format;
	pcfg->slim_cfg.shared_ch_mapping[0] = cfg->ch_mapping[0];
	pcfg->slim_cfg.shared_ch_mapping[1] = cfg->ch_mapping[1];
	pcfg->slim_cfg.shared_ch_mapping[2] = cfg->ch_mapping[2];
	pcfg->slim_cfg.shared_ch_mapping[3] = cfg->ch_mapping[3];

}
EXPORT_SYMBOL_GPL(q6afe_slim_port_prepare);

/**
 * q6afe_tdm_port_prepare() - Prepare tdm afe port.
 *
 * @port: Instance of afe port
 * @cfg: TDM configuration for the afe port
 *
 */
void q6afe_tdm_port_prepare(struct q6afe_port *port,
			     struct q6afe_tdm_cfg *cfg)
{
	union afe_port_config *pcfg = &port->port_cfg;

	pcfg->tdm_cfg.tdm_cfg_minor_version = AFE_API_VERSION_TDM_CONFIG;
	pcfg->tdm_cfg.num_channels = cfg->num_channels;
	pcfg->tdm_cfg.sample_rate = cfg->sample_rate;
	pcfg->tdm_cfg.bit_width = cfg->bit_width;
	pcfg->tdm_cfg.data_format = cfg->data_format;
	pcfg->tdm_cfg.sync_mode = cfg->sync_mode;
	pcfg->tdm_cfg.sync_src = cfg->sync_src;
	pcfg->tdm_cfg.nslots_per_frame = cfg->nslots_per_frame;

	pcfg->tdm_cfg.slot_width = cfg->slot_width;
	pcfg->tdm_cfg.slot_mask = cfg->slot_mask;
	port->scfg = kzalloc(sizeof(*port->scfg), GFP_KERNEL);
	if (!port->scfg)
		return;

	port->scfg->minor_version = AFE_API_VERSION_SLOT_MAPPING_CONFIG;
	port->scfg->num_channels = cfg->num_channels;
	port->scfg->bitwidth = cfg->bit_width;
	port->scfg->data_align_type = cfg->data_align_type;
	memcpy(port->scfg->ch_mapping, cfg->ch_mapping,
			sizeof(u16) * AFE_PORT_MAX_AUDIO_CHAN_CNT);
}
EXPORT_SYMBOL_GPL(q6afe_tdm_port_prepare);

/**
 * afe_port_send_usb_dev_param() - Send USB dev token
 *
 * @port: Instance of afe port
 * @cardidx: USB SND card index to reference
 * @pcmidx: USB SND PCM device index to reference
 * @direction: SNDRV_PCM_STREAM_PLAYBACK or SNDRV_PCM_STREAM_CAPTURE
 *
 * The USB dev token carries information about which USB SND card instance and
 * PCM device to execute the offload on.  This information is carried through
 * to the stream enable QMI request, which is handled by the offload class
 * driver.  The information is parsed to determine which USB device to query
 * the required resources for.
 */
int afe_port_send_usb_dev_param(struct q6afe_port *port, int cardidx, int pcmidx,
				int direction)
{
	struct afe_param_id_usb_audio_dev_params usb_dev;
	int ret;

	memset(&usb_dev, 0, sizeof(usb_dev));

	usb_dev.cfg_minor_version = AFE_API_MINOR_VERSION_USB_AUDIO_CONFIG;
	usb_dev.dev_token = (cardidx << 16) | (pcmidx << 8) | direction;
	port->port_cfg.usb_cfg.dev_token = usb_dev.dev_token;
	ret = q6afe_port_set_param_v2(port, &usb_dev,
				      AFE_PARAM_ID_USB_AUDIO_DEV_PARAMS,
				      AFE_MODULE_AUDIO_DEV_INTERFACE,
				      sizeof(usb_dev));
	if (ret)
		dev_err(port->afe->dev, "%s: AFE device param cmd failed %d\n",
			__func__, ret);

	return ret;
}
EXPORT_SYMBOL_GPL(afe_port_send_usb_dev_param);

static int afe_port_send_usb_params(struct q6afe_port *port, struct q6afe_usb_cfg *cfg)
{
	union afe_port_config *pcfg = &port->port_cfg;
	struct afe_param_id_usb_audio_dev_lpcm_fmt lpcm_fmt;
	struct afe_param_id_usb_audio_svc_interval svc_int;
	int ret;

	if (!pcfg) {
		dev_err(port->afe->dev, "%s: Error, no configuration data\n", __func__);
		return -EINVAL;
	}

	memset(&lpcm_fmt, 0, sizeof(lpcm_fmt));
	memset(&svc_int, 0, sizeof(svc_int));

	lpcm_fmt.cfg_minor_version = AFE_API_MINOR_VERSION_USB_AUDIO_CONFIG;
	lpcm_fmt.endian = pcfg->usb_cfg.endian;
	ret = q6afe_port_set_param_v2(port, &lpcm_fmt,
				      AFE_PARAM_ID_USB_AUDIO_DEV_LPCM_FMT,
				      AFE_MODULE_AUDIO_DEV_INTERFACE, sizeof(lpcm_fmt));
	if (ret) {
		dev_err(port->afe->dev, "%s: AFE device param cmd LPCM_FMT failed %d\n",
			__func__, ret);
		return ret;
	}

	svc_int.cfg_minor_version = AFE_API_MINOR_VERSION_USB_AUDIO_CONFIG;
	svc_int.svc_interval = pcfg->usb_cfg.service_interval;
	ret = q6afe_port_set_param_v2(port, &svc_int,
				      AFE_PARAM_ID_USB_AUDIO_SVC_INTERVAL,
				      AFE_MODULE_AUDIO_DEV_INTERFACE, sizeof(svc_int));
	if (ret)
		dev_err(port->afe->dev, "%s: AFE device param cmd svc_interval failed %d\n",
			__func__, ret);

	return ret;
}

/**
 * q6afe_usb_port_prepare() - Prepare usb afe port.
 *
 * @port: Instance of afe port
 * @cfg: USB configuration for the afe port
 *
 */
void q6afe_usb_port_prepare(struct q6afe_port *port,
			    struct q6afe_usb_cfg *cfg)
{
	union afe_port_config *pcfg = &port->port_cfg;

	pcfg->usb_cfg.cfg_minor_version = AFE_API_MINOR_VERSION_USB_AUDIO_CONFIG;
	pcfg->usb_cfg.sample_rate = cfg->sample_rate;
	pcfg->usb_cfg.num_channels = cfg->num_channels;
	pcfg->usb_cfg.bit_width = cfg->bit_width;
	pcfg->usb_cfg.endian = cfg->endian;
	pcfg->usb_cfg.service_interval = cfg->service_interval;

	afe_port_send_usb_params(port, cfg);
}
EXPORT_SYMBOL_GPL(q6afe_usb_port_prepare);

/**
 * q6afe_hdmi_port_prepare() - Prepare hdmi afe port.
 *
 * @port: Instance of afe port
 * @cfg: HDMI configuration for the afe port
 *
 */
void q6afe_hdmi_port_prepare(struct q6afe_port *port,
			     struct q6afe_hdmi_cfg *cfg)
{
	union afe_port_config *pcfg = &port->port_cfg;

	pcfg->hdmi_multi_ch.hdmi_cfg_minor_version =
					AFE_API_VERSION_HDMI_CONFIG;
	pcfg->hdmi_multi_ch.datatype = cfg->datatype;
	pcfg->hdmi_multi_ch.channel_allocation = cfg->channel_allocation;
	pcfg->hdmi_multi_ch.sample_rate = cfg->sample_rate;
	pcfg->hdmi_multi_ch.bit_width = cfg->bit_width;
}
EXPORT_SYMBOL_GPL(q6afe_hdmi_port_prepare);

/**
 * q6afe_i2s_port_prepare() - Prepare i2s afe port.
 *
 * @port: Instance of afe port
 * @cfg: I2S configuration for the afe port
 * Return: Will be an negative on error and zero on success.
 */
int q6afe_i2s_port_prepare(struct q6afe_port *port, struct q6afe_i2s_cfg *cfg)
{
	union afe_port_config *pcfg = &port->port_cfg;
	struct device *dev = port->afe->dev;
	int num_sd_lines;

	pcfg->i2s_cfg.i2s_cfg_minor_version = AFE_API_VERSION_I2S_CONFIG;
	pcfg->i2s_cfg.sample_rate = cfg->sample_rate;
	pcfg->i2s_cfg.bit_width = cfg->bit_width;
	pcfg->i2s_cfg.data_format = AFE_LINEAR_PCM_DATA;

	switch (cfg->fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) {
	case SND_SOC_DAIFMT_BP_FP:
		pcfg->i2s_cfg.ws_src = AFE_PORT_CONFIG_I2S_WS_SRC_INTERNAL;
		break;
	case SND_SOC_DAIFMT_BC_FC:
		/* CPU is slave */
		pcfg->i2s_cfg.ws_src = AFE_PORT_CONFIG_I2S_WS_SRC_EXTERNAL;
		break;
	default:
		break;
	}

	num_sd_lines = hweight_long(cfg->sd_line_mask);

	switch (num_sd_lines) {
	case 0:
		dev_err(dev, "no line is assigned\n");
		return -EINVAL;
	case 1:
		switch (cfg->sd_line_mask) {
		case AFE_PORT_I2S_SD0_MASK:
			pcfg->i2s_cfg.channel_mode = AFE_PORT_I2S_SD0;
			break;
		case AFE_PORT_I2S_SD1_MASK:
			pcfg->i2s_cfg.channel_mode = AFE_PORT_I2S_SD1;
			break;
		case AFE_PORT_I2S_SD2_MASK:
			pcfg->i2s_cfg.channel_mode = AFE_PORT_I2S_SD2;
			break;
		case AFE_PORT_I2S_SD3_MASK:
			pcfg->i2s_cfg.channel_mode = AFE_PORT_I2S_SD3;
			break;
		default:
			dev_err(dev, "Invalid SD lines\n");
			return -EINVAL;
		}
		break;
	case 2:
		switch (cfg->sd_line_mask) {
		case AFE_PORT_I2S_SD0_1_MASK:
			pcfg->i2s_cfg.channel_mode = AFE_PORT_I2S_QUAD01;
			break;
		case AFE_PORT_I2S_SD2_3_MASK:
			pcfg->i2s_cfg.channel_mode = AFE_PORT_I2S_QUAD23;
			break;
		default:
			dev_err(dev, "Invalid SD lines\n");
			return -EINVAL;
		}
		break;
	case 3:
		switch (cfg->sd_line_mask) {
		case AFE_PORT_I2S_SD0_1_2_MASK:
			pcfg->i2s_cfg.channel_mode = AFE_PORT_I2S_6CHS;
			break;
		default:
			dev_err(dev, "Invalid SD lines\n");
			return -EINVAL;
		}
		break;
	case 4:
		switch (cfg->sd_line_mask) {
		case AFE_PORT_I2S_SD0_1_2_3_MASK:
			pcfg->i2s_cfg.channel_mode = AFE_PORT_I2S_8CHS;

			break;
		default:
			dev_err(dev, "Invalid SD lines\n");
			return -EINVAL;
		}
		break;
	default:
		dev_err(dev, "Invalid SD lines\n");
		return -EINVAL;
	}

	switch (cfg->num_channels) {
	case 1:
	case 2:
		switch (pcfg->i2s_cfg.channel_mode) {
		case AFE_PORT_I2S_QUAD01:
		case AFE_PORT_I2S_6CHS:
		case AFE_PORT_I2S_8CHS:
			pcfg->i2s_cfg.channel_mode = AFE_PORT_I2S_SD0;
			break;
		case AFE_PORT_I2S_QUAD23:
				pcfg->i2s_cfg.channel_mode = AFE_PORT_I2S_SD2;
			break;
		}

		if (cfg->num_channels == 2)
			pcfg->i2s_cfg.mono_stereo = AFE_PORT_I2S_STEREO;
		else
			pcfg->i2s_cfg.mono_stereo = AFE_PORT_I2S_MONO;

		break;
	case 3:
	case 4:
		if (pcfg->i2s_cfg.channel_mode < AFE_PORT_I2S_QUAD01) {
			dev_err(dev, "Invalid Channel mode\n");
			return -EINVAL;
		}
		break;
	case 5:
	case 6:
		if (pcfg->i2s_cfg.channel_mode < AFE_PORT_I2S_6CHS) {
			dev_err(dev, "Invalid Channel mode\n");
			return -EINVAL;
		}
		break;
	case 7:
	case 8:
		if (pcfg->i2s_cfg.channel_mode < AFE_PORT_I2S_8CHS) {
			dev_err(dev, "Invalid Channel mode\n");
			return -EINVAL;
		}
		break;
	default:
		break;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(q6afe_i2s_port_prepare);

/**
 * q6afe_cdc_dma_port_prepare() - Prepare dma afe port.
 *
 * @port: Instance of afe port
 * @cfg: DMA configuration for the afe port
 *
 */
void q6afe_cdc_dma_port_prepare(struct q6afe_port *port,
				struct q6afe_cdc_dma_cfg *cfg)
{
	union afe_port_config *pcfg = &port->port_cfg;
	struct afe_param_id_cdc_dma_cfg *dma_cfg = &pcfg->dma_cfg;

	dma_cfg->cdc_dma_cfg_minor_version = AFE_API_VERSION_CODEC_DMA_CONFIG;
	dma_cfg->sample_rate = cfg->sample_rate;
	dma_cfg->bit_width = cfg->bit_width;
	dma_cfg->data_format = cfg->data_format;
	dma_cfg->num_channels = cfg->num_channels;
	if (!cfg->active_channels_mask)
		dma_cfg->active_channels_mask = (1 << cfg->num_channels) - 1;
	else
		dma_cfg->active_channels_mask = cfg->active_channels_mask;
}
EXPORT_SYMBOL_GPL(q6afe_cdc_dma_port_prepare);
/**
 * q6afe_set_shm_dev() - Set the device for memory that is shared with the ADSP
 *
 * @dev: child of the AFE service that has the stream ID of the ADSP
 */
void q6afe_set_shm_dev(struct device *dev)
{
	struct q6afe *afe = dev_get_drvdata(dev->parent);

	mutex_lock(&afe->shm_lock);
	afe->shm_dev = dev;
	mutex_unlock(&afe->shm_lock);
}
EXPORT_SYMBOL_GPL(q6afe_set_shm_dev);

static void q6afe_fill_hdr(struct apr_pkt *pkt, int size, int token, u32 opcode)
{
	pkt->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					   APR_HDR_LEN(APR_HDR_SIZE),
					   APR_PKT_VER);
	pkt->hdr.pkt_size = size;
	pkt->hdr.token = token;
	pkt->hdr.opcode = opcode;
}

static dma_addr_t q6afe_shm_addr(struct q6afe *afe)
{
	return afe->shm_dma | (AFE_SHM_SID << 32);
}

/* Copy data to the shared memory, which is mapped once and then kept */
static int q6afe_shm_write(struct q6afe *afe, const void *data, size_t size)
{
	struct afe_cmd_shared_mem_map_regions *cmd;
	struct apr_pkt *pkt;
	int ret, pkt_size = APR_HDR_SIZE + sizeof(*cmd);

	lockdep_assert_held(&afe->shm_lock);

	if (!afe->shm_dev)
		return -ENODEV;
	if (size > AFE_SHM_SIZE)
		return -E2BIG;

	if (!afe->shm) {
		afe->shm = dmam_alloc_coherent(afe->shm_dev, AFE_SHM_SIZE,
					       &afe->shm_dma, GFP_KERNEL);
		if (!afe->shm)
			return -ENOMEM;
	}

	if (!afe->shm_mapped) {
		void *p __free(kfree) = kzalloc(pkt_size, GFP_KERNEL);

		if (!p)
			return -ENOMEM;

		pkt = p;
		cmd = p + APR_HDR_SIZE;
		q6afe_fill_hdr(pkt, pkt_size, AFE_CLK_TOKEN, AFE_CMD_SHARED_MEM_MAP_REGIONS);
		cmd->mem_pool_id = ADSP_MEMORY_MAP_SHMEM8_4K_POOL;
		cmd->num_regions = 1;
		cmd->shm_addr_lsw = lower_32_bits(q6afe_shm_addr(afe));
		cmd->shm_addr_msw = upper_32_bits(q6afe_shm_addr(afe));
		cmd->mem_size_bytes = AFE_SHM_SIZE;

		ret = afe_apr_send_pkt(afe, pkt, NULL, AFE_CMDRSP_SHARED_MEM_MAP_REGIONS);
		if (ret)
			return ret;
		afe->shm_mapped = true;
	}

	memcpy(afe->shm, data, size);
	/* The ADSP must see the data before the command that refers to it */
	wmb();

	return 0;
}

static int q6afe_add_afe_topologies(struct q6afe *afe)
{
	struct afe_cmd_add_topologies *cmd;
	int ret, pkt_size = APR_HDR_SIZE + sizeof(*cmd);
	unsigned int generation;
	size_t size;

	void *p __free(kfree) = kzalloc(pkt_size, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	void *data __free(kvfree) = q6cal_get_cust_topologies(Q6CAL_AFE_CUST_TOPOLOGY,
							     &size, &generation);
	if (!data)
		return -ENOENT;
	if (generation == afe->afe_topologies)
		return 0;

	ret = q6afe_shm_write(afe, data, size);
	if (ret)
		return ret;

	cmd = p + APR_HDR_SIZE;
	q6afe_fill_hdr(p, pkt_size, AFE_CLK_TOKEN, AFE_CMD_ADD_TOPOLOGIES);
	cmd->payload_addr_lsw = lower_32_bits(q6afe_shm_addr(afe));
	cmd->payload_addr_msw = upper_32_bits(q6afe_shm_addr(afe));
	cmd->mem_map_handle = afe->shm_handle;
	cmd->payload_size = size;

	ret = afe_apr_send_pkt(afe, p, NULL, AFE_CMD_ADD_TOPOLOGIES);
	if (!ret)
		afe->afe_topologies = generation;

	return ret;
}

static int q6afe_add_core_topologies(struct q6afe *afe)
{
	unsigned int generation;
	size_t size;
	int ret;

	void *data __free(kvfree) = q6cal_get_cust_topologies(Q6CAL_CORE_CUST_TOPOLOGY,
							     &size, &generation);
	if (!data)
		return -ENOENT;
	if (generation == afe->core_topologies)
		return 0;

	ret = q6afe_shm_write(afe, data, size);
	if (ret)
		return ret;

	ret = q6core_register_topologies(q6afe_shm_addr(afe), AFE_SHM_SIZE, size);
	if (!ret)
		afe->core_topologies = generation;

	return ret;
}

/**
 * q6afe_load_core_topologies() - Load the core topologies of the vendor HAL
 *
 * Loading them removes all others, so everything that needs them has to do it
 * here. Nothing is sent if the ADSP has them already.
 *
 * Return: Zero, -ENOENT if the HAL has set none, or another error.
 */
int q6afe_load_core_topologies(void)
{
	int ret = -ENODEV;

	mutex_lock(&q6afe_tfa_lock);
	if (q6afe_tfa) {
		mutex_lock(&q6afe_tfa->shm_lock);
		ret = q6afe_add_core_topologies(q6afe_tfa);
		mutex_unlock(&q6afe_tfa->shm_lock);
	}
	mutex_unlock(&q6afe_tfa_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6afe_load_core_topologies);

/* The HAL has them for the AFE service, for the core service or for both */
static int q6afe_add_topologies(struct q6afe *afe)
{
	int core = q6afe_add_core_topologies(afe);
	int ret = q6afe_add_afe_topologies(afe);

	dev_dbg(afe->dev, "topologies: core %d, afe %d\n", core, ret);

	return core ? ret : 0;
}

/* The parameters of all modules, with their headers */
static int q6afe_port_send_cal(struct q6afe_port *port, int path, int acdb_id)
{
	struct afe_port_cmd_set_param_v3 *cmd;
	int ret, pkt_size = APR_HDR_SIZE + sizeof(*cmd);
	struct q6afe *afe = port->afe;
	size_t size;

	void *p __free(kfree) = kzalloc(pkt_size, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	void *data __free(kvfree) = q6cal_get_afe_common(path, acdb_id, &size);
	if (!data)
		return -ENOENT;

	ret = q6afe_shm_write(afe, data, size);
	if (ret)
		return ret;

	cmd = p + APR_HDR_SIZE;
	q6afe_fill_hdr(p, pkt_size, port->token, AFE_PORT_CMD_SET_PARAM_V3);
	cmd->port_id = port->id;
	cmd->payload_address_lsw = lower_32_bits(q6afe_shm_addr(afe));
	cmd->payload_address_msw = upper_32_bits(q6afe_shm_addr(afe));
	cmd->mem_map_handle = afe->shm_handle;
	cmd->payload_size = size;

	return afe_apr_send_pkt(afe, p, port, AFE_PORT_CMD_SET_PARAM_V3);
}

static int q6afe_port_drop_topology(struct q6afe_port *port)
{
	return q6afe_port_set_param_v3(port, NULL, AFE_PARAM_ID_DEREGISTER_TOPOLOGY,
				       AFE_MODULE_AUDIO_DEV_INTERFACE, 0, 0);
}

/* Off until it has been tested, takes effect with the next playback */
static bool tfa_protection;
module_param(tfa_protection, bool, 0644);
MODULE_PARM_DESC(tfa_protection, "Load the speaker protection of the TFA9874 in the ADSP");

/*
 * Load the speaker protection if the HAL has selected it. All other topologies
 * are ignored. The sound also works without, so errors do not stop the port.
 */
static void q6afe_port_load_tfa(struct q6afe_port *port)
{
	struct afe_param_id_set_topology_cfg cfg = {
		.minor_version = AFE_API_VERSION_TOPOLOGY,
	};
	struct q6afe *afe = port->afe;
	struct q6cal_topology top;
	const char *step;
	int ret, path;
	u32 topology;

	port->tfa_active = false;
	if (!READ_ONCE(tfa_protection))
		return;

	switch (port->id) {
	case AFE_PORT_ID_TERTIARY_MI2S_RX:
		path = Q6CAL_PATH_RX;
		topology = AFE_TOPOLOGY_ID_TFADSP_RX;
		break;
	case AFE_PORT_ID_TERTIARY_MI2S_TX:
		path = Q6CAL_PATH_TX;
		topology = AFE_TOPOLOGY_ID_TFADSP_TX;
		break;
	default:
		return;
	}

	ret = q6cal_get_afe_topology(path, &top);
	if (ret || top.topology != topology) {
		dev_warn(afe->dev, "port %#x: no speaker protection, topology %#x\n",
			 port->id, ret ? 0 : top.topology);
		return;
	}

	mutex_lock(&afe->shm_lock);
	step = "definitions";
	ret = q6afe_add_topologies(afe);
	if (ret)
		goto unlock;

	if (afe->ainfo.api_version >= 9)
		q6afe_port_drop_topology(port);

	step = "topology";
	cfg.topology_id = topology;
	ret = q6afe_port_set_param_v3(port, &cfg, AFE_PARAM_ID_SET_TOPOLOGY,
				      AFE_MODULE_AUDIO_DEV_INTERFACE, 0, sizeof(cfg));
	if (ret)
		goto unlock;

	step = "parameters";
	ret = q6afe_port_send_cal(port, path, top.acdb_id);
	/* Do not run the algorithm with unknown parameters */
	if (ret)
		q6afe_port_drop_topology(port);
unlock:
	mutex_unlock(&afe->shm_lock);

	port->tfa_active = !ret;
	if (ret)
		dev_err(afe->dev, "port %#x: no speaker protection, %s failed: %d\n",
			port->id, step, ret);
	else
		dev_info(afe->dev, "port %#x: speaker protection loaded\n", port->id);
}

/**
 * q6afe_tfa_send_config() - Send a message to the speaker protection
 *
 * @data: message, like the calibrated impedance of the speakers
 * @size: size of the message
 *
 * Return: Zero on success, -ENODEV if the protection is not loaded.
 */
int q6afe_tfa_send_config(const void *data, size_t size)
{
	u8 cfg[AFE_TFADSP_CFG_SIZE] = {};
	struct q6afe_port *port;
	int ret = -ENODEV;

	if (size > sizeof(cfg))
		return -EINVAL;
	memcpy(cfg, data, size);

	mutex_lock(&q6afe_tfa_lock);
	if (!q6afe_tfa)
		goto unlock;

	port = q6afe_find_port(q6afe_tfa, TERTIARY_MI2S_RX);
	if (!port)
		goto unlock;

	if (port->tfa_active)
		ret = q6afe_port_set_param_v3(port, cfg, AFE_PARAM_ID_TFADSP_RX_CFG,
					      AFE_MODULE_ID_TFADSP_RX, 0, sizeof(cfg));
	kref_put(&port->refcount, q6afe_port_free);
unlock:
	mutex_unlock(&q6afe_tfa_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6afe_tfa_send_config);

/**
 * q6afe_port_start() - Start a afe port
 *
 * @port: Instance of port to start
 *
 * Return: Will be an negative on packet size on success.
 */
int q6afe_port_start(struct q6afe_port *port)
{
	struct afe_port_cmd_device_start *start;
	struct q6afe *afe = port->afe;
	int port_id = port->id;
	int ret, param_id = port->cfg_type;
	struct apr_pkt *pkt;
	int pkt_size;
	void *p;

	if (param_id == AFE_PARAM_ID_SLIMBUS_CONFIG &&
	    (port->a2dp_enc_cfg.format != Q6AFE_MEDIA_FMT_NONE ||
	     port->a2dp_dec_cfg.format != Q6AFE_MEDIA_FMT_NONE))
		port->port_cfg.slim_cfg.data_format =
			AFE_SB_DATA_FORMAT_GENERIC_COMPRESSED;

	q6afe_port_load_tfa(port);

	ret  = q6afe_port_set_param_v2(port, &port->port_cfg, param_id,
				       AFE_MODULE_AUDIO_DEV_INTERFACE,
				       sizeof(port->port_cfg));
	if (ret) {
		dev_err(afe->dev, "AFE enable for port 0x%x failed %d\n",
			port_id, ret);
		return ret;
	}

	if (param_id == AFE_PARAM_ID_SLIMBUS_CONFIG) {
		if (port->a2dp_enc_cfg.format != Q6AFE_MEDIA_FMT_NONE) {
			ret = q6afe_load_avcs_modules(port, true,
						      port->a2dp_enc_cfg.format);
			if (ret)
				return ret;

			ret = q6afe_send_enc_config(port);
			if (ret) {
				q6afe_unload_avcs_modules(port);
				return ret;
			}
		} else if (port->a2dp_dec_cfg.format != Q6AFE_MEDIA_FMT_NONE) {
			ret = q6afe_load_avcs_modules(port, false,
						      port->a2dp_dec_cfg.format);
			if (ret)
				return ret;

			ret = q6afe_send_dec_config(port);
			if (ret) {
				q6afe_unload_avcs_modules(port);
				return ret;
			}
		}
	}

	if (port->scfg) {
		ret  = q6afe_port_set_param_v2(port, port->scfg,
					AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG,
					AFE_MODULE_TDM, sizeof(*port->scfg));
		if (ret) {
			dev_err(afe->dev, "AFE enable for port 0x%x failed %d\n",
			port_id, ret);
			q6afe_unload_avcs_modules(port);
			return ret;
		}
	}

	pkt_size = APR_HDR_SIZE + sizeof(*start);
	p = kzalloc(pkt_size, GFP_KERNEL);
	if (!p) {
		q6afe_unload_avcs_modules(port);
		return -ENOMEM;
	}

	pkt = p;
	start = p + APR_HDR_SIZE;

	pkt->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					    APR_HDR_LEN(APR_HDR_SIZE),
					    APR_PKT_VER);
	pkt->hdr.pkt_size = pkt_size;
	pkt->hdr.src_port = 0;
	pkt->hdr.dest_port = 0;
	pkt->hdr.token = port->token;
	pkt->hdr.opcode = AFE_PORT_CMD_DEVICE_START;

	start->port_id = port_id;

	ret = afe_apr_send_pkt(afe, pkt, port, AFE_PORT_CMD_DEVICE_START);
	if (ret) {
		dev_err(afe->dev, "AFE enable for port 0x%x failed %d\n",
			port_id, ret);
		q6afe_unload_avcs_modules(port);
	}

	kfree(pkt);
	return ret;
}
EXPORT_SYMBOL_GPL(q6afe_port_start);

/**
 * q6afe_port_get_from_id() - Get port instance from a port id
 *
 * @dev: Pointer to afe child device.
 * @id: port id
 *
 * Return: Will be an error pointer on error or a valid afe port
 * on success.
 */
struct q6afe_port *q6afe_port_get_from_id(struct device *dev, int id)
{
	int port_id;
	struct q6afe *afe = dev_get_drvdata(dev->parent);
	struct q6afe_port *port;
	unsigned long flags;
	int cfg_type;

	if (id < 0 || id >= AFE_PORT_MAX) {
		dev_err(dev, "AFE port token[%d] invalid!\n", id);
		return ERR_PTR(-EINVAL);
	}

	/* if port is multiple times bind/unbind before callback finishes */
	port = q6afe_find_port(afe, id);
	if (port) {
		dev_err(dev, "AFE Port already open\n");
		return port;
	}

	port_id = port_maps[id].port_id;

	switch (port_id) {
	case AFE_PORT_ID_MULTICHAN_HDMI_RX:
	case AFE_PORT_ID_HDMI_OVER_DP_RX:
		cfg_type = AFE_PARAM_ID_HDMI_CONFIG;
		break;
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_0_TX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_1_TX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_2_TX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_3_TX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_4_TX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_5_TX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_6_TX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_7_TX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_0_RX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_1_RX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_2_RX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_3_RX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_4_RX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_5_RX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_6_RX:
	case AFE_PORT_ID_SLIMBUS_MULTI_CHAN_7_RX:
		cfg_type = AFE_PARAM_ID_SLIMBUS_CONFIG;
		break;

	case AFE_PORT_ID_PRIMARY_MI2S_RX:
	case AFE_PORT_ID_PRIMARY_MI2S_TX:
	case AFE_PORT_ID_SECONDARY_MI2S_RX:
	case AFE_PORT_ID_SECONDARY_MI2S_TX:
	case AFE_PORT_ID_TERTIARY_MI2S_RX:
	case AFE_PORT_ID_TERTIARY_MI2S_TX:
	case AFE_PORT_ID_QUATERNARY_MI2S_RX:
	case AFE_PORT_ID_QUATERNARY_MI2S_TX:
	case AFE_PORT_ID_QUINARY_MI2S_RX:
	case AFE_PORT_ID_QUINARY_MI2S_TX:
		cfg_type = AFE_PARAM_ID_I2S_CONFIG;
		break;
	case AFE_PORT_ID_PRIMARY_TDM_RX ... AFE_PORT_ID_QUINARY_TDM_TX_7:
		cfg_type = AFE_PARAM_ID_TDM_CONFIG;
		break;
	case AFE_PORT_ID_WSA_CODEC_DMA_RX_0 ... AFE_PORT_ID_RX_CODEC_DMA_RX_7:
		cfg_type = AFE_PARAM_ID_CODEC_DMA_CONFIG;
		break;
	case AFE_PORT_ID_USB_RX:
	case AFE_PORT_ID_USB_TX:
		cfg_type = AFE_PARAM_ID_USB_AUDIO_CONFIG;
		break;
	default:
		dev_err(dev, "Invalid port id 0x%x\n", port_id);
		return ERR_PTR(-EINVAL);
	}

	port = kzalloc(sizeof(*port), GFP_KERNEL);
	if (!port)
		return ERR_PTR(-ENOMEM);

	init_waitqueue_head(&port->wait);

	port->token = id;
	port->id = port_id;
	port->afe = afe;
	port->cfg_type = cfg_type;
	kref_init(&port->refcount);

	spin_lock_irqsave(&afe->port_list_lock, flags);
	list_add_tail(&port->node, &afe->port_list);
	spin_unlock_irqrestore(&afe->port_list_lock, flags);

	return port;

}
EXPORT_SYMBOL_GPL(q6afe_port_get_from_id);

/**
 * q6afe_port_put() - Release port reference
 *
 * @port: Instance of port to put
 */
void q6afe_port_put(struct q6afe_port *port)
{
	kref_put(&port->refcount, q6afe_port_free);
}
EXPORT_SYMBOL_GPL(q6afe_port_put);

int q6afe_unvote_lpass_core_hw(struct device *dev, uint32_t hw_block_id,
			       uint32_t client_handle)
{
	struct q6afe *afe = dev_get_drvdata(dev->parent);
	struct afe_cmd_remote_lpass_core_hw_devote_request *vote_cfg;
	struct apr_pkt *pkt;
	int ret = 0;
	int pkt_size;
	void *p;

	pkt_size = APR_HDR_SIZE + sizeof(*vote_cfg);
	p = kzalloc(pkt_size, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	pkt = p;
	vote_cfg = p + APR_HDR_SIZE;

	pkt->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					   APR_HDR_LEN(APR_HDR_SIZE),
					   APR_PKT_VER);
	pkt->hdr.pkt_size = pkt_size;
	pkt->hdr.src_port = 0;
	pkt->hdr.dest_port = 0;
	pkt->hdr.token = hw_block_id;
	pkt->hdr.opcode = AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST;
	vote_cfg->hw_block_id = hw_block_id;
	vote_cfg->client_handle = client_handle;

	ret = apr_send_pkt(afe->apr, pkt);
	if (ret < 0)
		dev_err(afe->dev, "AFE failed to unvote (%d)\n", hw_block_id);

	kfree(pkt);
	return ret;
}
EXPORT_SYMBOL(q6afe_unvote_lpass_core_hw);

int q6afe_vote_lpass_core_hw(struct device *dev, uint32_t hw_block_id,
			     const char *client_name, uint32_t *client_handle)
{
	struct q6afe *afe = dev_get_drvdata(dev->parent);
	struct afe_cmd_remote_lpass_core_hw_vote_request *vote_cfg;
	struct apr_pkt *pkt;
	int ret = 0;
	int pkt_size;
	void *p;

	if (!client_handle || !client_name ||
	    hw_block_id >= ARRAY_SIZE(afe->vote_handle))
		return -EINVAL;
	if (!q6core_is_adsp_ready())
		return -EPROBE_DEFER;
	*client_handle = 0;

	pkt_size = APR_HDR_SIZE + sizeof(*vote_cfg);
	p = kzalloc(pkt_size, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	pkt = p;
	vote_cfg = p + APR_HDR_SIZE;

	pkt->hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
					   APR_HDR_LEN(APR_HDR_SIZE),
					   APR_PKT_VER);
	pkt->hdr.pkt_size = pkt_size;
	pkt->hdr.src_port = 0;
	pkt->hdr.dest_port = 0;
	pkt->hdr.token = hw_block_id;
	pkt->hdr.opcode = AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST;
	vote_cfg->hw_block_id = hw_block_id;
	strscpy(vote_cfg->client_name, client_name,
			sizeof(vote_cfg->client_name));

	mutex_lock(&afe->vote_lock);
	for (int tries = 0; tries < 3; tries++) {
		afe->vote_handle[hw_block_id] = 0;
		ret = afe_apr_send_pkt(afe, pkt, NULL,
				       AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST);
		if (!ret) {
			afe->vote_ready = true;
			*client_handle = afe->vote_handle[hw_block_id];
			break;
		}
		if (afe->vote_ready)
			break;
		msleep(50);
	}
	if (ret) {
		dev_err(afe->dev, "AFE failed to vote (%d), ret=%d\n",
			hw_block_id, ret);
		if (!afe->vote_ready)
			ret = -EPROBE_DEFER;
	}
	mutex_unlock(&afe->vote_lock);

	kfree(pkt);
	return ret;
}
EXPORT_SYMBOL(q6afe_vote_lpass_core_hw);

static void q6afe_tfa_release(void *data)
{
	mutex_lock(&q6afe_tfa_lock);
	if (q6afe_tfa == data)
		q6afe_tfa = NULL;
	mutex_unlock(&q6afe_tfa_lock);
}

static int q6afe_probe(struct apr_device *adev)
{
	struct q6afe *afe;
	struct device *dev = &adev->dev;
	int ret;

	afe = devm_kzalloc(dev, sizeof(*afe), GFP_KERNEL);
	if (!afe)
		return -ENOMEM;

	q6core_get_svc_api_info(adev->svc_id, &afe->ainfo);
	afe->apr = adev;
	mutex_init(&afe->lock);
	mutex_init(&afe->vote_lock);
	mutex_init(&afe->shm_lock);
	init_waitqueue_head(&afe->wait);
	afe->dev = dev;
	INIT_LIST_HEAD(&afe->port_list);
	spin_lock_init(&afe->port_list_lock);

	dev_set_drvdata(dev, afe);

	mutex_lock(&q6afe_tfa_lock);
	q6afe_tfa = afe;
	mutex_unlock(&q6afe_tfa_lock);
	ret = devm_add_action_or_reset(dev, q6afe_tfa_release, afe);
	if (ret)
		return ret;

	return devm_of_platform_populate(dev);
}

#ifdef CONFIG_OF
static const struct of_device_id q6afe_device_id[]  = {
	{ .compatible = "qcom,q6afe" },
	{},
};
MODULE_DEVICE_TABLE(of, q6afe_device_id);
#endif

static struct apr_driver qcom_q6afe_driver = {
	.probe = q6afe_probe,
	.callback = q6afe_callback,
	.driver = {
		.name = "qcom-q6afe",
		.of_match_table = of_match_ptr(q6afe_device_id),

	},
};

module_apr_driver(qcom_q6afe_driver);
MODULE_DESCRIPTION("Q6 Audio Front End");
MODULE_LICENSE("GPL v2");
