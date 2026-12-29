// SPDX-License-Identifier: GPL-2.0-only
// C-Media CM7104 with I2C register access and an SPI firmware port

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
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "cm7104.h"

#define CM_FW			"CM710X.bin"
#define CM_BURST		240
#define CM_REG(n)		(0x18020000 + 2 * (n))
#define CM_LINE_OUT		CM_REG(0x01)
#define CM_HP_GAIN		CM_REG(0x1a)
#define CM_DSP_MIX		CM_REG(0x1b)
#define CM_SPK_GAIN		CM_REG(0x1c)
#define CM_MIC_GAIN		CM_REG(0x1f)
#define CM_INPUT_MIX		CM_REG(0x29)
#define CM_DAC_MIX		CM_REG(0x2a)
#define CM_HP_MIX		CM_REG(0x2b)
#define CM_TDM1			CM_REG(0x3b)
#define CM_TDM2			CM_REG(0x40)
#define CM_POWER		CM_REG(0x61)
#define CM_PWR_I2S1		BIT(15)
#define CM_PWR_I2S2		BIT(14)
#define CM_PWR_DAC2		BIT(11)
#define CM_DSP_START		CM_REG(0x65)
#define CM_DSP_STATUS		CM_REG(0x66)
#define CM_I2S1			CM_REG(0x70)
#define CM_I2S2			CM_REG(0x71)
#define CM_ASRC3		CM_REG(0x85)
#define CM_ASRC5		CM_REG(0x87)
#define CM_AIF1_INPUT		0x4042
#define CM_AIF1_ASRC3		0x1011
#define CM_AIF1_ASRC5		0x2100
#define CM_CLEAR		0x5ffc0000
#define CM_VERSION		0x5ffc001c
#define CM_EQ			0x5ffc0020
#define CM_ARRAY		0x5ffc0030
#define CM_EQ_BANDS		0x5ffc0038

struct cm7104 {
	struct spi_device *spi;
	struct regmap *i2c;
	struct clk *mclk;
	struct regulator_bulk_data supplies[3];
	struct gpio_desc *reset;
	struct gpio_desc *enable;
	const struct firmware *fw;
	struct mutex lock; /* DSP mailbox, power and route changes */
	bool ready;
	bool clear_pending;
	u8 hp_volume[2];
	u8 spk_volume[2];
	u8 eq_band[20];
	u8 eq_pre_gain;
	bool eq_enabled;
	u8 aif1_width;
	u8 tx[CM_BURST + 6] __aligned(ARCH_DMA_MINALIGN);
};

/* The shipping image ends in a single byte balancing the 8-bit sum. */
static bool cm_check_image(const u8 *data, size_t size)
{
	static const struct {
		u32 start, limit;
	} banks[] = {
		{ 0x50000000, 0x50003e40 },
		{ 0x5ffc0000, 0x5ffc00a0 },
		{ 0x5ffe0000, 0x5fff317c },
		{ 0x60000000, 0x600050a0 },
	};
	size_t i, pos;
	u8 sum = 0;

	if (size < 9 || memcmp(data, "CM", 2) || data[2] != 238 ||
	    data[3] != ARRAY_SIZE(banks) || get_unaligned_le32(data + 4) != 8)
		return false;

	pos = 8 + 4 * data[2];
	if (pos >= size)
		return false;
	for (i = 8; i < pos; i += 4)
		if (data[i + 1] || (data[i] == 0xfe && get_unaligned_le16(data + i + 2) > 20))
			return false;

	for (i = 0; i < ARRAY_SIZE(banks); i++) {
		u32 len;

		if (size - pos < 8 || get_unaligned_le32(data + pos) != banks[i].start)
			return false;
		len = get_unaligned_le32(data + pos + 4);
		pos += 8;
		if (len != banks[i].limit - banks[i].start || len > size - pos)
			return false;
		pos += len;
	}

	if (size - pos != 1)
		return false;
	for (i = 0; i < size; i++)
		sum += data[i];
	return !sum;
}

