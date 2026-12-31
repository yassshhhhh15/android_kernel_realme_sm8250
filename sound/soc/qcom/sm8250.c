// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/iosys-map.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <linux/soundwire/sdw.h>
#include <sound/jack.h>
#include <linux/input-event-codes.h>
#include "qdsp6/q6afe.h"
#include "qdsp6/q6cal.h"
#include "qdsp6/q6lsm.h"
#include "common.h"
#include "usb_offload_utils.h"
#include "sdw.h"

#define MI2S_BCLK_RATE		1536000

struct sm8250_snd_data {
	bool stream_prepared[AFE_PORT_MAX];
	struct mutex tert_mi2s_lock;	/* protects the users of the clock */
	int tert_mi2s_users;
	struct snd_soc_card *card;
	struct snd_soc_jack jack;
	struct snd_soc_jack usb_offload_jack;
	bool usb_offload_jack_setup;
	struct snd_soc_jack dp_jack;
	bool jack_setup;
};

static int sm8250_snd_init(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	switch (cpu_dai->id) {
	case DISPLAY_PORT_RX:
		return qcom_snd_dp_jack_setup(rtd, &data->dp_jack, 0);
	case USB_RX:
		return qcom_snd_usb_offload_jack_setup(rtd, &data->usb_offload_jack,
						       &data->usb_offload_jack_setup);
	case SLIMBUS_7_RX: {
		static const unsigned int rx_ch[2] = { 157, 158 };
		static const unsigned int tx_ch[2] = { 159, 160 };
		struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);

		return snd_soc_dai_set_channel_map(codec_dai, ARRAY_SIZE(tx_ch),
						   tx_ch, ARRAY_SIZE(rx_ch),
						   rx_ch);
	}
	case SLIMBUS_7_TX:
	case USB_TX:
		return 0;
	default:
		return qcom_snd_wcd_jack_setup(rtd, &data->jack, &data->jack_setup);
	}
}

static void sm8250_snd_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	if (cpu_dai->id == USB_RX)
		qcom_snd_usb_offload_jack_remove(rtd,
						 &data->usb_offload_jack_setup);

}

extern bool q6voice_tx_active;
static unsigned int sm8250_tx_cdc_dma_tx3_ch = 2;
static unsigned int sm8250_va_cdc_dma_tx0_ch = 2;
static unsigned int sm8250_va_cdc_dma_tx0_fmt;
static unsigned int sm8250_va_cdc_dma_tx0_rate = 2; /* KHZ_16 */
static unsigned int sm8250_bt_rate_rx = 8000;
static unsigned int sm8250_bt_rate_tx = 8000;

/* Settings of the USB ports, the audio HAL takes them from the USB device */
struct sm8250_usb_cfg {
	unsigned int rate;
	unsigned int format;
	unsigned int channels;
};

static const unsigned int sm8250_usb_rates[] = {
	8000, 11025, 16000, 22050, 32000, 44100, 48000, 88200, 96000, 176400,
	192000, 352800, 384000
};

static const snd_pcm_format_t sm8250_usb_formats[] = {
	SNDRV_PCM_FORMAT_S16_LE, SNDRV_PCM_FORMAT_S24_LE,
	SNDRV_PCM_FORMAT_S24_3LE, SNDRV_PCM_FORMAT_S32_LE
};

/* Indexes of the tables above, 48 kHz and 16 bit by default */
static struct sm8250_usb_cfg sm8250_usb_cfg[] = {
	[SNDRV_PCM_STREAM_PLAYBACK] = { .rate = 6, .format = 0, .channels = 1 },
	[SNDRV_PCM_STREAM_CAPTURE] = { .rate = 6, .format = 0, .channels = 0 },
};

