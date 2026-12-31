/* SPDX-License-Identifier: GPL-2.0 */

#ifndef __Q6AFE_H__
#define __Q6AFE_H__
#include "../common.h"

#define AFE_PORT_MAX		(LPASS_MAX_PORT)

#define MSM_AFE_PORT_TYPE_RX 0
#define MSM_AFE_PORT_TYPE_TX 1
#define AFE_MAX_PORTS AFE_PORT_MAX

#define Q6AFE_MAX_MI2S_LINES	4

#define AFE_MAX_CHAN_COUNT	8
#define AFE_PORT_MAX_AUDIO_CHAN_CNT	0x8

#define Q6AFE_LPASS_CLK_SRC_INTERNAL 1
#define Q6AFE_LPASS_CLK_ROOT_DEFAULT 0

#define LPAIF_DIG_CLK	1
#define LPAIF_BIT_CLK	2
#define LPAIF_OSR_CLK	3

/* Clock ID for Primary I2S IBIT */
#define Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT                          0x100
/* Clock ID for Primary I2S EBIT */
#define Q6AFE_LPASS_CLK_ID_PRI_MI2S_EBIT                          0x101
/* Clock ID for Secondary I2S IBIT */
#define Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT                          0x102
/* Clock ID for Secondary I2S EBIT */
#define Q6AFE_LPASS_CLK_ID_SEC_MI2S_EBIT                          0x103
/* Clock ID for Tertiary I2S IBIT */
#define Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT                          0x104
/* Clock ID for Tertiary I2S EBIT */
#define Q6AFE_LPASS_CLK_ID_TER_MI2S_EBIT                          0x105
/* Clock ID for Quartnery I2S IBIT */
#define Q6AFE_LPASS_CLK_ID_QUAD_MI2S_IBIT                         0x106
/* Clock ID for Quartnery I2S EBIT */
#define Q6AFE_LPASS_CLK_ID_QUAD_MI2S_EBIT                         0x107
/* Clock ID for Speaker I2S IBIT */
#define Q6AFE_LPASS_CLK_ID_SPEAKER_I2S_IBIT                       0x108
/* Clock ID for Speaker I2S EBIT */
#define Q6AFE_LPASS_CLK_ID_SPEAKER_I2S_EBIT                       0x109
/* Clock ID for Speaker I2S OSR */
#define Q6AFE_LPASS_CLK_ID_SPEAKER_I2S_OSR                        0x10A

/* Clock ID for QUINARY  I2S IBIT */
#define Q6AFE_LPASS_CLK_ID_QUI_MI2S_IBIT			0x10B
/* Clock ID for QUINARY  I2S EBIT */
#define Q6AFE_LPASS_CLK_ID_QUI_MI2S_EBIT			0x10C
/* Clock ID for SENARY  I2S IBIT */
#define Q6AFE_LPASS_CLK_ID_SEN_MI2S_IBIT			0x10D
/* Clock ID for SENARY  I2S EBIT */
#define Q6AFE_LPASS_CLK_ID_SEN_MI2S_EBIT			0x10E
/* Clock ID for INT0 I2S IBIT  */
#define Q6AFE_LPASS_CLK_ID_INT0_MI2S_IBIT                       0x10F
/* Clock ID for INT1 I2S IBIT  */
#define Q6AFE_LPASS_CLK_ID_INT1_MI2S_IBIT                       0x110
/* Clock ID for INT2 I2S IBIT  */
#define Q6AFE_LPASS_CLK_ID_INT2_MI2S_IBIT                       0x111
/* Clock ID for INT3 I2S IBIT  */
#define Q6AFE_LPASS_CLK_ID_INT3_MI2S_IBIT                       0x112
/* Clock ID for INT4 I2S IBIT  */
#define Q6AFE_LPASS_CLK_ID_INT4_MI2S_IBIT                       0x113
/* Clock ID for INT5 I2S IBIT  */
#define Q6AFE_LPASS_CLK_ID_INT5_MI2S_IBIT                       0x114
/* Clock ID for INT6 I2S IBIT  */
#define Q6AFE_LPASS_CLK_ID_INT6_MI2S_IBIT                       0x115

/* Clock ID for QUINARY MI2S OSR CLK  */
#define Q6AFE_LPASS_CLK_ID_QUI_MI2S_OSR                         0x116

