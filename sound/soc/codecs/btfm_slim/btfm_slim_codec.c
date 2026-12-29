// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/errno.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include "btfm_slim.h"

static int bt_soc_enable_status;
int btfm_feedback_ch_setting;

static int bt_soc_status_get(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = bt_soc_enable_status;
	return 0;
}

static int bt_soc_status_put(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	return 0;
}

static int btfm_get_feedback_ch_setting(struct snd_kcontrol *kcontrol,
					struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = btfm_feedback_ch_setting;
	return 0;
}

static int btfm_put_feedback_ch_setting(struct snd_kcontrol *kcontrol,
					struct snd_ctl_elem_value *ucontrol)
{
	btfm_feedback_ch_setting = ucontrol->value.integer.value[0];
	return 0;
}

static const struct snd_kcontrol_new status_controls[] = {
	SOC_SINGLE_EXT("BT SOC status", 0, 0, 1, 0,
		       bt_soc_status_get, bt_soc_status_put),
	SOC_SINGLE_EXT("BT set feedback channel", 0, 0, 1, 0,
		       btfm_get_feedback_ch_setting,
		       btfm_put_feedback_ch_setting),
};

static int btfm_slim_codec_probe(struct snd_soc_component *codec)
{
	snd_soc_add_component_controls(codec, status_controls,
				       ARRAY_SIZE(status_controls));
	return 0;
}

static int btfm_slim_dai_startup(struct snd_pcm_substream *substream,
				 struct snd_soc_dai *dai)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);

	BTFMSLIM_DBG("substream=%s stream=%d dai->name=%s",
		     substream->name, substream->stream, dai->name);
	return btfm_slim_hw_init(btfmslim);
}

static void btfm_slim_dai_shutdown(struct snd_pcm_substream *substream,
				   struct snd_soc_dai *dai)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	struct btfmslim_ch *ch;
	u8 rxport, grp = false, nchan = 1;
	int i;

	if (!btfmslim)
		return;

	switch (dai->id) {
	case BTFM_FM_SLIM_TX:
		grp = true;
		nchan = 2;
		ch = btfmslim->tx_chs;
		rxport = 0;
		break;
	case BTFM_BT_SCO_SLIM_TX:
		ch = btfmslim->tx_chs;
		rxport = 0;
		break;
	case BTFM_BT_SCO_A2DP_SLIM_RX:
	case BTFM_BT_SPLIT_A2DP_SLIM_RX:
		ch = btfmslim->rx_chs;
		rxport = 1;
		break;
	default:
		BTFMSLIM_ERR("dai->id is invalid: %d", dai->id);
		return;
	}

	for (i = 0; (i < BTFM_SLIM_NUM_CODEC_DAIS) &&
	     (ch->id != BTFM_SLIM_NUM_CODEC_DAIS) &&
	     (ch->id != dai->id); ch++, i++)
		;

	if ((ch->port == BTFM_SLIM_PGD_PORT_LAST) ||
	    (ch->id == BTFM_SLIM_NUM_CODEC_DAIS)) {
		BTFMSLIM_ERR("ch is invalid");
		return;
	}

	btfm_slim_disable_ch(btfmslim, ch, rxport, grp, nchan);
	btfm_slim_hw_deinit(btfmslim);
}

static int btfm_slim_dai_hw_params(struct snd_pcm_substream *substream,
				   struct snd_pcm_hw_params *params,
				   struct snd_soc_dai *dai)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);

	if (!btfmslim)
		return -EINVAL;

	btfmslim->sample_rate = params_rate(params);
	BTFMSLIM_DBG("dai->name=%s id=%d rate=%u ch=%u",
		     dai->name, dai->id, btfmslim->sample_rate,
		     params_channels(params));
	return 0;
}