static int sm8250_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				     struct snd_pcm_hw_params *params)
{
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_interval *rate = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	if (cpu_dai->id == SLIMBUS_7_RX || cpu_dai->id == SLIMBUS_7_TX) {
		rate->min = rate->max = (cpu_dai->id == SLIMBUS_7_RX) ?
					sm8250_bt_rate_rx : sm8250_bt_rate_tx;
		channels->min = channels->max = 1;
		snd_mask_none(fmt);
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);
		return 0;
	}

	if (cpu_dai->id == USB_RX || cpu_dai->id == USB_TX) {
		const struct sm8250_usb_cfg *cfg = &sm8250_usb_cfg[cpu_dai->id == USB_TX];

		rate->min = rate->max = sm8250_usb_rates[cfg->rate];
		channels->min = channels->max = cfg->channels + 1;
		snd_mask_none(fmt);
		snd_mask_set_format(fmt, sm8250_usb_formats[cfg->format]);
	} else if (cpu_dai->id == VA_CODEC_DMA_TX_0) {
		static const unsigned int va_rates[] = {
			48000, 8000, 16000, 32000, 44100, 96000, 192000
		};
		static const snd_pcm_format_t va_fmts[] = {
			SNDRV_PCM_FORMAT_S16_LE, SNDRV_PCM_FORMAT_S24_LE,
			SNDRV_PCM_FORMAT_S24_3LE, SNDRV_PCM_FORMAT_S32_LE,
			SNDRV_PCM_FORMAT_S16_LE
		};

		rate->min = rate->max =
			(sm8250_va_cdc_dma_tx0_rate < ARRAY_SIZE(va_rates)) ?
			va_rates[sm8250_va_cdc_dma_tx0_rate] : 16000;
		channels->min = channels->max =
			(sm8250_va_cdc_dma_tx0_ch > 0 &&
			 sm8250_va_cdc_dma_tx0_ch <= 4) ?
			sm8250_va_cdc_dma_tx0_ch : 2;
		snd_mask_none(fmt);
		snd_mask_set_format(fmt,
			(sm8250_va_cdc_dma_tx0_fmt < ARRAY_SIZE(va_fmts)) ?
			va_fmts[sm8250_va_cdc_dma_tx0_fmt] :
			SNDRV_PCM_FORMAT_S16_LE);
		return 0;
	}

	rate->min = rate->max = 48000;
	if (cpu_dai->id == TX_CODEC_DMA_TX_3)
		channels->min = channels->max = q6voice_tx_active ? 1 : sm8250_tx_cdc_dma_tx3_ch;
	else
		channels->min = channels->max = 2;
	if (cpu_dai->id == TERTIARY_MI2S_RX || cpu_dai->id == TERTIARY_MI2S_TX)
		snd_mask_none(fmt); /* The TFA9874 uses 32-bit slots. */
	if (cpu_dai->id == TERTIARY_MI2S_RX || cpu_dai->id == TERTIARY_MI2S_TX)
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S24_LE);
	else
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);

	return 0;
}

static int sm8250_snd_startup(struct snd_pcm_substream *substream)
{
	unsigned int fmt = SND_SOC_DAIFMT_BP_FP;
	unsigned int codec_dai_fmt = SND_SOC_DAIFMT_BC_FC;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SECONDARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case TERTIARY_MI2S_RX:
	case TERTIARY_MI2S_TX: {
		struct snd_soc_dai *c_dai;
		int j;

		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		/* Playback and the feedback of the amplifiers share the clock */
		mutex_lock(&data->tert_mi2s_lock);
		if (!data->tert_mi2s_users++)
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT,
				MI2S_BCLK_RATE * 2, substream->stream);
		mutex_unlock(&data->tert_mi2s_lock);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		for_each_rtd_codec_dais(rtd, j, c_dai)
			snd_soc_dai_set_fmt(c_dai, codec_dai_fmt);
		break;
	}
	default:
		break;
	}

	return qcom_snd_sdw_startup(substream);
}

static void sm8250_snd_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	if (cpu_dai->id == TERTIARY_MI2S_RX || cpu_dai->id == TERTIARY_MI2S_TX) {
		mutex_lock(&data->tert_mi2s_lock);
		if (!--data->tert_mi2s_users)
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT,
				0, substream->stream);
		mutex_unlock(&data->tert_mi2s_lock);
	}

	qcom_snd_sdw_shutdown(substream);
}

