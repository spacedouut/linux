// SPDX-License-Identifier: GPL-2.0-only
/*
 * C-Media CM7104 stereo playback and capture
 * Based on the CM710x protocol by Tzung-Dar Tsai, Copyright 2017.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#define CM7104_FW		"CM710X.bin"
#define CM7104_BURST		240

#define CM7104_CMD		0x00
#define CM7104_ADDR_LO		0x01
#define CM7104_ADDR_HI		0x02
#define CM7104_DATA_LO		0x03
#define CM7104_DATA_HI		0x04

#define CM7104_REG(n)		(n)
#define CM7104_LOUT		CM7104_REG(0x01)
#define CM7104_HP_VOL		CM7104_REG(0x1a)
#define CM7104_DSP_MIX		CM7104_REG(0x1b)
#define CM7104_SPK_VOL		CM7104_REG(0x1c)
#define CM7104_MIC_VOL		CM7104_REG(0x1f)
#define CM7104_DAC_MIX		CM7104_REG(0x2a)
#define CM7104_HP_MIX		CM7104_REG(0x2b)
#define CM7104_TDM1		CM7104_REG(0x3b)
#define CM7104_TDM2		CM7104_REG(0x40)
#define CM7104_POWER		CM7104_REG(0x61)
#define CM7104_DSP_POWER	CM7104_REG(0x65)
#define CM7104_DSP_STATUS	CM7104_REG(0x66)
#define CM7104_I2S1		CM7104_REG(0x70)
#define CM7104_I2S2		CM7104_REG(0x71)
#define CM7104_CLEAR_INPUT	0x100
#define CM7104_VERSION		0x107
#define CM7104_EQ		0x108
#define CM7104_MIC_ARRAY	0x10c

struct cm7104 {
	struct regmap *control;
	struct regmap *dsp;
	struct gpio_desc *speaker;
	struct gpio_desc *headphone;
	struct gpio_desc *reset;
	struct gpio_desc *enable;
};

/* Keep the 16-bit codec registers and 32-bit DSP words in one small map. */
static unsigned int cm7104_address(unsigned int reg)
{
	if (reg < CM7104_CLEAR_INPUT)
		return 0x18020000 + 2 * reg;
	return 0x5ffc0000 + 4 * (reg - CM7104_CLEAR_INPUT);
}

/* The outer regmap lock covers the entire indirect I2C transaction. */
static int cm7104_read_word(struct regmap *control, unsigned int addr, unsigned int *val)
{
	const struct reg_sequence seq[] = {
		{ CM7104_ADDR_HI, addr >> 16 },
		{ CM7104_ADDR_LO, addr & 0xffff },
		{ CM7104_CMD, 2 },
	};
	unsigned int hi, lo;
	int ret;

	ret = regmap_multi_reg_write(control, seq, ARRAY_SIZE(seq));
	if (ret)
		return ret;
	ret = regmap_read(control, CM7104_DATA_LO, &lo);
	if (ret)
		return ret;
	ret = regmap_read(control, CM7104_DATA_HI, &hi);
	if (ret)
		return ret;

	*val = (hi << 16) | lo;
	return 0;
}

static int cm7104_read(void *context, unsigned int reg, unsigned int *val)
{
	int ret = cm7104_read_word(context, cm7104_address(reg), val);

	if (!ret && reg < CM7104_CLEAR_INPUT)
		*val &= 0xffff;
	return ret;
}

static int cm7104_write(void *context, unsigned int reg, unsigned int val)
{
	unsigned int addr = cm7104_address(reg);
	const struct reg_sequence seq[] = {
		{ CM7104_ADDR_HI, addr >> 16 },
		{ CM7104_ADDR_LO, addr & 0xffff },
		{ CM7104_DATA_HI, val >> 16 },
		{ CM7104_DATA_LO, val & 0xffff },
		{ CM7104_CMD, reg < CM7104_CLEAR_INPUT ? 1 : 3 },
	};

	return regmap_multi_reg_write(context, seq, ARRAY_SIZE(seq));
}

static const struct regmap_config cm7104_dsp_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_read = cm7104_read,
	.reg_write = cm7104_write,
	.max_register = CM7104_MIC_ARRAY,
};

