/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PMI8998_IMA_H
#define PMI8998_IMA_H

#include <linux/delay.h>
#include <linux/regmap.h>

/* Gen3 MEM_IF on USID 2. Never clear another master's request or errors. */
#define FG_MEM_SUBTYPE		0x4405
#define FG_MEM_RT		0x4410
#define FG_MEM_CFG		0x4450
#define FG_MEM_REQ		(BIT(7) | BIT(5))
#define FG_IMA_CTL		0x4451
#define FG_BURST		BIT(7)
#define FG_WRITE		BIT(6)
#define FG_IMA_CFG		0x4452
#define FG_IRQ_READY		BIT(3)
#define FG_CLEAR		BIT(2)
#define FG_IMA_OP		0x4454
#define FG_IACS_READY		BIT(1)
#define FG_IMA_EXCEPTION	0x4455
#define FG_IMA_HW		0x4456
#define FG_IMA_BEAT		0x4457
#define FG_IMA_ERROR		0x445f
#define FG_IMA_ADDR		0x4461
#define FG_IMA_DATA		0x4467
#define FG_DMA_STATUS		0x4470

static inline int pmi8998_ima_ready(struct regmap *map)
{
	unsigned int val;
	int ret, i;

	usleep_range(30, 35);
	for (i = 0; i < 250; i++) {
		ret = regmap_read(map, FG_IMA_OP, &val);
		if (ret)
			return ret;
		if (val & FG_IACS_READY)
			return 0;
		usleep_range(5000, 7000);
	}
	return -ETIMEDOUT;
}

static inline int pmi8998_ima_errors(struct regmap *map)
{
	unsigned int val;

	if (regmap_read(map, FG_MEM_RT, &val) || (val & BIT(1)) ||
	    regmap_read(map, FG_IMA_EXCEPTION, &val) || val ||
	    regmap_read(map, FG_IMA_ERROR, &val) || (val & GENMASK(7, 5)) ||
	    regmap_read(map, FG_DMA_STATUS, &val) || (val & GENMASK(2, 1)))
		return -EIO;
	return 0;
}

/*
 * Sleepable, exclusive use only. The caller owns MEM_IF through cleanup.
 * Reading SRAM requires control/address writes. Never write SRAM data.
 * The caller discards the entire sample on error, including release errors.
 */
static inline int pmi8998_ima_read(struct regmap *map, u8 word, u8 *data,
				   unsigned int words)
{
	u8 addr[] = { word, 0 };
	unsigned int val, ctl, start, end, i;
	int ret, restore, release;

	if (!words || words > 256U - word ||
	    regmap_read(map, FG_MEM_SUBTYPE, &val) || val != 0x0d ||
	    regmap_read(map, FG_MEM_CFG, &val) || (val & FG_MEM_REQ) ||
	    regmap_read(map, FG_IMA_CTL, &ctl) || (ctl & FG_WRITE) ||
	    regmap_read(map, FG_IMA_CFG, &val) ||
	    (val & (FG_IRQ_READY | FG_CLEAR)) != FG_IRQ_READY ||
	    regmap_read(map, FG_IMA_HW, &val) || (val >> 4) != (val & 15))
		return -EBUSY;

	ret = pmi8998_ima_errors(map);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, FG_MEM_CFG, FG_MEM_REQ, FG_MEM_REQ);
	if (ret)
		goto out;
	ret = regmap_update_bits(map, FG_IMA_CTL, FG_BURST | FG_WRITE, FG_BURST);
	if (ret)
		goto out;
	ret = pmi8998_ima_ready(map);
	if (ret)
		goto out;
	/* Refuse to issue an address unless read mode took effect. */
	if (regmap_read(map, FG_IMA_CTL, &val) ||
	    (val & (FG_BURST | FG_WRITE)) != FG_BURST ||
	    regmap_read(map, FG_MEM_CFG, &val) || (val & FG_MEM_REQ) != FG_MEM_REQ) {
		ret = -EIO;
		goto out;
	}
	ret = regmap_bulk_write(map, FG_IMA_ADDR, addr, sizeof(addr));
	if (ret)
		goto out;
	ret = pmi8998_ima_ready(map);
	if (ret)
		goto out;
	ret = regmap_read(map, FG_IMA_BEAT, &start);
	if (ret)
		goto out;
	for (i = 0; i < words; i++) {
		ret = regmap_bulk_read(map, FG_IMA_DATA, data + i * 4, 4);
		if (ret)
			goto out;
		ret = pmi8998_ima_ready(map);
		if (ret)
			goto out;
		ret = pmi8998_ima_errors(map);
		if (ret)
			goto out;
	}
	ret = regmap_read(map, FG_IMA_BEAT, &end);
	if (!ret && ((start ^ end) & GENMASK(3, 0)))
		ret = -EAGAIN;
out:
	restore = regmap_update_bits(map, FG_IMA_CTL, FG_BURST | FG_WRITE, ctl);
	release = regmap_update_bits(map, FG_MEM_CFG, FG_MEM_REQ, 0);
	if (release || regmap_read(map, FG_MEM_CFG, &val) || (val & FG_MEM_REQ)) {
		regmap_update_bits(map, FG_MEM_CFG, FG_MEM_REQ, 0);
		return -EIO;
	}
	if (restore || regmap_read(map, FG_IMA_CTL, &val) || val != ctl)
		return -EIO;
	return ret;
}
#endif