static int sm8250_snd_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai;
	unsigned int tx_ch_cnt = 0, tx_ch_mask = 0;
	unsigned int rx_ch_cnt = 0, rx_ch_mask = 0;
	unsigned int target_ch = params_channels(params);
	unsigned int trimmed_mask = 0, trimmed_cnt = 0;
	int i, bit;

	if (cpu_dai->id == SLIMBUS_7_RX || cpu_dai->id == SLIMBUS_7_TX) {
		unsigned int rx_ch[2] = { 0 }, tx_ch[2] = { 0 };
		unsigned int rx_cnt = 0, tx_cnt = 0;
		int ret;

		codec_dai = snd_soc_rtd_to_codec(rtd, 0);
		ret = snd_soc_dai_get_channel_map(codec_dai, &tx_cnt, tx_ch,
						  &rx_cnt, rx_ch);
		if (ret)
			return ret;

		return snd_soc_dai_set_channel_map(cpu_dai, tx_cnt, tx_ch,
						   rx_cnt, rx_ch);
	}

	if (cpu_dai->id == TX_CODEC_DMA_TX_3 || cpu_dai->id == VA_CODEC_DMA_TX_0) {
		for_each_rtd_codec_dais(rtd, i, codec_dai) {
			if (!codec_dai->name ||
			    (strncmp(codec_dai->name, "tx_macro_", 9) != 0 &&
			     strncmp(codec_dai->name, "va_macro_", 9) != 0))
				continue;

			if (snd_soc_dai_get_channel_map(codec_dai,
							&tx_ch_cnt, &tx_ch_mask,
							&rx_ch_cnt, &rx_ch_mask) == 0 &&
			    tx_ch_mask) {
				for (bit = 0; bit < 8 && trimmed_cnt < target_ch; bit++) {
					if (tx_ch_mask & BIT(bit)) {
						trimmed_mask |= BIT(bit);
						trimmed_cnt++;
					}
				}
				if (trimmed_mask)
					snd_soc_dai_set_channel_map(cpu_dai,
								    trimmed_cnt,
								    &trimmed_mask,
								    0, NULL);
			}
		}
	}

	return 0;
}

static int sm8250_snd_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	return qcom_snd_sdw_prepare(substream, &data->stream_prepared[cpu_dai->id]);
}

static int sm8250_snd_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	return qcom_snd_sdw_hw_free(substream, &data->stream_prepared[cpu_dai->id]);
}

static const struct snd_soc_ops sm8250_be_ops = {
	.startup = sm8250_snd_startup,
	.shutdown = sm8250_snd_shutdown,
	.hw_params = sm8250_snd_hw_params,
	.hw_free = sm8250_snd_hw_free,
	.prepare = sm8250_snd_prepare,
};

static void sm8250_add_be_ops(struct snd_soc_card *card)
{
	struct snd_soc_dai_link *link;
	int i;

	for_each_card_prelinks(card, i, link) {
		if (link->no_pcm == 1) {
			link->init = sm8250_snd_init;
			link->exit = sm8250_snd_exit;
			link->be_hw_params_fixup = sm8250_be_hw_params_fixup;
			link->ops = &sm8250_be_ops;
		}
	}
}

#define SM8250_CVD_VERSION_SIZE 31

static unsigned int sm8250_tx_cdc_dma_tx3_fmt;
static unsigned int sm8250_tx_cdc_dma_tx3_rate;
static unsigned int sm8250_tert_mi2s_rx_ch = 2;
static unsigned int sm8250_tert_mi2s_rx_fmt = 1; /* S24_LE */
static unsigned int sm8250_tert_mi2s_rx_rate;
static unsigned int sm8250_instance_id_support = 1;
static DEFINE_MUTEX(sm8250_audio_cal_lock);
static bool sm8250_audio_cal_registered;

struct sm8250_cal_dmabuf_slot {
	s32 cal_type;
	s32 buffer_number;
	struct dma_buf *dmabuf;
};

#define SM8250_CAL_DMABUF_SLOTS 8
static struct sm8250_cal_dmabuf_slot sm8250_cal_slots[SM8250_CAL_DMABUF_SLOTS];

static bool sm8250_cal_type_uses_dmabuf(s32 cal_type)
{
	return cal_type == Q6LSM_LSM_CUST_TOPOLOGY_CAL_TYPE ||
	       cal_type == Q6LSM_LSM_CAL_TYPE;
}

static void sm8250_cal_slot_store(s32 cal_type, s32 buf_num, int fd)
{
	struct dma_buf *dmabuf;
	int i, empty = -1;

	if (fd <= 0)
		return;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return;

	mutex_lock(&sm8250_audio_cal_lock);
	for (i = 0; i < SM8250_CAL_DMABUF_SLOTS; i++) {
		if (sm8250_cal_slots[i].dmabuf &&
		    sm8250_cal_slots[i].cal_type == cal_type &&
		    sm8250_cal_slots[i].buffer_number == buf_num) {
			dma_buf_put(sm8250_cal_slots[i].dmabuf);
			sm8250_cal_slots[i].dmabuf = dmabuf;
			mutex_unlock(&sm8250_audio_cal_lock);
			return;
		}
		if (!sm8250_cal_slots[i].dmabuf && empty < 0)
			empty = i;
	}
	if (empty >= 0) {
		sm8250_cal_slots[empty].cal_type = cal_type;
		sm8250_cal_slots[empty].buffer_number = buf_num;
		sm8250_cal_slots[empty].dmabuf = dmabuf;
		mutex_unlock(&sm8250_audio_cal_lock);
		return;
	}
	mutex_unlock(&sm8250_audio_cal_lock);
	dma_buf_put(dmabuf);
}

