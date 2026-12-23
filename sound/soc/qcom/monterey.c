// SPDX-License-Identifier: GPL-2.0-only
// Oculus Quest 1 primary MI2S playback and capture

#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <sound/jack.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "common.h"
#include "qdsp6/q6afe.h"

#define MONTEREY_RATE 48000
#define MONTEREY_BCLK (MONTEREY_RATE * 2 * 16)

struct monterey {
	struct snd_soc_card card;
	struct snd_soc_jack jack;
	struct snd_soc_jack_pin hp;
	struct notifier_block speaker;
	struct snd_soc_jack_gpio detect[2];
};

/* Both sockets share an amplifier. Removing just one must not enable speakers. */
static int monterey_jack_status(void *data)
{
	struct monterey *priv = data;
	int i;

	for (i = 0; i < ARRAY_SIZE(priv->detect); i++)
		if (gpiod_get_value_cansleep(priv->detect[i].desc))
			return SND_JACK_HEADPHONE;

	return 0;
}

/* A second jack pin would create a fictitious speaker plug in ALSA. */
static int monterey_speaker_event(struct notifier_block *nb, unsigned long status, void *data)
{
	struct snd_soc_jack *jack = data;
	struct snd_soc_dapm_context *dapm = snd_soc_card_to_dapm(jack->card);

	if (status & SND_JACK_HEADPHONE)
		snd_soc_dapm_disable_pin(dapm, "SPK");
	else
		snd_soc_dapm_enable_pin(dapm, "SPK");

	return NOTIFY_OK;
}

static int monterey_jack_init(struct snd_soc_card *card)
{
	struct monterey *priv = snd_soc_card_get_drvdata(card);
	int i, ret;

	priv->hp.pin = "HP";
	priv->hp.mask = SND_JACK_HEADPHONE;
	ret = snd_soc_card_jack_new_pins(card, "Headphone Jack", SND_JACK_HEADPHONE,
					 &priv->jack, &priv->hp, 1);
	if (ret)
		return ret;

	priv->speaker.notifier_call = monterey_speaker_event;
	snd_soc_jack_notifier_register(&priv->jack, &priv->speaker);

	for (i = 0; i < ARRAY_SIZE(priv->detect); i++) {
		struct snd_soc_jack_gpio *gpio = &priv->detect[i];

		gpio->name = "hp-det";
		gpio->idx = i;
		gpio->report = SND_JACK_HEADPHONE;
		gpio->debounce_time = 150;
		gpio->data = priv;
		gpio->jack_status_check = monterey_jack_status;
	}

	return snd_soc_jack_add_gpiods(card->dev, &priv->jack,
				       ARRAY_SIZE(priv->detect), priv->detect);
}

static int monterey_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	int ret;

	ret = snd_soc_dai_set_fmt(cpu, SND_SOC_DAIFMT_BP_FP | SND_SOC_DAIFMT_I2S);
	if (ret)
		return ret;

	/* Playback and capture share one bit clock on the codec DAI. */
	if (snd_soc_dai_active(snd_soc_rtd_to_codec(rtd, 0)))
		return 0;

	return snd_soc_dai_set_sysclk(cpu, Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
				      MONTEREY_BCLK, substream->stream);
}

static void monterey_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);

	if (snd_soc_dai_active(snd_soc_rtd_to_codec(rtd, 0)))
		return;

	snd_soc_dai_set_sysclk(snd_soc_rtd_to_cpu(rtd, 0),
			       Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT, 0,
			       substream->stream);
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
	struct monterey *priv;
	int i, ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	card = &priv->card;
	snd_soc_card_set_drvdata(card, priv);
	card->late_probe = monterey_jack_init;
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