/* DSP mode uses an address pair, a data pair and a command strobe. */
static int cm_read(struct cm7104 *cm, u32 addr, u32 *value)
{
	const struct reg_sequence request[] = {
		{ 2, addr >> 16 }, { 1, addr & 0xffff }, { 0, 2 },
	};
	unsigned int lo, hi;
	int ret;

	ret = regmap_multi_reg_write(cm->i2c, request, ARRAY_SIZE(request));
	if (ret)
		return ret;
	ret = regmap_read(cm->i2c, 3, &lo);
	if (ret)
		return ret;
	ret = regmap_read(cm->i2c, 4, &hi);
	if (ret)
		return ret;

	*value = (hi << 16) | lo;
	return 0;
}

static int cm_write(struct cm7104 *cm, u32 addr, u32 value)
{
	const struct reg_sequence request[] = {
		{ 2, addr >> 16 }, { 1, addr & 0xffff },
		{ 4, value >> 16 }, { 3, value & 0xffff },
		{ 0, addr < CM_CLEAR ? 1 : 3 },
	};

	return regmap_multi_reg_write(cm->i2c, request, ARRAY_SIZE(request));
}

static int cm_update(struct cm7104 *cm, u32 addr, u16 mask, u16 value)
{
	u32 old;
	int ret;

	ret = cm_read(cm, addr, &old);
	if (ret)
		return ret;
	return cm_write(cm, addr, ((u16)old & ~mask) | value);
}

/* All accepted regions start on 8-byte boundaries with at most a 4-byte tail. */
static unsigned int cm_packet(u8 *tx, u32 addr, const u8 *data, u32 left)
{
	unsigned int n = left == 4 ? 4 : min(left & ~7U, CM_BURST);
	unsigned int width = min(n, 8U);
	unsigned int i;

	tx[0] = n == 4 ? 3 : 5;
	put_unaligned_be32(addr, tx + 1);
	for (i = 0; i < n; i++)
		tx[5 + i] = data[i ^ (width - 1)];
	tx[5 + n] = 0;
	return n;
}

static int cm_download(struct cm7104 *cm, u32 addr, const u8 *data, u32 size)
{
	unsigned int n, done = 0;
	u32 check;
	int ret, attempt;

	while (done < size) {
		n = cm_packet(cm->tx, addr + done, data + done, size - done);
		/* The first burst can be lost after reset despite SPI success. */
		for (attempt = 0; attempt < 2; attempt++) {
			ret = spi_write(cm->spi, cm->tx, n + 6);
			if (ret || done)
				break;
			ret = cm_read(cm, addr, &check);
			if (ret || check == get_unaligned_le32(data))
				break;
			ret = -EIO;
		}
		if (ret)
			return ret;
		done += n;
	}
	return 0;
}

/* Reset invalidates the programmed width, even if the request is unchanged. */
static int cm_configure_aif1(struct cm7104 *cm, bool wide)
{
	u16 word = wide ? 0x0008 : 0;
	u16 slot = wide ? 0x0300 : 0;
	u8 width = wide ? 24 : 16;
	bool program = !cm->ready || cm->aif1_width != width;
	u32 value;
	int ret;

	cm->aif1_width = 0;
	if (program) {
		ret = cm_update(cm, CM_I2S1, 0x000c, word);
		if (ret)
			return ret;
		ret = cm_update(cm, CM_TDM1, 0x0300, slot);
		if (ret)
			return ret;
	}

	/* Check the hardware even on a same-width reopen after DSP reset. */
	ret = cm_read(cm, CM_I2S1, &value);
	if (ret)
		return ret;
	if ((value & 0x000c) != word)
		return -EIO;
	ret = cm_read(cm, CM_TDM1, &value);
	if (ret)
		return ret;
	if ((value & 0x0300) != slot)
		return -EIO;

	cm->aif1_width = width;
	return 0;
}

/* Program the codec before the board starts the shared bit clock. */
int cm7104_set_aif1_width(struct snd_soc_component *component, bool wide)
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);
	int ret;

	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	ret = cm_configure_aif1(cm, wide);
	cm->clear_pending = !ret;
	return ret;
}
EXPORT_SYMBOL_GPL(cm7104_set_aif1_width);