static void sm8250_cal_slot_release(s32 cal_type, s32 buf_num)
{
	int i;

	mutex_lock(&sm8250_audio_cal_lock);
	for (i = 0; i < SM8250_CAL_DMABUF_SLOTS; i++) {
		if (sm8250_cal_slots[i].dmabuf &&
		    sm8250_cal_slots[i].cal_type == cal_type &&
		    (buf_num < 0 || sm8250_cal_slots[i].buffer_number == buf_num)) {
			dma_buf_put(sm8250_cal_slots[i].dmabuf);
			sm8250_cal_slots[i].dmabuf = NULL;
		}
	}
	mutex_unlock(&sm8250_audio_cal_lock);
}

static void *sm8250_cal_copy_dmabuf(s32 cal_type, s32 buf_num, int fd,
				    size_t cal_size)
{
	struct dma_buf *dmabuf = NULL;
	struct iosys_map map = IOSYS_MAP_INIT_VADDR(NULL);
	void *out = NULL;
	int i, ret;

	if (!cal_size || cal_size > (16 * 1024 * 1024))
		return NULL;

	mutex_lock(&sm8250_audio_cal_lock);
	for (i = 0; i < SM8250_CAL_DMABUF_SLOTS; i++) {
		if (sm8250_cal_slots[i].dmabuf &&
		    sm8250_cal_slots[i].cal_type == cal_type &&
		    sm8250_cal_slots[i].buffer_number == buf_num) {
			dmabuf = sm8250_cal_slots[i].dmabuf;
			get_dma_buf(dmabuf);
			break;
		}
	}
	mutex_unlock(&sm8250_audio_cal_lock);

	if (!dmabuf && fd > 0) {
		dmabuf = dma_buf_get(fd);
		if (IS_ERR(dmabuf))
			return NULL;
	}
	if (!dmabuf)
		return NULL;

	if (cal_size > dmabuf->size) {
		dma_buf_put(dmabuf);
		return NULL;
	}

	dma_buf_begin_cpu_access(dmabuf, DMA_FROM_DEVICE);
	ret = dma_buf_vmap_unlocked(dmabuf, &map);
	if (!ret && !iosys_map_is_null(&map)) {
		out = kmalloc(cal_size, GFP_KERNEL);
		if (out)
			iosys_map_memcpy_from(out, &map, 0, cal_size);
		dma_buf_vunmap_unlocked(dmabuf, &map);
	}
	dma_buf_end_cpu_access(dmabuf, DMA_FROM_DEVICE);
	dma_buf_put(dmabuf);
	return out;
}

/* Keep what the voice wakeup needs, the rest is for q6cal */
static void sm8250_lsm_cal_ioctl(unsigned int cmd, unsigned long arg)
{
	void __user *uarg;
	struct q6lsm_audio_cal_basic basic;

	if (_IOC_TYPE(cmd) != 'a')
		return;

	uarg = in_compat_syscall() ? compat_ptr(arg) : (void __user *)arg;

	if (cmd == Q6LSM_AUDIO_ALLOCATE_CALIBRATION ||
	    cmd == Q6LSM_AUDIO_ALLOCATE_CALIBRATION32) {
		if (!copy_from_user(&basic, uarg, sizeof(basic)) &&
		    sm8250_cal_type_uses_dmabuf(basic.cal_type))
			sm8250_cal_slot_store(basic.cal_type,
					      basic.buffer_number,
					      basic.mem_handle);
		return;
	}

	if (cmd == Q6LSM_AUDIO_DEALLOCATE_CALIBRATION ||
	    cmd == Q6LSM_AUDIO_DEALLOCATE_CALIBRATION32) {
		if (!copy_from_user(&basic, uarg, sizeof(basic)) &&
		    sm8250_cal_type_uses_dmabuf(basic.cal_type))
			sm8250_cal_slot_release(basic.cal_type,
						basic.buffer_number);
		return;
	}

	if (cmd == Q6LSM_AUDIO_SET_CALIBRATION ||
	    cmd == Q6LSM_AUDIO_SET_CALIBRATION32) {
		if (copy_from_user(&basic, uarg, sizeof(basic)))
			return;

		if (basic.cal_type == Q6LSM_LSM_TOPOLOGY_CAL_TYPE) {
			struct q6lsm_audio_cal_lsm_top cal;

			if (basic.data_size >= sizeof(cal) &&
			    !copy_from_user(&cal, uarg, sizeof(cal)))
				q6lsm_set_topology((u32)cal.app_type,
						   (u32)cal.acdb_id,
						   (u32)cal.topology);
		} else if (basic.cal_type == Q6LSM_LSM_CUST_TOPOLOGY_CAL_TYPE &&
			   basic.cal_size > 0) {
			void *buf = sm8250_cal_copy_dmabuf(basic.cal_type,
							   basic.buffer_number,
							   basic.mem_handle,
							   basic.cal_size);
			if (buf) {
				q6lsm_set_custom_topologies(buf, basic.cal_size);
				kfree(buf);
			}
		} else if (basic.cal_type == Q6LSM_LSM_CAL_TYPE &&
			   basic.cal_size > 0) {
			struct q6lsm_audio_cal_lsm lsm_cal;

			if (basic.data_size >= sizeof(lsm_cal) &&
			    !copy_from_user(&lsm_cal, uarg, sizeof(lsm_cal))) {
				void *buf = sm8250_cal_copy_dmabuf(basic.cal_type,
								   basic.buffer_number,
								   basic.mem_handle,
								   basic.cal_size);
				if (buf) {
					q6lsm_set_lsm_cal((u32)lsm_cal.app_type,
							  buf, basic.cal_size);
					kfree(buf);
				}
			}
		}
	}
}