/* Clock ID for Primary PCM IBIT */
#define Q6AFE_LPASS_CLK_ID_PRI_PCM_IBIT                           0x200
/* Clock ID for Primary PCM EBIT */
#define Q6AFE_LPASS_CLK_ID_PRI_PCM_EBIT                           0x201
/* Clock ID for Secondary PCM IBIT */
#define Q6AFE_LPASS_CLK_ID_SEC_PCM_IBIT                           0x202
/* Clock ID for Secondary PCM EBIT */
#define Q6AFE_LPASS_CLK_ID_SEC_PCM_EBIT                           0x203
/* Clock ID for Tertiary PCM IBIT */
#define Q6AFE_LPASS_CLK_ID_TER_PCM_IBIT                           0x204
/* Clock ID for Tertiary PCM EBIT */
#define Q6AFE_LPASS_CLK_ID_TER_PCM_EBIT                           0x205
/* Clock ID for Quartery PCM IBIT */
#define Q6AFE_LPASS_CLK_ID_QUAD_PCM_IBIT                          0x206
/* Clock ID for Quartery PCM EBIT */
#define Q6AFE_LPASS_CLK_ID_QUAD_PCM_EBIT                          0x207
/* Clock ID for Quinary PCM IBIT */
#define Q6AFE_LPASS_CLK_ID_QUIN_PCM_IBIT                          0x208
/* Clock ID for Quinary PCM EBIT */
#define Q6AFE_LPASS_CLK_ID_QUIN_PCM_EBIT                          0x209
/* Clock ID for QUINARY PCM OSR  */
#define Q6AFE_LPASS_CLK_ID_QUI_PCM_OSR                            0x20A

/** Clock ID for Primary TDM IBIT */
#define Q6AFE_LPASS_CLK_ID_PRI_TDM_IBIT                           0x200
/** Clock ID for Primary TDM EBIT */
#define Q6AFE_LPASS_CLK_ID_PRI_TDM_EBIT                           0x201
/** Clock ID for Secondary TDM IBIT */
#define Q6AFE_LPASS_CLK_ID_SEC_TDM_IBIT                           0x202
/** Clock ID for Secondary TDM EBIT */
#define Q6AFE_LPASS_CLK_ID_SEC_TDM_EBIT                           0x203
/** Clock ID for Tertiary TDM IBIT */
#define Q6AFE_LPASS_CLK_ID_TER_TDM_IBIT                           0x204
/** Clock ID for Tertiary TDM EBIT */
#define Q6AFE_LPASS_CLK_ID_TER_TDM_EBIT                           0x205
/** Clock ID for Quartery TDM IBIT */
#define Q6AFE_LPASS_CLK_ID_QUAD_TDM_IBIT                          0x206
/** Clock ID for Quartery TDM EBIT */
#define Q6AFE_LPASS_CLK_ID_QUAD_TDM_EBIT                          0x207
/** Clock ID for Quinary TDM IBIT */
#define Q6AFE_LPASS_CLK_ID_QUIN_TDM_IBIT                          0x208
/** Clock ID for Quinary TDM EBIT */
#define Q6AFE_LPASS_CLK_ID_QUIN_TDM_EBIT                          0x209
/** Clock ID for Quinary TDM OSR */
#define Q6AFE_LPASS_CLK_ID_QUIN_TDM_OSR                           0x20A

/* Clock ID for MCLK1 */
#define Q6AFE_LPASS_CLK_ID_MCLK_1                                 0x300
/* Clock ID for MCLK2 */
#define Q6AFE_LPASS_CLK_ID_MCLK_2                                 0x301
/* Clock ID for MCLK3 */
#define Q6AFE_LPASS_CLK_ID_MCLK_3                                 0x302
/* Clock ID for MCLK4 */
#define Q6AFE_LPASS_CLK_ID_MCLK_4                                 0x304
/* Clock ID for Internal Digital Codec Core */
#define Q6AFE_LPASS_CLK_ID_INTERNAL_DIGITAL_CODEC_CORE            0x303
/* Clock ID for INT MCLK0 */
#define Q6AFE_LPASS_CLK_ID_INT_MCLK_0                             0x305
/* Clock ID for INT MCLK1 */
#define Q6AFE_LPASS_CLK_ID_INT_MCLK_1                             0x306

#define Q6AFE_LPASS_CLK_ID_WSA_CORE_MCLK			0x309
#define Q6AFE_LPASS_CLK_ID_WSA_CORE_NPL_MCLK			0x30a
#define Q6AFE_LPASS_CLK_ID_TX_CORE_MCLK				0x30c
#define Q6AFE_LPASS_CLK_ID_TX_CORE_NPL_MCLK			0x30d
#define Q6AFE_LPASS_CLK_ID_RX_CORE_MCLK				0x30e
#define Q6AFE_LPASS_CLK_ID_RX_CORE_NPL_MCLK			0x30f
#define Q6AFE_LPASS_CLK_ID_VA_CORE_MCLK				0x30b
#define Q6AFE_LPASS_CLK_ID_VA_CORE_2X_MCLK			0x310