/* Check both channels before releasing either the mixers or the mic. */
static int cm_check_gain(struct cm7104 *cm, u32 addr, u16 expected)
{
	u32 value;
	int ret;

	ret = cm_read(cm, addr, &value);
	if (ret)
		return ret;
	return (value & 0xfefe) == expected ? 0 : -EIO;
}

/* Shared packed-stereo primitive: caller holds cm->lock.  The mask keeps
 * unrelated bits, including the speaker mute bits, unchanged. */
static int cm_gain_read(struct cm7104 *cm, u32 addr, u16 mask, u8 volume[2])
{
	u32 value;
	int ret = cm_read(cm, addr, &value);

	if (ret)
		return ret;
	value &= mask;
	volume[0] = value >> 9;
	volume[1] = (value & 0xff) >> 1;
	return 0;
}

static int cm_gain_write(struct cm7104 *cm, u32 addr, u16 mask,
			 const u8 volume[2])
{
	u8 actual[2];
	int ret;

	ret = cm_update(cm, addr, mask, volume[0] << 9 | volume[1] << 1);
	if (ret)
		return ret;
	ret = cm_gain_read(cm, addr, mask, actual);
	if (ret)
		return ret;
	return memcmp(actual, volume, sizeof(actual)) ? -EIO : 0;
}

int cm7104_get_headphone_volume(struct snd_soc_component *component, u8 volume[2])
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);
	int ret;

	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	ret = cm_gain_read(cm, CM_HP_GAIN, 0xfefe, volume);
	if (ret)
		return ret;
	return volume[0] > 87 || volume[1] > 87 ? -EIO : 0;
}
EXPORT_SYMBOL_GPL(cm7104_get_headphone_volume);

int cm7104_set_headphone_volume(struct snd_soc_component *component, const u8 volume[2])
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);
	int ret;

	if (volume[0] > 87 || volume[1] > 87)
		return -EINVAL;
	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	ret = cm_gain_write(cm, CM_HP_GAIN, 0xfefe, volume);
	if (!ret)
		memcpy(cm->hp_volume, volume, sizeof(cm->hp_volume));
	return ret;
}
EXPORT_SYMBOL_GPL(cm7104_set_headphone_volume);

int cm7104_get_speaker_volume(struct snd_soc_component *component, u8 volume[2])
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);
	int ret;

	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	ret = cm_gain_read(cm, CM_SPK_GAIN, 0x3e3e, volume);
	if (ret)
		return ret;
	return volume[0] > 31 || volume[1] > 31 ? -EIO : 0;
}
EXPORT_SYMBOL_GPL(cm7104_get_speaker_volume);

int cm7104_set_speaker_volume(struct snd_soc_component *component, const u8 volume[2])
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);
	int ret;

	if (volume[0] > 31 || volume[1] > 31)
		return -EINVAL;
	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	ret = cm_gain_write(cm, CM_SPK_GAIN, 0x3e3e, volume);
	if (!ret)
		memcpy(cm->spk_volume, volume, sizeof(cm->spk_volume));
	return ret;
}
EXPORT_SYMBOL_GPL(cm7104_set_speaker_volume);

/* Caller holds cm->lock. The mailbox write is a command, not an ACK. */
static int cm_eq_band_write(struct cm7104 *cm, unsigned int index, u8 value,
			    u8 pre_gain, bool enabled)
{
	u32 word, gain = (value - 20) & 0xff;
	unsigned int shift = (index & 3) * 8;
	int ret;

	ret = cm_read(cm, CM_EQ_BANDS + (index & ~3), &word);
	if (ret)
		return ret;
	word = (word & ~(0xffU << shift)) | gain << shift;
	ret = cm_write(cm, CM_EQ_BANDS + (index & ~3), word);
	if (ret)
		return ret;
	return cm_write(cm, CM_EQ, (index << 3) | (gain << 8) | 0x06 |
			 enabled | 0x10000 | ((12 - pre_gain) << 17));
}

static int cm_eq_pre_write(struct cm7104 *cm, u8 value, bool enabled)
{
	return cm_write(cm, CM_EQ, (0x1f << 3) | 0x06 | enabled |
			 ((12 - value) << 17));
}