static long sm8250_audio_cal_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	sm8250_lsm_cal_ioctl(cmd, arg);

	return q6cal_ioctl(cmd, arg);
}

static const struct file_operations sm8250_audio_cal_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = sm8250_audio_cal_ioctl,
	.compat_ioctl = sm8250_audio_cal_ioctl,
};

static struct miscdevice sm8250_audio_cal_miscdev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "msm_audio_cal",
	.fops = &sm8250_audio_cal_fops,
};

static void sm8250_register_audio_cal_dev(struct device *dev)
{
	int ret;

	mutex_lock(&sm8250_audio_cal_lock);
	if (!sm8250_audio_cal_registered) {
		ret = misc_register(&sm8250_audio_cal_miscdev);
		if (ret)
			dev_warn(dev, "failed to register msm_audio_cal: %d\n", ret);
		else
			sm8250_audio_cal_registered = true;
	}
	mutex_unlock(&sm8250_audio_cal_lock);
}

static int sm8250_instance_id_get(struct snd_kcontrol *kcontrol,
				  struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = sm8250_instance_id_support;
	return 0;
}

static int sm8250_instance_id_put(struct snd_kcontrol *kcontrol,
				  struct snd_ctl_elem_value *ucontrol)
{
	sm8250_instance_id_support = !!ucontrol->value.integer.value[0];
	q6lsm_set_instance_id_support(!!sm8250_instance_id_support);
	return 0;
}

static int sm8250_cvd_version_info(struct snd_kcontrol *control,
				   struct snd_ctl_elem_info *info)
{
	info->type = SNDRV_CTL_ELEM_TYPE_BYTES;
	info->count = SM8250_CVD_VERSION_SIZE;
	return 0;
}

static int sm8250_cvd_version_get(struct snd_kcontrol *control,
				  struct snd_ctl_elem_value *value)
{
	static const char fallback[SM8250_CVD_VERSION_SIZE] = "0.0";

	memcpy(value->value.bytes.data, fallback, sizeof(fallback));
	return 0;
}

static const char *const sm8250_ch_text[] = { "One", "Two", "Three", "Four" };
static const char *const sm8250_fmt_text[] = { "S16_LE", "S24_LE", "S24_3LE", "S32_LE", "UNPACKED" };
static const char *const sm8250_rate_text[] = { "KHZ_48", "KHZ_8", "KHZ_16", "KHZ_32", "KHZ_44P1", "KHZ_96", "KHZ_192" };

static const struct soc_enum sm8250_ch_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(sm8250_ch_text), sm8250_ch_text);
static const struct soc_enum sm8250_fmt_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(sm8250_fmt_text), sm8250_fmt_text);
static const struct soc_enum sm8250_rate_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(sm8250_rate_text), sm8250_rate_text);

static int sm8250_tx3_ch_get(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] =
		(sm8250_tx_cdc_dma_tx3_ch > 0 && sm8250_tx_cdc_dma_tx3_ch <= 4) ?
		(sm8250_tx_cdc_dma_tx3_ch - 1) : 1;
	return 0;
}

