// SPDX-License-Identifier: GPL-2.0-only
// Oculus Quest 1 primary MI2S playback

#include <linux/module.h>
#include <linux/platform_device.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "common.h"
#include "qdsp6/q6afe.h"

#define MONTEREY_RATE 48000
#define MONTEREY_BCLK (MONTEREY_RATE * 2 * 16)

static int monterey_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	int ret;

	ret = snd_soc_dai_set_fmt(cpu, SND_SOC_DAIFMT_BP_FP | SND_SOC_DAIFMT_I2S);
	if (ret)
		return ret;

	return snd_soc_dai_set_sysclk(cpu, Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
				      MONTEREY_BCLK, SNDRV_PCM_STREAM_PLAYBACK);
}

static void monterey_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);

	snd_soc_dai_set_sysclk(snd_soc_rtd_to_cpu(rtd, 0),
			       Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT, 0,
			       SNDRV_PCM_STREAM_PLAYBACK);
}

static int monterey_fixup(struct snd_soc_pcm_runtime *rtd,
			  struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);

	rate->min = rate->max = MONTEREY_RATE;
	channels->min = channels->max = 2;
	params_set_format(params, SNDRV_PCM_FORMAT_S16_LE);

	return 0;
}

static const struct snd_soc_ops monterey_ops = {
	.startup = monterey_startup,
	.shutdown = monterey_shutdown,
};

static int monterey_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct snd_soc_dai_link *link;
	struct snd_soc_card *card;
	int i, ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;

	card->dev = dev;
	card->owner = THIS_MODULE;
	card->driver_name = "Monterey";
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	for_each_card_prelinks(card, i, link) {
		if (link->no_pcm) {
			link->be_hw_params_fixup = monterey_fixup;
			link->ops = &monterey_ops;
			link->ignore_pmdown_time = 1;
		}
	}

	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id monterey_match[] = {
	{ .compatible = "oculus,monterey-sound" },
	{ }
};
MODULE_DEVICE_TABLE(of, monterey_match);

static struct platform_driver monterey_driver = {
	.probe = monterey_probe,
	.driver = {
		.name = "monterey-sound",
		.of_match_table = monterey_match,
	},
};
module_platform_driver(monterey_driver);

MODULE_DESCRIPTION("Oculus Quest 1 sound card");
MODULE_LICENSE("GPL");