/* Index 0 is switch, 1 is pre-gain, 2..21 are bands. */
int cm7104_get_eq(struct snd_soc_component *component, unsigned int index, u8 *value)
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);

	if (index > 21)
		return -EINVAL;
	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	*value = index == 0 ? cm->eq_enabled : index == 1 ? cm->eq_pre_gain :
		 cm->eq_band[index - 2];
	return 0;
}
EXPORT_SYMBOL_GPL(cm7104_get_eq);

int cm7104_set_eq(struct snd_soc_component *component, unsigned int index, u8 value)
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);
	int ret;

	if (index > 21 || value > (index == 0 ? 1 : index == 1 ? 12 : 40))
		return -EINVAL;
	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	if (!index)
		ret = cm_write(cm, CM_EQ, value);
	else if (index == 1)
		ret = cm_eq_pre_write(cm, value, cm->eq_enabled);
	else
		ret = cm_eq_band_write(cm, index - 2, value, cm->eq_pre_gain,
				       cm->eq_enabled);
	if (!ret) {
		if (!index)
			cm->eq_enabled = value;
		else if (index == 1)
			cm->eq_pre_gain = value;
		else
			cm->eq_band[index - 2] = value;
	}
	return ret;
}
EXPORT_SYMBOL_GPL(cm7104_set_eq);

static int cm_eq_replay(struct cm7104 *cm)
{
	int i, ret;

	ret = cm_write(cm, CM_EQ, 0);
	if (ret)
		return ret;
	for (i = 0; i < 20; i++) {
		ret = cm_eq_band_write(cm, i, cm->eq_band[i], cm->eq_pre_gain, false);
		if (ret)
			return ret;
	}
	ret = cm_eq_pre_write(cm, cm->eq_pre_gain, false);
	if (ret)
		return ret;
	return cm_write(cm, CM_EQ, cm->eq_enabled);
}

/* Check the programmed route before the machine enables either amplifier. */
static int cm_check_output(struct cm7104 *cm, enum cm7104_output output)
{
	bool speaker = output == CM7104_SPEAKER;
	bool hp = output == CM7104_HEADPHONE;
	bool off = output == CM7104_OFF;
	u16 power = (off ? 0 : CM_PWR_I2S1) | (hp ? CM_PWR_DAC2 : 0);
	const struct {
		u32 addr;
		u16 mask;
		u16 value;
	} checks[] = {
		{ CM_HP_MIX, 0xaaaa, hp ? 0x8a8a : 0xaaaa },
		{ CM_LINE_OUT, 0xa000, hp ? 0 : 0xa000 },
		{ CM_DSP_MIX, 0x0088, off ? 0x0088 : 0 },
		{ CM_DAC_MIX, 0x2020, off ? 0x2020 : 0 },
		{ CM_SPK_GAIN, 0x8080, speaker ? 0 : 0x8080 },
		{ CM_POWER, power | CM_PWR_I2S2, power | (speaker ? CM_PWR_I2S2 : 0) },
		{ CM_INPUT_MIX, 0xc0c3, CM_AIF1_INPUT },
		{ CM_ASRC3, 0xffff, CM_AIF1_ASRC3 },
		{ CM_ASRC5, 0xffff, CM_AIF1_ASRC5 },
	};
	unsigned int i;
	u32 value;
	int ret;

	for (i = 0; i < ARRAY_SIZE(checks); i++) {
		ret = cm_read(cm, checks[i].addr, &value);
		if (ret)
			return ret;
		if ((value & checks[i].mask) != checks[i].value)
			return -EIO;
	}
	return 0;
}

static int cm_mix(struct cm7104 *cm, bool mute)
{
	int ret;

	ret = cm_update(cm, CM_DSP_MIX, 0x0088, mute ? 0x0088 : 0);
	if (ret)
		return ret;
	return cm_update(cm, CM_DAC_MIX, 0x2020, mute ? 0x2020 : 0);
}