static int sm8250_tx3_ch_put(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val < ARRAY_SIZE(sm8250_ch_text))
		sm8250_tx_cdc_dma_tx3_ch = val + 1;
	return 0;
}

static int sm8250_tx3_fmt_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] = sm8250_tx_cdc_dma_tx3_fmt;
	return 0;
}

static int sm8250_tx3_fmt_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val < ARRAY_SIZE(sm8250_fmt_text))
		sm8250_tx_cdc_dma_tx3_fmt = val;
	return 0;
}

static int sm8250_tx3_rate_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] = sm8250_tx_cdc_dma_tx3_rate;
	return 0;
}

static int sm8250_tx3_rate_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val < ARRAY_SIZE(sm8250_rate_text))
		sm8250_tx_cdc_dma_tx3_rate = val;
	return 0;
}

static int sm8250_va0_ch_get(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] =
		(sm8250_va_cdc_dma_tx0_ch > 0 && sm8250_va_cdc_dma_tx0_ch <= 4) ?
		(sm8250_va_cdc_dma_tx0_ch - 1) : 1;
	return 0;
}

static int sm8250_va0_ch_put(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val < ARRAY_SIZE(sm8250_ch_text))
		sm8250_va_cdc_dma_tx0_ch = val + 1;
	return 0;
}

static int sm8250_va0_fmt_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] = sm8250_va_cdc_dma_tx0_fmt;
	return 0;
}

static int sm8250_va0_fmt_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val < ARRAY_SIZE(sm8250_fmt_text))
		sm8250_va_cdc_dma_tx0_fmt = val;
	return 0;
}

static int sm8250_va0_rate_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] = sm8250_va_cdc_dma_tx0_rate;
	return 0;
}

static int sm8250_va0_rate_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val < ARRAY_SIZE(sm8250_rate_text))
		sm8250_va_cdc_dma_tx0_rate = val;
	return 0;
}

static int sm8250_tert_ch_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] =
		(sm8250_tert_mi2s_rx_ch > 0 && sm8250_tert_mi2s_rx_ch <= 4) ?
		(sm8250_tert_mi2s_rx_ch - 1) : 1;
	return 0;
}

static int sm8250_tert_ch_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val < ARRAY_SIZE(sm8250_ch_text))
		sm8250_tert_mi2s_rx_ch = val + 1;
	return 0;
}

static int sm8250_tert_fmt_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] = sm8250_tert_mi2s_rx_fmt;
	return 0;
}

static int sm8250_tert_fmt_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val < ARRAY_SIZE(sm8250_fmt_text))
		sm8250_tert_mi2s_rx_fmt = val;
	return 0;
}

static int sm8250_tert_rate_get(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] = sm8250_tert_mi2s_rx_rate;
	return 0;
}

static int sm8250_tert_rate_put(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val < ARRAY_SIZE(sm8250_rate_text))
		sm8250_tert_mi2s_rx_rate = val;
	return 0;
}

static const char *const sm8250_bt_rate_text[] = {
	"KHZ_8", "KHZ_16", "KHZ_44P1", "KHZ_48", "KHZ_88P2", "KHZ_96"
};

static const struct soc_enum sm8250_bt_rate_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(sm8250_bt_rate_text), sm8250_bt_rate_text);

static unsigned int sm8250_bt_rate_to_idx(unsigned int rate)
{
	switch (rate) {
	case 16000:
		return 1;
	case 44100:
		return 2;
	case 48000:
		return 3;
	case 88200:
		return 4;
	case 96000:
		return 5;
	case 8000:
	default:
		return 0;
	}
}

static unsigned int sm8250_idx_to_bt_rate(unsigned int idx)
{
	switch (idx) {
	case 1:
		return 16000;
	case 2:
		return 44100;
	case 3:
		return 48000;
	case 4:
		return 88200;
	case 5:
		return 96000;
	case 0:
	default:
		return 8000;
	}
}

static int sm8250_bt_rate_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] =
		sm8250_bt_rate_to_idx(sm8250_bt_rate_rx);
	return 0;
}

static int sm8250_bt_rate_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	unsigned int rate = sm8250_idx_to_bt_rate(ucontrol->value.enumerated.item[0]);

	sm8250_bt_rate_rx = rate;
	sm8250_bt_rate_tx = rate;
	return 0;
}

static int sm8250_bt_rate_rx_get(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] =
		sm8250_bt_rate_to_idx(sm8250_bt_rate_rx);
	return 0;
}