static int btfm_slim_dai_prepare(struct snd_pcm_substream *substream,
				 struct snd_soc_dai *dai)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	struct btfmslim_ch *ch;
	u8 rxport, grp = false, nchan = 1;
	u32 rate;
	int i, ret = -EINVAL;

	if (!btfmslim)
		return -EINVAL;

	bt_soc_enable_status = 0;
	rate = btfmslim->sample_rate ? btfmslim->sample_rate :
	       (substream->runtime ? substream->runtime->rate : 48000);

	switch (dai->id) {
	case BTFM_FM_SLIM_TX:
		grp = true;
		nchan = 2;
		ch = btfmslim->tx_chs;
		rxport = 0;
		break;
	case BTFM_BT_SCO_SLIM_TX:
		ch = btfmslim->tx_chs;
		rxport = 0;
		break;
	case BTFM_BT_SCO_A2DP_SLIM_RX:
	case BTFM_BT_SPLIT_A2DP_SLIM_RX:
		ch = btfmslim->rx_chs;
		rxport = 1;
		break;
	default:
		BTFMSLIM_ERR("dai->id is invalid: %d", dai->id);
		return ret;
	}

	for (i = 0; (i < BTFM_SLIM_NUM_CODEC_DAIS) &&
	     (ch->id != BTFM_SLIM_NUM_CODEC_DAIS) &&
	     (ch->id != dai->id); ch++, i++)
		;

	if ((ch->port == BTFM_SLIM_PGD_PORT_LAST) ||
	    (ch->id == BTFM_SLIM_NUM_CODEC_DAIS)) {
		BTFMSLIM_ERR("ch is invalid");
		return ret;
	}

	ret = btfm_slim_enable_ch(btfmslim, ch, rxport, rate, grp, nchan);
	if (ret == 0)
		bt_soc_enable_status = 1;
	if (ret == -EISCONN) {
		BTFMSLIM_DBG("channel already open, returning success");
		bt_soc_enable_status = 1;
		ret = 0;
	}
	return ret;
}

static int btfm_slim_dai_set_channel_map(struct snd_soc_dai *dai,
					 unsigned int tx_num,
					 const unsigned int *tx_slot,
					 unsigned int rx_num,
					 const unsigned int *rx_slot)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	struct btfmslim_ch *rx_chs;
	struct btfmslim_ch *tx_chs;
	unsigned int i;

	if (!btfmslim || !btfmslim->rx_chs || !btfmslim->tx_chs)
		return -EINVAL;

	rx_chs = btfmslim->rx_chs;
	tx_chs = btfmslim->tx_chs;

	for (i = 0; (rx_chs->port != BTFM_SLIM_PGD_PORT_LAST) && (i < rx_num);
	     i++, rx_chs++) {
		rx_chs->ch = (u8)rx_slot[i];
		BTFMSLIM_DBG("RX id=%d name=%s port=%u ch=%u",
			     rx_chs->id, rx_chs->name, rx_chs->port,
			     rx_chs->ch);
	}

	for (i = 0; (tx_chs->port != BTFM_SLIM_PGD_PORT_LAST) && (i < tx_num);
	     i++, tx_chs++) {
		tx_chs->ch = (u8)tx_slot[i];
		BTFMSLIM_DBG("TX id=%d name=%s port=%u ch=%u",
			     tx_chs->id, tx_chs->name, tx_chs->port,
			     tx_chs->ch);
	}

	return 0;
}