static int cm_output(struct cm7104 *cm, enum cm7104_output output)
{
	bool speaker = output == CM7104_SPEAKER;
	bool hp = output == CM7104_HEADPHONE;
	int ret;

	ret = cm_mix(cm, true);
	if (ret)
		return ret;
	/*
	 * The speaker curve must never feed either headphone socket.
	 * Keep the requested switch for the next automatic return to speaker.
	 */
	if (cm->eq_enabled) {
		ret = cm_write(cm, CM_EQ, speaker);
		if (ret)
			return ret;
	}
	ret = cm_update(cm, CM_SPK_GAIN, 0x8080, speaker ? 0 : 0x8080);
	if (ret)
		return ret;
	ret = cm_update(cm, CM_POWER, CM_PWR_I2S2, speaker ? CM_PWR_I2S2 : 0);
	if (ret)
		return ret;
	ret = cm_update(cm, CM_LINE_OUT, 0xa000, hp ? 0 : 0xa000);
	if (ret)
		return ret;
	/* Mute crossfeeds and DAC1 without changing any attenuation bits. */
	ret = cm_update(cm, CM_HP_MIX, 0xaaaa, hp ? 0x8a8a : 0xaaaa);
	if (ret)
		return ret;
	if (output == CM7104_OFF)
		return cm_check_output(cm, output);
	ret = cm_check_gain(cm, speaker ? CM_SPK_GAIN : CM_HP_GAIN,
			    speaker ? cm->spk_volume[0] << 9 | cm->spk_volume[1] << 1 :
			    cm->hp_volume[0] << 9 | cm->hp_volume[1] << 1);
	if (ret)
		return ret;
	ret = cm_mix(cm, false);
	if (ret)
		return ret;
	return cm_check_output(cm, output);
}

int cm7104_set_output(struct snd_soc_component *component, enum cm7104_output output)
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);

	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	return cm_output(cm, output);
}
EXPORT_SYMBOL_GPL(cm7104_set_output);

/* Five-bit stereo gain fields. Keep the two mute bits independent. */
static int cm_mic_volume(struct cm7104 *cm, const u8 volume[2], bool mute,
			 bool change_mute)
{
	u16 gain = volume[0] << 9 | volume[1] << 1;
	u16 value = gain | (mute ? 0x8080 : 0);
	int ret;

	if (volume[0] > 31 || volume[1] > 31)
		return -EINVAL;
	if (change_mute)
		ret = cm_update(cm, CM_MIC_GAIN, 0xfefe, value);
	else
		ret = cm_update(cm, CM_MIC_GAIN, 0x3e3e, gain);
	if (ret)
		return ret;
	return cm_check_gain(cm, CM_MIC_GAIN, value);
}

/* A live level change must not restart the DSP microphone array. */
int cm7104_set_mic_volume(struct snd_soc_component *component, const u8 volume[2],
			  bool active)
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);

	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	return cm_mic_volume(cm, volume, !active, false);
}
EXPORT_SYMBOL_GPL(cm7104_set_mic_volume);

int cm7104_set_capture(struct snd_soc_component *component, bool enable,
		       bool array, const u8 volume[2])
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);
	int ret;

	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	ret = cm_mic_volume(cm, volume, true, true);
	if (ret)
		return ret;
	ret = cm_write(cm, CM_ARRAY, enable && array);
	if (ret || !enable)
		return ret;
	return cm_mic_volume(cm, volume, false, true);
}
EXPORT_SYMBOL_GPL(cm7104_set_capture);