static int sm8250_bt_rate_rx_put(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	sm8250_bt_rate_rx = sm8250_idx_to_bt_rate(ucontrol->value.enumerated.item[0]);
	return 0;
}

static int sm8250_bt_rate_tx_get(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] =
		sm8250_bt_rate_to_idx(sm8250_bt_rate_tx);
	return 0;
}

static int sm8250_bt_rate_tx_put(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	sm8250_bt_rate_tx = sm8250_idx_to_bt_rate(ucontrol->value.enumerated.item[0]);
	return 0;
}

static const char *const sm8250_usb_ch_text[] = {
	"One", "Two", "Three", "Four", "Five", "Six", "Seven", "Eight"
};

static const char *const sm8250_usb_fmt_text[] = {
	"S16_LE", "S24_LE", "S24_3LE", "S32_LE"
};

static const char *const sm8250_usb_rate_text[] = {
	"KHZ_8", "KHZ_11P025", "KHZ_16", "KHZ_22P05", "KHZ_32", "KHZ_44P1",
	"KHZ_48", "KHZ_88P2", "KHZ_96", "KHZ_176P4", "KHZ_192", "KHZ_352P8",
	"KHZ_384"
};

/* The register is the direction, the shift is the member of the settings */
#define SM8250_USB_ENUM(name, dir, member, text) \
	static const struct soc_enum name = \
		SOC_ENUM_SINGLE(dir, offsetof(struct sm8250_usb_cfg, member) / \
				sizeof(unsigned int), ARRAY_SIZE(text), text)

SM8250_USB_ENUM(sm8250_usb_rx_rate, SNDRV_PCM_STREAM_PLAYBACK, rate,
		sm8250_usb_rate_text);
SM8250_USB_ENUM(sm8250_usb_rx_fmt, SNDRV_PCM_STREAM_PLAYBACK, format,
		sm8250_usb_fmt_text);
SM8250_USB_ENUM(sm8250_usb_rx_ch, SNDRV_PCM_STREAM_PLAYBACK, channels,
		sm8250_usb_ch_text);
SM8250_USB_ENUM(sm8250_usb_tx_rate, SNDRV_PCM_STREAM_CAPTURE, rate,
		sm8250_usb_rate_text);
SM8250_USB_ENUM(sm8250_usb_tx_fmt, SNDRV_PCM_STREAM_CAPTURE, format,
		sm8250_usb_fmt_text);
SM8250_USB_ENUM(sm8250_usb_tx_ch, SNDRV_PCM_STREAM_CAPTURE, channels,
		sm8250_usb_ch_text);

static unsigned int *sm8250_usb_setting(const struct soc_enum *e)
{
	return (unsigned int *)&sm8250_usb_cfg[e->reg] + e->shift_l;
}

static int sm8250_usb_get(struct snd_kcontrol *kcontrol,
			  struct snd_ctl_elem_value *ucontrol)
{
	const struct soc_enum *e = (void *)kcontrol->private_value;

	ucontrol->value.enumerated.item[0] = *sm8250_usb_setting(e);
	return 0;
}

static int sm8250_usb_put(struct snd_kcontrol *kcontrol,
			  struct snd_ctl_elem_value *ucontrol)
{
	const struct soc_enum *e = (void *)kcontrol->private_value;
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val >= e->items)
		return -EINVAL;

	*sm8250_usb_setting(e) = val;
	return 0;
}