static int cm7104_upload(struct spi_device *spi, u8 *tx, u32 addr, const u8 *data,
			 u32 len)
{
	struct cm7104 *cm = spi_get_drvdata(spi);
	unsigned int n, i, val;
	bool first = true;
	bool retried = false;
	int ret;

	while (len) {
		/* Bursts contain big-endian 64-bit words and a dummy byte. */
		n = min(round_down(len, 8), CM7104_BURST);
		if (!n || !IS_ALIGNED(addr, 8)) {
			n = 4;
			tx[0] = 3;
			put_unaligned_be32(get_unaligned_le32(data), tx + 5);
		} else {
			tx[0] = 5;
			for (i = 0; i < n; i += 8)
				put_unaligned_be64(get_unaligned_le64(data + i), tx + 5 + i);
		}
		put_unaligned_be32(addr, tx + 1);
		tx[5 + n] = 0;
		ret = spi_write(spi, tx, n + 6);
		if (ret)
			return ret;
		/*
		 * The first SPI burst after power-on can be lost even when
		 * the controller reports success. Check each block's first
		 * word over I2C before continuing with the DSP held in reset.
		 */
		if (first) {
			ret = cm7104_read_word(cm->control, addr, &val);
			if (ret)
				return ret;
			if (val != get_unaligned_le32(data)) {
				if (retried)
					return -EIO;
				retried = true;
				continue;
			}
			first = false;
		}
		data += n;
		addr += n;
		len -= n;
	}
	return 0;
}

/* Validate every command and memory block before touching the chip. */
static bool cm7104_valid(const struct firmware *fw)
{
	const u8 *data = fw->data;
	size_t pos;
	u32 addr, len;
	int i;

	if (fw->size < 8 || memcmp(data, "CM", 2) || !data[2] || !data[3] ||
	    get_unaligned_le32(data + 4) != 8)
		return false;

	pos = 8 + 4 * data[2];
	if (pos > fw->size)
		return false;
	for (i = 8; i < pos; i += 4)
		if (data[i] == 0xfe && get_unaligned_le16(data + i + 2) > 1000)
			return false;

	for (i = 0; i < data[3]; i++) {
		if (fw->size - pos < 8)
			return false;
		addr = get_unaligned_le32(data + pos);
		len = get_unaligned_le32(data + pos + 4);
		pos += 8;
		if (!len || !IS_ALIGNED(addr | len, 4) || len > fw->size - pos ||
		    addr > U32_MAX - len)
			return false;
		pos += len;
	}
	return fw->size - pos <= 1;
}

static int cm7104_mute(struct regmap *map, bool mute)
{
	int ret;

	ret = regmap_update_bits(map, CM7104_DSP_MIX, 0x88, mute ? 0x88 : 0);
	if (ret)
		return ret;
	return regmap_update_bits(map, CM7104_DAC_MIX, 0x2020, mute ? 0x2020 : 0);
}