#define Q6AFE_LPASS_CORE_AVTIMER_BLOCK			0x2
#define Q6AFE_LPASS_CORE_HW_MACRO_BLOCK			0x3
#define Q6AFE_LPASS_CORE_HW_DCODEC_BLOCK		0x4

/* Clock attribute for invalid use (reserved for internal usage) */
#define Q6AFE_LPASS_CLK_ATTRIBUTE_INVALID		0x0
/* Clock attribute for no couple case */
#define Q6AFE_LPASS_CLK_ATTRIBUTE_COUPLE_NO		0x1
/* Clock attribute for dividend couple case */
#define Q6AFE_LPASS_CLK_ATTRIBUTE_COUPLE_DIVIDEND	0x2
/* Clock attribute for divisor couple case */
#define Q6AFE_LPASS_CLK_ATTRIBUTE_COUPLE_DIVISOR	0x3
/* Clock attribute for invert and no couple case */
#define Q6AFE_LPASS_CLK_ATTRIBUTE_INVERT_COUPLE_NO	0x4

#define Q6AFE_CMAP_INVALID		0xFFFF

struct q6afe_hdmi_cfg {
	u16                  datatype;
	u16                  channel_allocation;
	u32                  sample_rate;
	u16                  bit_width;
};

struct q6afe_slim_cfg {
	u32	sample_rate;
	u16	bit_width;
	u16	data_format;
	u16	num_channels;
	u8	ch_mapping[AFE_MAX_CHAN_COUNT];
};

struct q6afe_i2s_cfg {
	u32	sample_rate;
	u16	bit_width;
	u16	data_format;
	u16	num_channels;
	u32	sd_line_mask;
	int fmt;
};

struct q6afe_tdm_cfg {
	u16	num_channels;
	u32	sample_rate;
	u16	bit_width;
	u16	data_format;
	u16	sync_mode;
	u16	sync_src;
	u16	nslots_per_frame;
	u16	slot_width;
	u16	slot_mask;
	u32	data_align_type;
	u16	ch_mapping[AFE_MAX_CHAN_COUNT];
};

struct q6afe_cdc_dma_cfg {
	u16	sample_rate;
	u16	bit_width;
	u16	data_format;
	u16	num_channels;
	u16	active_channels_mask;
};

/**
 * struct q6afe_usb_cfg
 * @cfg_minor_version: Minor version used for tracking USB audio device
 * configuration.
 * Supported values:
 *     AFE_API_MINOR_VERSION_USB_AUDIO_CONFIG
 * @sample_rate: Sampling rate of the port
 *    Supported values:
 *      AFE_PORT_SAMPLE_RATE_8K
 *      AFE_PORT_SAMPLE_RATE_11025
 *      AFE_PORT_SAMPLE_RATE_12K
 *      AFE_PORT_SAMPLE_RATE_16K
 *      AFE_PORT_SAMPLE_RATE_22050
 *      AFE_PORT_SAMPLE_RATE_24K
 *      AFE_PORT_SAMPLE_RATE_32K
 *      AFE_PORT_SAMPLE_RATE_44P1K
 *      AFE_PORT_SAMPLE_RATE_48K
 *      AFE_PORT_SAMPLE_RATE_96K
 *      AFE_PORT_SAMPLE_RATE_192K
 * @bit_width: Bit width of the sample.
 *    Supported values: 16, 24
 * @num_channels: Number of channels
 *    Supported values: 1, 2
 **/
struct q6afe_usb_cfg {
	u32	cfg_minor_version;
	u32     sample_rate;
	u16	bit_width;
	u16	num_channels;
	u16	endian;
	u32	service_interval;
};

struct q6afe_port_config {
	struct q6afe_hdmi_cfg hdmi;
	struct q6afe_slim_cfg slim;
	struct q6afe_i2s_cfg i2s_cfg;
	struct q6afe_tdm_cfg tdm;
	struct q6afe_cdc_dma_cfg dma_cfg;
	struct q6afe_usb_cfg usb_audio;
};