static int cm_boot(struct cm7104 *cm)
{
	static const struct {
		u32 addr;
		u16 mask, value;
	} setup[] = {
		/* The internal amplifier interface is always 24-bit. */
		{ CM_I2S2, 0x000c, 8 }, { CM_TDM2, 0x0300, 0x0300 },
		/* Select AIF1 playback while the DSP and DAC mixers are muted. */
		{ CM_INPUT_MIX, 0xc0c3, CM_AIF1_INPUT },
		{ CM_ASRC3, 0xffff, CM_AIF1_ASRC3 },
		{ CM_ASRC5, 0xffff, CM_AIF1_ASRC5 },
		/* Start at minimum gain with capture and both outputs muted. */
		{ CM_SPK_GAIN, 0xfefe, 0x8080 }, { CM_HP_GAIN, 0xfefe, 0 },
		{ CM_MIC_GAIN, 0xfefe, 0x8080 },
	};
	const u8 *data = cm->fw->data;
	const u8 *p = data + 8;
	unsigned int i, id;
	u32 value;
	int ret;

	ret = regmap_read(cm->i2c, 0xff, &id);
	if (ret)
		return ret;
	if (id != 0x6327)
		return -ENODEV;

	for (i = 0; i < data[2]; i++, p += 4) {
		value = get_unaligned_le16(p + 2);
		if (*p == 0xfe) {
			usleep_range(value * 1000, value * 1000 + 500);
			continue;
		}
		ret = regmap_write(cm->i2c, *p, value);
		if (ret)
			return ret;
	}

	ret = cm_mix(cm, true);
	if (ret)
		return ret;
	for (i = 0; i < 1000; i++) {
		ret = cm_read(cm, CM_DSP_STATUS, &value);
		if (ret)
			return ret;
		if ((u16)value == 0x03ff)
			break;
		usleep_range(10000, 15000);
	}
	if (i == 1000)
		return -ETIMEDOUT;

	for (i = 0; i < data[3]; i++) {
		u32 n = get_unaligned_le32(p + 4);

		ret = cm_download(cm, get_unaligned_le32(p), p + 8, n);
		if (ret)
			return ret;
		p += n + 8;
	}

	usleep_range(1000, 1500);
	ret = cm_write(cm, CM_DSP_START, 0x07fe);
	if (ret)
		return ret;
	usleep_range(1000, 1500);
	msleep(20);
	for (i = 0; i < 50; i++) {
		ret = cm_read(cm, CM_VERSION, &value);
		if (ret)
			return ret;
		if (value && value != U32_MAX)
			break;
		usleep_range(10000, 15000);
	}
	if (i == 50)
		return -ETIMEDOUT;
	dev_info(&cm->spi->dev, "CM7104 DSP firmware %#x\n", value);

	ret = cm_configure_aif1(cm, cm->aif1_width == 24);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(setup); i++) {
		ret = cm_update(cm, setup[i].addr, setup[i].mask, setup[i].value);
		if (ret)
			return ret;
	}
	/* Replay only the last verified request, before any output is enabled. */
	ret = cm_gain_write(cm, CM_HP_GAIN, 0xfefe, cm->hp_volume);
	if (ret)
		return ret;
	/* Keep speaker mutes asserted while restoring its verified gain. */
	ret = cm_update(cm, CM_SPK_GAIN, 0x8080, 0x8080);
	if (ret)
		return ret;
	ret = cm_gain_write(cm, CM_SPK_GAIN, 0x3e3e, cm->spk_volume);
	if (ret)
		return ret;
	ret = cm_write(cm, CM_ARRAY, 0);
	if (ret)
		return ret;
	ret = cm_eq_replay(cm);
	if (ret)
		return ret;
	ret = cm_write(cm, CM_CLEAR, BIT(31));
	if (ret)
		return ret;
	ret = cm_output(cm, CM7104_OFF);
	if (ret)
		return ret;

	/* A reset invalidates the previous capture mute. Check both channels. */
	return cm_check_gain(cm, CM_MIC_GAIN, 0x8080);
}

static void cm_power_off(struct cm7104 *cm)
{
	int i;

	if (!cm->ready)
		return;
	cm->ready = false;
	gpiod_set_value_cansleep(cm->reset, 1);
	gpiod_set_value_cansleep(cm->enable, 0);
	clk_disable_unprepare(cm->mclk);
	for (i = ARRAY_SIZE(cm->supplies) - 1; i >= 0; i--)
		regulator_disable(cm->supplies[i].consumer);
}

/* The machine has disconnected both amplifiers after a capture fault. */
void cm7104_power_off(struct snd_soc_component *component)
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(component);

	guard(mutex)(&cm->lock);
	cm_power_off(cm);
}
EXPORT_SYMBOL_GPL(cm7104_power_off);

