// SPDX-License-Identifier: GPL-2.0-only
/*
 * PCM devices without data for the host
 *
 * The speaker protection in the ADSP needs current and voltage from the
 * amplifiers. The vendor HAL opens a capture device to start this stream, but
 * the data stays in the ADSP.
 */

#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <sound/pcm.h>
#include <sound/soc.h>

static const struct snd_pcm_hardware q6hostless_hw = {
	.info = SNDRV_PCM_INFO_INTERLEAVED,
	.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE,
	.rates = SNDRV_PCM_RATE_8000_48000,
	.rate_min = 8000,
	.rate_max = 48000,
	.channels_min = 1,
	.channels_max = 4,
	.buffer_bytes_max = 65536,
	.period_bytes_min = 64,
	.period_bytes_max = 16384,
	.periods_min = 2,
	.periods_max = 32,
};

static int q6hostless_open(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream)
{
	return snd_soc_set_runtime_hwparams(substream, &q6hostless_hw);
}

static snd_pcm_uframes_t q6hostless_pointer(struct snd_soc_component *component,
					    struct snd_pcm_substream *substream)
{
	return 0;
}

static int q6hostless_prepare(struct snd_pcm_substream *substream, struct snd_soc_dai *dai)
{
	/* The pointer never moves, this is no overrun */
	substream->runtime->stop_threshold = substream->runtime->boundary;
	return 0;
}

static const struct snd_soc_dai_ops q6hostless_dai_ops = {
	.prepare = q6hostless_prepare,
};

static struct snd_soc_dai_driver q6hostless_dais[] = {
	{
		.name = "TERT_MI2S_TX_HOSTLESS",
		.ops = &q6hostless_dai_ops,
		.capture = {
			.stream_name = "Tertiary MI2S_TX Hostless Capture",
			.rates = SNDRV_PCM_RATE_8000_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE,
			.channels_min = 1,
			.channels_max = 4,
		},
	},
};

static const struct snd_soc_dapm_widget q6hostless_widgets[] = {
	SND_SOC_DAPM_AIF_OUT("TERT_MI2S_UL_HL", "Tertiary MI2S_TX Hostless Capture",
			     0, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_dapm_route q6hostless_routes[] = {
	{ "TERT_MI2S_UL_HL", NULL, "TERT_MI2S_TX" },
};

static const struct snd_soc_component_driver q6hostless_component = {
	.name = "q6hostless-dai",
	.probe_order = SND_SOC_COMP_ORDER_LATE,
	.use_dai_pcm_id = 1,
	.open = q6hostless_open,
	.pointer = q6hostless_pointer,
	.dapm_widgets = q6hostless_widgets,
	.num_dapm_widgets = ARRAY_SIZE(q6hostless_widgets),
	.dapm_routes = q6hostless_routes,
	.num_dapm_routes = ARRAY_SIZE(q6hostless_routes),
};

static int q6hostless_probe(struct platform_device *pdev)
{
	return devm_snd_soc_register_component(&pdev->dev, &q6hostless_component,
					       q6hostless_dais, ARRAY_SIZE(q6hostless_dais));
}

static const struct of_device_id q6hostless_of_match[] = {
	{ .compatible = "qcom,q6hostless-dais" },
	{ }
};
MODULE_DEVICE_TABLE(of, q6hostless_of_match);

static struct platform_driver q6hostless_driver = {
	.probe = q6hostless_probe,
	.driver = {
		.name = "q6hostless-dai",
		.of_match_table = q6hostless_of_match,
	},
};
module_platform_driver(q6hostless_driver);

MODULE_DESCRIPTION("Q6 PCM devices without data for the host");
MODULE_LICENSE("GPL");