static const struct snd_kcontrol_new sm8250_android_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "CVD Version",
		.access = SNDRV_CTL_ELEM_ACCESS_READ,
		.info = sm8250_cvd_version_info,
		.get = sm8250_cvd_version_get,
	},
	SOC_SINGLE_EXT("Instance ID Support", SND_SOC_NOPM, 0, 1, 0,
		       sm8250_instance_id_get, sm8250_instance_id_put),
	SOC_ENUM_EXT("BT SampleRate", sm8250_bt_rate_enum,
		     sm8250_bt_rate_get, sm8250_bt_rate_put),
	SOC_ENUM_EXT("BT SampleRate RX", sm8250_bt_rate_enum,
		     sm8250_bt_rate_rx_get, sm8250_bt_rate_rx_put),
	SOC_ENUM_EXT("BT SampleRate TX", sm8250_bt_rate_enum,
		     sm8250_bt_rate_tx_get, sm8250_bt_rate_tx_put),
	SOC_ENUM_EXT("TX_CDC_DMA_TX_3 Channels", sm8250_ch_enum,
		     sm8250_tx3_ch_get, sm8250_tx3_ch_put),
	SOC_ENUM_EXT("TX_CDC_DMA_TX_3 Format", sm8250_fmt_enum,
		     sm8250_tx3_fmt_get, sm8250_tx3_fmt_put),
	SOC_ENUM_EXT("TX_CDC_DMA_TX_3 SampleRate", sm8250_rate_enum,
		     sm8250_tx3_rate_get, sm8250_tx3_rate_put),
	SOC_ENUM_EXT("VA_CDC_DMA_TX_0 Channels", sm8250_ch_enum,
		     sm8250_va0_ch_get, sm8250_va0_ch_put),
	SOC_ENUM_EXT("VA_CDC_DMA_TX_0 Format", sm8250_fmt_enum,
		     sm8250_va0_fmt_get, sm8250_va0_fmt_put),
	SOC_ENUM_EXT("VA_CDC_DMA_TX_0 SampleRate", sm8250_rate_enum,
		     sm8250_va0_rate_get, sm8250_va0_rate_put),
	SOC_ENUM_EXT("TERT_MI2S_RX Channels", sm8250_ch_enum,
		     sm8250_tert_ch_get, sm8250_tert_ch_put),
	SOC_ENUM_EXT("TERT_MI2S_RX Format", sm8250_fmt_enum,
		     sm8250_tert_fmt_get, sm8250_tert_fmt_put),
	SOC_ENUM_EXT("TERT_MI2S_RX SampleRate", sm8250_rate_enum,
		     sm8250_tert_rate_get, sm8250_tert_rate_put),
	SOC_ENUM_EXT("USB_AUDIO_RX SampleRate", sm8250_usb_rx_rate,
		     sm8250_usb_get, sm8250_usb_put),
	SOC_ENUM_EXT("USB_AUDIO_RX Format", sm8250_usb_rx_fmt,
		     sm8250_usb_get, sm8250_usb_put),
	SOC_ENUM_EXT("USB_AUDIO_RX Channels", sm8250_usb_rx_ch,
		     sm8250_usb_get, sm8250_usb_put),
	SOC_ENUM_EXT("USB_AUDIO_TX SampleRate", sm8250_usb_tx_rate,
		     sm8250_usb_get, sm8250_usb_put),
	SOC_ENUM_EXT("USB_AUDIO_TX Format", sm8250_usb_tx_fmt,
		     sm8250_usb_get, sm8250_usb_put),
	SOC_ENUM_EXT("USB_AUDIO_TX Channels", sm8250_usb_tx_ch,
		     sm8250_usb_get, sm8250_usb_put),
};

static int sm8250_platform_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	struct sm8250_snd_data *data;
	struct device *dev = &pdev->dev;
	int ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;

	card->owner = THIS_MODULE;
	/* Allocate the private data */
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	mutex_init(&data->tert_mi2s_lock);
	card->dev = dev;
	dev_set_drvdata(dev, card);
	snd_soc_card_set_drvdata(card, data);
	if (of_device_is_compatible(dev->of_node, "qcom,sm8250-sndcard"))
		sm8250_register_audio_cal_dev(dev);

	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	card->driver_name = of_device_get_match_data(dev);
	if (of_device_is_compatible(dev->of_node, "qcom,sm8250-sndcard")) {
		card->controls = sm8250_android_controls;
		card->num_controls = ARRAY_SIZE(sm8250_android_controls);
	}
	sm8250_add_be_ops(card);
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id snd_sm8250_dt_match[] = {
	{ .compatible = "fairphone,fp4-sndcard", .data = "sm7225" },
	{ .compatible = "fairphone,fp5-sndcard", .data = "qcm6490" },
	{ .compatible = "qcom,qrb4210-rb2-sndcard", .data = "sm4250" },
	{ .compatible = "qcom,qrb5165-rb5-sndcard", .data = "sm8250" },
	{ .compatible = "qcom,sm8250-sndcard", .data = "sm8250" },
	{}
};

MODULE_DEVICE_TABLE(of, snd_sm8250_dt_match);

static struct platform_driver snd_sm8250_driver = {
	.probe  = sm8250_platform_probe,
	.driver = {
		.name = "snd-sm8250",
		.of_match_table = snd_sm8250_dt_match,
	},
};
module_platform_driver(snd_sm8250_driver);
MODULE_AUTHOR("Srinivas Kandagatla <srinivas.kandagatla@linaro.org");
MODULE_DESCRIPTION("SM8250 ASoC Machine Driver");
MODULE_LICENSE("GPL");