static int btfm_slim_dai_get_channel_map(const struct snd_soc_dai *dai,
					 unsigned int *tx_num,
					 unsigned int *tx_slot,
					 unsigned int *rx_num,
					 unsigned int *rx_slot)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	struct btfmslim_ch *ch = NULL;
	unsigned int *slot = NULL;
	unsigned int i, j = 0, num = 1;

	if (!btfmslim)
		return -EINVAL;

	switch (dai->id) {
	case BTFM_FM_SLIM_TX:
		num = 2;
		fallthrough;
	case BTFM_BT_SCO_SLIM_TX:
		if (!tx_slot || !tx_num)
			return -EINVAL;
		ch = btfmslim->tx_chs;
		if (!ch)
			return -EINVAL;
		slot = tx_slot;
		if (rx_slot)
			*rx_slot = 0;
		*tx_num = num;
		if (rx_num)
			*rx_num = 0;
		break;
	case BTFM_BT_SCO_A2DP_SLIM_RX:
	case BTFM_BT_SPLIT_A2DP_SLIM_RX:
		if (!rx_slot || !rx_num)
			return -EINVAL;
		ch = btfmslim->rx_chs;
		if (!ch)
			return -EINVAL;
		slot = rx_slot;
		if (tx_slot)
			*tx_slot = 0;
		if (tx_num)
			*tx_num = 0;
		*rx_num = num;
		break;
	default:
		BTFMSLIM_ERR("Unsupported DAI %d", dai->id);
		return -EINVAL;
	}

	do {
		for (i = 0; (i < BTFM_SLIM_NUM_CODEC_DAIS) &&
		     (ch->id != BTFM_SLIM_NUM_CODEC_DAIS) &&
		     (ch->id != dai->id); ch++, i++)
			;

		if (ch->id == BTFM_SLIM_NUM_CODEC_DAIS ||
		    i == BTFM_SLIM_NUM_CODEC_DAIS) {
			BTFMSLIM_ERR("No channel allocated for dai (%d)",
				     dai->id);
			return -EINVAL;
		}
		slot[j] = ch->ch;
		if (++j < num)
			ch++;
	} while (j < num);

	return 0;
}

static const struct snd_soc_dai_ops btfmslim_dai_ops = {
	.startup = btfm_slim_dai_startup,
	.shutdown = btfm_slim_dai_shutdown,
	.hw_params = btfm_slim_dai_hw_params,
	.prepare = btfm_slim_dai_prepare,
	.set_channel_map = btfm_slim_dai_set_channel_map,
	.get_channel_map = btfm_slim_dai_get_channel_map,
};

static struct snd_soc_dai_driver btfmslim_dai[] = {
	{
		.name = "btfm_fm_slim_tx",
		.id = BTFM_FM_SLIM_TX,
		.capture = {
			.stream_name = "FM TX Capture",
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.rate_max = 48000,
			.rate_min = 48000,
			.channels_min = 1,
			.channels_max = 2,
		},
		.ops = &btfmslim_dai_ops,
	},
	{
		.name = "btfm_bt_sco_slim_tx",
		.id = BTFM_BT_SCO_SLIM_TX,
		.capture = {
			.stream_name = "SCO TX Capture",
			.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 |
				 SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000 |
				 SNDRV_PCM_RATE_88200 | SNDRV_PCM_RATE_96000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.rate_max = 96000,
			.rate_min = 8000,
			.channels_min = 1,
			.channels_max = 1,
		},
		.ops = &btfmslim_dai_ops,
	},
	{
		.name = "btfm_bt_sco_a2dp_slim_rx",
		.id = BTFM_BT_SCO_A2DP_SLIM_RX,
		.playback = {
			.stream_name = "SCO A2DP RX Playback",
			.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 |
				 SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000 |
				 SNDRV_PCM_RATE_88200 | SNDRV_PCM_RATE_96000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.rate_max = 96000,
			.rate_min = 8000,
			.channels_min = 1,
			.channels_max = 1,
		},
		.ops = &btfmslim_dai_ops,
	},
	{
		.name = "btfm_bt_split_a2dp_slim_rx",
		.id = BTFM_BT_SPLIT_A2DP_SLIM_RX,
		.playback = {
			.stream_name = "SPLIT A2DP Playback",
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.rate_max = 48000,
			.rate_min = 48000,
			.channels_min = 1,
			.channels_max = 1,
		},
		.ops = &btfmslim_dai_ops,
	},
};

static const struct snd_soc_component_driver btfmslim_codec = {
	.name = SLIM_SLAVE_COMPATIBLE_STR,
	.probe = btfm_slim_codec_probe,
};

int btfm_slim_register_codec(struct device *dev)
{
	int ret;

	ret = snd_soc_register_component(dev, &btfmslim_codec,
					 btfmslim_dai,
					 ARRAY_SIZE(btfmslim_dai));
	if (ret)
		BTFMSLIM_ERR("failed to register codec (%d)", ret);
	return ret;
}

void btfm_slim_unregister_codec(struct device *dev)
{
	snd_soc_unregister_component(dev);
}