#define Q6AFE_MEDIA_FMT_NONE		0x0
#define Q6AFE_MEDIA_FMT_MP3		0x00010BE9
#define Q6AFE_MEDIA_FMT_SBC		0x00010BF2
#define Q6AFE_MEDIA_FMT_AAC_V2		0x00010DA6
#define Q6AFE_MEDIA_FMT_APTX		0x000131FF
#define Q6AFE_MEDIA_FMT_APTX_HD		0x00013200
#define Q6AFE_MEDIA_FMT_APTX_ADAPTIVE	0x00013204
#define Q6AFE_MEDIA_FMT_APTX_AD_SPEECH	0x00013208
#define Q6AFE_MEDIA_FMT_CELT		0x00013221
#define Q6AFE_MEDIA_FMT_LDAC		0x00013224
#define Q6AFE_CODEC_TYPE_LDAC		0x23000000

#define Q6AFE_MAX_ABR_LEVELS		5

struct q6afe_bit_rate_level_map {
	u32 link_quality_level;
	u32 bitrate;
} __packed;

struct q6afe_quality_level_to_bitrate_info {
	u32 num_levels;
	struct q6afe_bit_rate_level_map bit_rate_level_map[Q6AFE_MAX_ABR_LEVELS];
} __packed;

struct q6afe_imc_dec_enc_info {
	u32 direction;
	u32 enable;
	u32 purpose;
	u32 comm_instance;
} __packed;

struct q6afe_abr_dec_cfg {
	struct q6afe_imc_dec_enc_info imc_info;
	bool is_abr_enabled;
} __packed;

struct q6afe_abr_enc_cfg {
	struct q6afe_quality_level_to_bitrate_info mapping_info;
	struct q6afe_imc_dec_enc_info imc_info;
	bool is_abr_enabled;
} __packed;

struct q6afe_sbc_enc_cfg {
	u32 num_subbands;
	u32 blk_len;
	u32 channel_mode;
	u32 alloc_method;
	u32 bit_rate;
	u32 sample_rate;
};

struct q6afe_aac_enc_cfg_v2 {
	u32 bit_rate;
	u32 enc_mode;
	u16 aac_fmt_flag;
	u16 channel_cfg;
	u32 sample_rate;
} __packed;

struct q6afe_aac_frame_size_control {
	u32 ctl_type;
	u32 ctl_value;
} __packed;

struct q6afe_aac_enc_cfg {
	struct q6afe_aac_enc_cfg_v2 aac_cfg;
	struct q6afe_aac_frame_size_control frame_ctl;
	struct q6afe_aac_frame_size_control frame_ctl_v2;
} __packed;

struct q6afe_custom_enc_cfg {
	u32 sample_rate;
	u16 num_channels;
	u16 reserved;
	u8 channel_mapping[8];
	u32 custom_size;
} __packed;

struct q6afe_aptx_ad_speech_mode_cfg {
	u32 speech_mode;
	u32 swapping;
} __packed;

struct q6afe_aptx_v2_enc_cfg_ext {
	u32 sync_mode;
} __packed;

struct q6afe_aptx_enc_cfg {
	struct q6afe_custom_enc_cfg custom_cfg;
	struct q6afe_aptx_v2_enc_cfg_ext aptx_v2_cfg;
} __packed;

struct q6afe_aptx_adaptive_enc_init {
	u32 sampling_freq;
	u32 mtu;
	u32 channel_mode;
	u32 min_sink_modeA;
	u32 max_sink_modeA;
	u32 min_sink_modeB;
	u32 max_sink_modeB;
	u32 min_sink_modeC;
	u32 max_sink_modeC;
	u32 mode;
	u32 input_mode;
	u32 fade_duration;
	u8 sink_cap[11];
} __packed;

struct q6afe_aptx_ad_enc_cfg {
	struct q6afe_custom_enc_cfg custom_cfg;
	struct q6afe_aptx_adaptive_enc_init aptx_ad_cfg;
	struct q6afe_abr_enc_cfg abr_cfg;
} __packed;

struct q6afe_aptx_ad_speech_enc_cfg {
	struct q6afe_custom_enc_cfg custom_cfg;
	struct q6afe_imc_dec_enc_info imc_info;
	struct q6afe_aptx_ad_speech_mode_cfg speech_mode;
} __packed;

struct q6afe_celt_specific_enc_cfg {
	u32 bit_rate;
	u16 frame_size;
	u16 complexity;
	u16 prediction_mode;
	u16 vbr_flag;
} __packed;

struct q6afe_celt_enc_cfg {
	struct q6afe_custom_enc_cfg custom_config;
	struct q6afe_celt_specific_enc_cfg celt_specific_config;
} __packed;

struct q6afe_ldac_specific_enc_cfg {
	u32 bit_rate;
	u16 channel_mode;
	u16 mtu;
} __packed;