static int cm_resume(struct device *dev)
{
	struct cm7104 *cm = dev_get_drvdata(dev);
	unsigned int i;
	int ret;

	guard(mutex)(&cm->lock);
	if (cm->ready)
		return 0;
	for (i = 0; i < ARRAY_SIZE(cm->supplies); i++) {
		ret = regulator_enable(cm->supplies[i].consumer);
		if (ret)
			goto disable;
	}
	ret = clk_prepare_enable(cm->mclk);
	if (ret)
		goto disable;
	ret = gpiod_set_value_cansleep(cm->enable, 1);
	if (ret)
		goto reset;
	msleep(20);
	ret = gpiod_set_value_cansleep(cm->reset, 0);
	if (ret)
		goto reset;
	msleep(50);
	ret = cm_boot(cm);
	if (!ret) {
		cm->ready = true;
		return 0;
	}

reset:
	gpiod_set_value_cansleep(cm->reset, 1);
	gpiod_set_value_cansleep(cm->enable, 0);
	clk_disable_unprepare(cm->mclk);
disable:
	while (i)
		regulator_disable(cm->supplies[--i].consumer);
	return ret;
}

static int cm_suspend(struct device *dev)
{
	struct cm7104 *cm = dev_get_drvdata(dev);

	guard(mutex)(&cm->lock);
	cm_power_off(cm);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(cm_pm, cm_suspend, cm_resume);

static void cm_release(void *data)
{
	struct cm7104 *cm = data;

	cm_suspend(&cm->spi->dev);
	release_firmware(cm->fw);
}

static int cm_link_control(struct device *dev, struct cm7104 *cm)
{
	struct device_node *np __free(device_node) =
		of_parse_phandle(dev->of_node, "cmedia,control", 0);
	struct i2c_client *client;

	if (!of_device_is_compatible(np, "cmedia,cm7104-control"))
		return -EINVAL;
	client = of_find_i2c_device_by_node(np);
	if (!client)
		return -EPROBE_DEFER;

	if (device_link_add(dev, &client->dev, DL_FLAG_AUTOREMOVE_CONSUMER) &&
	    device_is_bound(&client->dev))
		cm->i2c = dev_get_regmap(&client->dev, NULL);
	put_device(&client->dev);
	return cm->i2c ? 0 : -EPROBE_DEFER;
}

/* Preserve unrelated bits and avoid rewriting a correctly framed link. */
static int cm_restore_field(struct cm7104 *cm, u32 addr, u16 mask, u16 value)
{
	u32 old;
	int ret;

	ret = cm_read(cm, addr, &old);
	if (ret)
		return ret;
	if ((old & mask) == value)
		return 0;

	return cm_write(cm, addr, ((u16)old & ~mask) | value);
}

static int cm_hw_params(struct snd_pcm_substream *substream,
			struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	struct cm7104 *cm = snd_soc_component_get_drvdata(dai->component);
	int ret;

	guard(mutex)(&cm->lock);
	if (!cm->ready)
		return -EHOSTDOWN;
	if (params_width(params) != cm->aif1_width)
		return -EINVAL;

	/* Clear once per shared clock start, never when a duplex peer joins. */
	if (!cm->clear_pending)
		return 0;
	/* AIF2 stays at 24 bits even for a 16-bit AIF1 stream. */
	ret = cm_restore_field(cm, CM_I2S2, 0x000c, 0x0008);
	if (ret)
		return ret;
	ret = cm_restore_field(cm, CM_TDM2, 0x0300, 0x0300);
	if (ret)
		return ret;

	ret = cm_write(cm, CM_CLEAR, BIT(31));
	if (!ret)
		cm->clear_pending = false;
	return ret;
}

static const struct snd_soc_dai_ops cm_dai_ops = {
	.hw_params = cm_hw_params,
};

static struct snd_soc_dai_driver cm_dai = {
	.name = "cm7104-aif1",
	.ops = &cm_dai_ops,
	.playback = {
		.stream_name = "AIF1 Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE,
	},
	.capture = {
		.stream_name = "AIF1 Capture",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE,
	},
};

static const struct snd_soc_dapm_widget cm_widgets[] = {
	SND_SOC_DAPM_AIF_IN("AIF1RX", "AIF1 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_OUTPUT("Playback Out"),
	SND_SOC_DAPM_INPUT("Array In"),
	SND_SOC_DAPM_AIF_OUT("AIF1TX", "AIF1 Capture", 0, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_dapm_route cm_routes[] = {
	{ "Playback Out", NULL, "AIF1RX" },
	{ "AIF1TX", NULL, "Array In" },
};

static const struct snd_soc_component_driver cm_component = {
	.dapm_widgets = cm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(cm_widgets),
	.dapm_routes = cm_routes,
	.num_dapm_routes = ARRAY_SIZE(cm_routes),
};

static int cm_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct cm7104 *cm;
	int ret;

	cm = devm_kzalloc(dev, sizeof(*cm), GFP_KERNEL);
	if (!cm)
		return -ENOMEM;
	memset(cm->eq_band, 20, sizeof(cm->eq_band));
	cm->eq_pre_gain = 12;
	spi_set_drvdata(spi, cm);
	cm->spi = spi;
	mutex_init(&cm->lock);
	ret = cm_link_control(dev, cm);
	if (ret)
		return dev_err_probe(dev, ret, "I2C control port unavailable\n");

	cm->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(cm->reset))
		return PTR_ERR(cm->reset);
	cm->enable = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(cm->enable))
		return PTR_ERR(cm->enable);
	cm->mclk = devm_clk_get(dev, NULL);
	if (IS_ERR(cm->mclk))
		return PTR_ERR(cm->mclk);

	cm->supplies[0].supply = "dvdd";
	cm->supplies[1].supply = "avdd";
	cm->supplies[2].supply = "amic";
	for (int i = 0; i < ARRAY_SIZE(cm->supplies); i++)
		cm->supplies[i].init_load_uA = 300000;
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(cm->supplies), cm->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Missing codec supplies\n");

	ret = request_firmware(&cm->fw, CM_FW, dev);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, cm_release, cm);
	if (ret)
		return ret;
	if (!cm_check_image(cm->fw->data, cm->fw->size))
		return dev_err_probe(dev, -EINVAL, "Invalid firmware image\n");
	ret = cm_resume(dev);
	if (ret)
		return dev_err_probe(dev, ret, "Codec startup failed\n");

	return devm_snd_soc_register_component(dev, &cm_component, &cm_dai, 1);
}