static int cm7104_boot(struct spi_device *spi, struct cm7104 *cm, const struct firmware *fw)
{
	u8 *tx __free(kfree) = NULL;
	const u8 *p;
	unsigned int val, len;
	int i, ret;

	if (!cm7104_valid(fw))
		return -EINVAL;

	ret = regmap_read(cm->control, 0xff, &val);
	if (ret)
		return dev_err_probe(&spi->dev, ret, "Codec ID read failed\n");
	if (val != 0x6327)
		return dev_err_probe(&spi->dev, -ENODEV, "Unexpected codec ID %#x\n", val);
	p = fw->data + 8;
	tx = kmalloc(CM7104_BURST + 6, GFP_KERNEL);
	if (!tx)
		return -ENOMEM;

	for (i = 0; i < fw->data[2]; i++, p += 4) {
		val = get_unaligned_le16(p + 2);
		if (*p == 0xfe) {
			fsleep(val * 1000);
			continue;
		}
		ret = regmap_write(cm->control, *p, val);
		if (ret)
			return dev_err_probe(&spi->dev, ret, "Codec command %d (reg %#x) failed\n",
					     i, *p);
	}

	ret = cm7104_mute(cm->dsp, true);
	if (ret)
		return dev_err_probe(&spi->dev, ret, "Failed to mute codec DSP\n");
	ret = regmap_read_poll_timeout(cm->dsp, CM7104_DSP_STATUS, val,
				       val == 0x3ff, 10000, 1000000);
	if (ret)
		return dev_err_probe(&spi->dev, ret, "DSP power status %#x\n", val);

	for (i = 0; i < fw->data[3]; i++) {
		len = get_unaligned_le32(p + 4);
		ret = cm7104_upload(spi, tx, get_unaligned_le32(p), p + 8, len);
		if (ret)
			return dev_err_probe(&spi->dev, ret, "SPI block %d failed\n", i);
		p += len + 8;
	}

	usleep_range(1000, 1500);
	ret = regmap_write(cm->dsp, CM7104_DSP_POWER, 0x07fe);
	if (ret)
		return ret;

	msleep(20);
	ret = regmap_read_poll_timeout(cm->dsp, CM7104_VERSION, val,
				       val && val != U32_MAX, 10000, 500000);
	if (ret)
		return ret;
	dev_info(&spi->dev, "DSP firmware %#x\n", val);
	ret = regmap_update_bits(cm->dsp, CM7104_SPK_VOL, 0x8080, 0x8080);
	if (ret)
		return ret;
	ret = regmap_update_bits(cm->dsp, CM7104_MIC_VOL, 0x8080, 0x8080);
	if (ret)
		return ret;
	ret = regmap_update_bits(cm->dsp, CM7104_HP_MIX, 0x2020, 0x2020);
	if (ret)
		return ret;
	ret = regmap_update_bits(cm->dsp, CM7104_LOUT, 0xa000, 0xa000);
	if (ret)
		return ret;
	return regmap_write(cm->dsp, CM7104_EQ, 1);
}

static int cm7104_hw_params(struct snd_pcm_substream *substream,
			    struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(dai->component);
	int ret;

	/* The input is 16-bit stereo. The amplifier link uses 24-bit slots. */
	ret = regmap_update_bits(cm->dsp, CM7104_I2S1, 0xc, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(cm->dsp, CM7104_TDM1, 0x300, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(cm->dsp, CM7104_I2S2, 0xc, 8);
	if (ret)
		return ret;
	ret = regmap_update_bits(cm->dsp, CM7104_TDM2, 0x300, 0x300);
	if (ret)
		return ret;
	return regmap_write(cm->dsp, CM7104_CLEAR_INPUT, BIT(31));
}

static int cm7104_amp_event(struct snd_soc_dapm_widget *w,
			    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);
	bool hp = w->reg == SND_SOC_NOPM;
	struct gpio_desc *amp = hp ? cm->headphone : cm->speaker;
	unsigned int reg = hp ? CM7104_HP_MIX : CM7104_SPK_VOL;
	unsigned int mask = hp ? 0x2020 : 0x8080;
	int ret;

	if (event == SND_SOC_DAPM_POST_PMU) {
		/* Allow the serial clock to settle before enabling the output. */
		msleep(50);
		if (hp) {
			ret = regmap_update_bits(cm->dsp, CM7104_LOUT, 0xa000, 0);
			if (ret)
				return ret;
		}
		ret = cm7104_mute(cm->dsp, false);
		if (ret)
			return ret;
		ret = regmap_update_bits(cm->dsp, reg, mask, 0);
		if (ret)
			return ret;
		gpiod_set_value_cansleep(amp, 1);
		return 0;
	}

	gpiod_set_value_cansleep(amp, 0);
	ret = regmap_update_bits(cm->dsp, reg, mask, mask);
	if (ret)
		return ret;
	if (hp) {
		ret = regmap_update_bits(cm->dsp, CM7104_LOUT, 0xa000, 0xa000);
		if (ret)
			return ret;
	}
	return cm7104_mute(cm->dsp, true);
}

static const DECLARE_TLV_DB_SCALE(cm7104_gain, -1725, 75, 0);

static const DECLARE_TLV_DB_SCALE(cm7104_hp_gain, -6525, 75, 0);

static const struct snd_kcontrol_new cm7104_controls[] = {
	SOC_DOUBLE_TLV("Headphone Playback Volume", CM7104_HP_VOL, 9, 1, 87, 0, cm7104_hp_gain),
	SOC_DOUBLE_TLV("Mic Capture Volume", CM7104_MIC_VOL, 9, 1, 31, 0, cm7104_gain),
	SOC_DOUBLE("Mic Capture Switch", CM7104_MIC_VOL, 15, 7, 1, 1),
	SOC_SINGLE("Mic Array Switch", CM7104_MIC_ARRAY, 0, 1, 0),
	SOC_DOUBLE_TLV("Speaker Playback Volume", CM7104_SPK_VOL, 9, 1, 31, 0, cm7104_gain),
};

static const struct snd_kcontrol_new cm7104_spk_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0);