struct q6afe_ldac_enc_cfg {
	struct q6afe_custom_enc_cfg custom_config;
	struct q6afe_ldac_specific_enc_cfg ldac_specific_config;
	struct q6afe_abr_enc_cfg abr_config;
} __packed;

union q6afe_enc_config_data {
	struct q6afe_sbc_enc_cfg sbc_config;
	struct q6afe_aac_enc_cfg aac_config;
	struct q6afe_custom_enc_cfg custom_config;
	struct q6afe_celt_enc_cfg celt_config;
	struct q6afe_aptx_enc_cfg aptx_config;
	struct q6afe_ldac_enc_cfg ldac_config;
	struct q6afe_aptx_ad_enc_cfg aptx_ad_config;
	struct q6afe_aptx_ad_speech_enc_cfg aptx_ad_speech_config;
};

struct q6afe_enc_config {
	u32 format;
	u32 scrambler_mode;
	u32 mono_mode;
	union q6afe_enc_config_data data;
};

struct q6afe_sbc_dec_cfg {
	u16 channels;
	u32 sample_rate;
} __packed;

struct q6afe_aac_dec_cfg_v2 {
	u16 aac_fmt_flag;
	u16 audio_obj_type;
	u16 channel_config;
	u16 total_size_of_PCE_bits;
	u32 sample_rate;
} __packed;

struct q6afe_aptx_ad_dec_cfg {
	u32 sample_rate;
} __packed;

struct q6afe_aptx_ad_speech_dec_cfg {
	struct q6afe_aptx_ad_speech_mode_cfg speech_mode;
};

union q6afe_dec_config_data {
	struct q6afe_sbc_dec_cfg sbc_config;
	struct q6afe_aac_dec_cfg_v2 aac_config;
	struct q6afe_aptx_ad_dec_cfg aptx_ad_config;
	struct q6afe_aptx_ad_speech_dec_cfg aptx_ad_speech_config;
};

struct q6afe_dec_config {
	u32 format;
	struct q6afe_abr_dec_cfg abr_dec_cfg;
	union q6afe_dec_config_data data;
};

struct q6afe_port;

struct q6afe_port *q6afe_port_get_from_id(struct device *dev, int id);
int q6afe_port_start(struct q6afe_port *port);
void q6afe_set_shm_dev(struct device *dev);
int q6afe_port_stop(struct q6afe_port *port);
void q6afe_port_put(struct q6afe_port *port);
int q6afe_get_port_id(int index);
void q6afe_usb_port_prepare(struct q6afe_port *port,
			    struct q6afe_usb_cfg *cfg);
void q6afe_hdmi_port_prepare(struct q6afe_port *port,
			    struct q6afe_hdmi_cfg *cfg);
void q6afe_slim_port_prepare(struct q6afe_port *port,
			  struct q6afe_slim_cfg *cfg);
void q6afe_port_set_a2dp_enc_cfg(struct q6afe_port *port,
				 const struct q6afe_enc_config *enc_cfg,
				 u16 in_channels, u16 in_bit_width);
void q6afe_port_set_a2dp_dec_cfg(struct q6afe_port *port,
				 const struct q6afe_dec_config *dec_cfg,
				 u16 out_channels, u16 out_bit_width);
int q6afe_set_tws_channel_mode(struct q6afe_port *port, u32 format,
			       u32 channel_mode);
void q6afe_get_slim7_rx_adm_params(u16 *channels, u16 *bit_width,
				   u32 *sample_rate);
int q6afe_i2s_port_prepare(struct q6afe_port *port, struct q6afe_i2s_cfg *cfg);
void q6afe_tdm_port_prepare(struct q6afe_port *port, struct q6afe_tdm_cfg *cfg);
void q6afe_cdc_dma_port_prepare(struct q6afe_port *port,
				struct q6afe_cdc_dma_cfg *cfg);

int q6afe_load_core_topologies(void);
int afe_port_send_usb_dev_param(struct q6afe_port *port, int cardidx, int pcmidx,
				int direction);
int q6afe_port_set_sysclk(struct q6afe_port *port, int clk_id,
			  int clk_src, int clk_root,
			  unsigned int freq, int dir);
int q6afe_set_lpass_clock(struct device *dev, int clk_id, int attri,
			  int clk_root, unsigned int freq);
int q6afe_vote_lpass_core_hw(struct device *dev, uint32_t hw_block_id,
			     const char *client_name, uint32_t *client_handle);
int q6afe_unvote_lpass_core_hw(struct device *dev, uint32_t hw_block_id,
			       uint32_t client_handle);
#endif /* __Q6AFE_H__ */