static void cm_shutdown(struct spi_device *spi)
{
	cm_suspend(&spi->dev);
}

static int cm_control_probe(struct i2c_client *client)
{
	static const struct regmap_config config = {
		.reg_bits = 8,
		.val_bits = 16,
		.val_format_endian = REGMAP_ENDIAN_BIG,
	};
	struct regmap *map;

	map = devm_regmap_init_i2c(client, &config);
	return PTR_ERR_OR_ZERO(map);
}

static const struct of_device_id cm_control_match[] = {
	{ .compatible = "cmedia,cm7104-control" },
	{}
};
MODULE_DEVICE_TABLE(of, cm_control_match);

static struct i2c_driver cm_control_driver = {
	.driver = {
		.name = "cm7104-control",
		.of_match_table = cm_control_match,
	},
	.probe = cm_control_probe,
};

static const struct of_device_id cm_match[] = {
	{ .compatible = "cmedia,cm7104" },
	{}
};
MODULE_DEVICE_TABLE(of, cm_match);

static const struct spi_device_id cm_ids[] = {
	{ "cm7104" },
	{}
};
MODULE_DEVICE_TABLE(spi, cm_ids);

static struct spi_driver cm_driver = {
	.driver = {
		.name = "cm7104",
		.of_match_table = cm_match,
		.pm = pm_sleep_ptr(&cm_pm),
	},
	.id_table = cm_ids,
	.probe = cm_probe,
	.shutdown = cm_shutdown,
};

static int __init cm_init(void)
{
	int ret;

	ret = i2c_add_driver(&cm_control_driver);
	if (ret)
		return ret;
	ret = spi_register_driver(&cm_driver);
	if (ret)
		i2c_del_driver(&cm_control_driver);
	return ret;
}
module_init(cm_init);

static void __exit cm_exit(void)
{
	spi_unregister_driver(&cm_driver);
	i2c_del_driver(&cm_control_driver);
}
module_exit(cm_exit);

MODULE_DESCRIPTION("C-Media CM7104 audio DSP");
MODULE_FIRMWARE(CM_FW);
MODULE_LICENSE("GPL");