static const struct snd_kcontrol_new cm7104_hp_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0);

static const struct snd_soc_dapm_widget cm7104_widgets[] = {
	SND_SOC_DAPM_AIF_IN("AIF1RX", "AIF1 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_SWITCH("Speaker", SND_SOC_NOPM, 0, 0, &cm7104_spk_switch),
	SND_SOC_DAPM_OUT_DRV_E("Speaker Amp", CM7104_POWER, 14, 0, NULL, 0,
			       cm7104_amp_event, SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("SPK"),
	SND_SOC_DAPM_SWITCH("Headphone", SND_SOC_NOPM, 0, 0, &cm7104_hp_switch),
	SND_SOC_DAPM_OUT_DRV_E("Headphone Amp", SND_SOC_NOPM, 0, 0, NULL, 0,
			       cm7104_amp_event, SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("HP"),
	SND_SOC_DAPM_INPUT("MIC"),
	SND_SOC_DAPM_AIF_OUT("AIF1TX", "AIF1 Capture", 0, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_dapm_route cm7104_routes[] = {
	{ "Speaker", "Switch", "AIF1RX" },
	{ "Speaker Amp", NULL, "Speaker" },
	{ "SPK", NULL, "Speaker Amp" },
	{ "Headphone", "Switch", "AIF1RX" },
	{ "Headphone Amp", NULL, "Headphone" },
	{ "HP", NULL, "Headphone Amp" },
	{ "AIF1TX", NULL, "MIC" },
};

static const struct snd_soc_component_driver cm7104_component = {
	.controls = cm7104_controls,
	.num_controls = ARRAY_SIZE(cm7104_controls),
	.dapm_widgets = cm7104_widgets,
	.num_dapm_widgets = ARRAY_SIZE(cm7104_widgets),
	.dapm_routes = cm7104_routes,
	.num_dapm_routes = ARRAY_SIZE(cm7104_routes),
};

static const struct snd_soc_dai_ops cm7104_ops = {
	.hw_params = cm7104_hw_params,
};

static struct snd_soc_dai_driver cm7104_dai = {
	.name = "cm7104-aif1",
	.playback = {
		.stream_name = "AIF1 Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.capture = {
		.stream_name = "AIF1 Capture",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops = &cm7104_ops,
};

static void cm7104_power_on(struct cm7104 *cm)
{
	gpiod_set_value_cansleep(cm->enable, 1);
	msleep(20);
	gpiod_set_value_cansleep(cm->reset, 0);
	msleep(50);
}

static void cm7104_power_off(void *data)
{
	struct cm7104 *cm = data;

	gpiod_set_value_cansleep(cm->speaker, 0);
	gpiod_set_value_cansleep(cm->headphone, 0);
	gpiod_set_value_cansleep(cm->reset, 1);
	gpiod_set_value_cansleep(cm->enable, 0);
}

static struct regmap *cm7104_get_control(struct device *dev)
{
	struct device_node *node __free(device_node) =
		of_parse_phandle(dev->of_node, "cmedia,control", 0);
	struct i2c_client *client;
	struct regmap *map = ERR_PTR(-EPROBE_DEFER);

	if (!of_device_is_compatible(node, "cmedia,cm7104-control"))
		return ERR_PTR(-EINVAL);

	client = of_find_i2c_device_by_node(node);
	if (!client)
		return ERR_PTR(-EPROBE_DEFER);

	if (device_link_add(dev, &client->dev, DL_FLAG_AUTOREMOVE_CONSUMER) &&
	    device_is_bound(&client->dev))
		map = dev_get_regmap(&client->dev, NULL);
	put_device(&client->dev);
	return map ?: ERR_PTR(-ENODEV);
}

static int cm7104_probe(struct spi_device *spi)
{
	static const char * const supplies[] = { "dvdd", "avdd", "amic" };
	struct device *dev = &spi->dev;
	const struct firmware *fw;
	struct cm7104 *cm;
	struct clk *clk;
	int ret;

	cm = devm_kzalloc(dev, sizeof(*cm), GFP_KERNEL);
	if (!cm)
		return -ENOMEM;
	spi_set_drvdata(spi, cm);
	cm->control = cm7104_get_control(dev);
	if (IS_ERR(cm->control))
		return dev_err_probe(dev, PTR_ERR(cm->control), "I2C control unavailable\n");
	cm->dsp = devm_regmap_init(dev, NULL, cm->control, &cm7104_dsp_config);
	if (IS_ERR(cm->dsp))
		return PTR_ERR(cm->dsp);

	cm->speaker = devm_gpiod_get(dev, "speaker", GPIOD_OUT_LOW);
	if (IS_ERR(cm->speaker))
		return PTR_ERR(cm->speaker);
	cm->headphone = devm_gpiod_get(dev, "headphone", GPIOD_OUT_LOW);
	if (IS_ERR(cm->headphone))
		return PTR_ERR(cm->headphone);
	cm->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(cm->reset))
		return PTR_ERR(cm->reset);
	cm->enable = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(cm->enable))
		return PTR_ERR(cm->enable);

	ret = devm_regulator_bulk_get_enable(dev, ARRAY_SIZE(supplies), supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Missing supplies\n");
	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "Missing reference clock\n");
	ret = devm_add_action_or_reset(dev, cm7104_power_off, cm);
	if (ret)
		return ret;

	cm7104_power_on(cm);

	ret = request_firmware(&fw, CM7104_FW, dev);
	if (ret)
		return ret;
	ret = cm7104_boot(spi, cm, fw);
	release_firmware(fw);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot start codec DSP\n");

	return devm_snd_soc_register_component(dev, &cm7104_component, &cm7104_dai, 1);
}

static void cm7104_shutdown(struct spi_device *spi)
{
	cm7104_power_off(spi_get_drvdata(spi));
}

static const struct of_device_id cm7104_match[] = {
	{ .compatible = "cmedia,cm7104" },
	{ }
};
MODULE_DEVICE_TABLE(of, cm7104_match);

static const struct spi_device_id cm7104_ids[] = {
	{ "cm7104" },
	{ }
};
MODULE_DEVICE_TABLE(spi, cm7104_ids);

static struct spi_driver cm7104_driver = {
	.driver = {
		.name = "cm7104",
		.of_match_table = cm7104_match,
	},
	.probe = cm7104_probe,
	.shutdown = cm7104_shutdown,
	.id_table = cm7104_ids,
};

static int cm7104_control_probe(struct i2c_client *client)
{
	static const struct regmap_config config = {
		.reg_bits = 8,
		.val_bits = 16,
	};

	return PTR_ERR_OR_ZERO(devm_regmap_init_i2c(client, &config));
}

static const struct of_device_id cm7104_control_match[] = {
	{ .compatible = "cmedia,cm7104-control" },
	{ }
};
MODULE_DEVICE_TABLE(of, cm7104_control_match);

static struct i2c_driver cm7104_control_driver = {
	.driver = {
		.name = "cm7104-control",
		.of_match_table = cm7104_control_match,
	},
	.probe = cm7104_control_probe,
};

static int __init cm7104_init(void)
{
	int ret;

	ret = i2c_add_driver(&cm7104_control_driver);
	if (ret)
		return ret;
	ret = spi_register_driver(&cm7104_driver);
	if (ret)
		i2c_del_driver(&cm7104_control_driver);
	return ret;
}
module_init(cm7104_init);

static void __exit cm7104_exit(void)
{
	spi_unregister_driver(&cm7104_driver);
	i2c_del_driver(&cm7104_control_driver);
}
module_exit(cm7104_exit);

MODULE_FIRMWARE(CM7104_FW);
MODULE_DESCRIPTION("C-Media CM7104 audio codec");
MODULE_LICENSE("GPL");
