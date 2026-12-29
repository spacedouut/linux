// SPDX-License-Identifier: GPL-2.0-only
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>

#include "pmi8998-ima.h"
#include "pmi8998-session.h"

/* Serialize the complete multi-read transaction, including permit checks. */
static DEFINE_MUTEX(pmi8998_ima_lock);

struct pmi8998_ima {
	struct regmap *map;
	int error;
	bool restore_irq;
};

static int gen3_irq_source(struct regmap *map, bool ready)
{
	unsigned int cfg;
	int ret;

	ret = regmap_update_bits(map, FG_IMA_CFG, FG_IRQ_READY, ready ? FG_IRQ_READY : 0);
	if (ret)
		return ret;
	ret = regmap_read(map, FG_IMA_CFG, &cfg);
	if (ret)
		return ret;
	return !!(cfg & FG_IRQ_READY) == ready ? 0 : -EIO;
}

int pmi8998_ima_run(struct regmap *map,
		    int (*fn)(struct pmi8998_ima *ima, void *ctx), void *ctx)
{
	struct pmi8998_ima ima = { .map = map };
	int ret;

	if (!map || !fn)
		return -EINVAL;
	if (!mutex_trylock(&pmi8998_ima_lock))
		return -EBUSY;
	ret = fn(&ima, ctx);
	if (ima.restore_irq && gen3_irq_source(map, false))
		ret = ima.error = -EUCLEAN;
	mutex_unlock(&pmi8998_ima_lock);
	return ima.error ?: ret;
}

/* Meta is_mem_access_available() waits five 4 ms intervals before
 * giving up. Idle is a prerequisite, never proof of firmware release.
 */
int pmi8998_session_idle(struct pmi8998_ima *ima)
{
	unsigned int cfg;
	int ret, i;

	lockdep_assert_held(&pmi8998_ima_lock);
	if (ima->error)
		return ima->error;
	for (i = 0; ; i++) {
		ret = regmap_read(ima->map, FG_MEM_CFG, &cfg);
		if (ret)
			return ret;
		if (!(cfg & BIT(7)))
			return cfg & FG_MEM_REQ ? -EBUSY : 0;
		if (i == 5)
			return -EBUSY;
		usleep_range(4000, 4100);
	}
}

/* fg_ima_init selects IACS ready instead of end-of-transaction.
 * Only change an idle, healthy MEM_IF under the native owner's grant.
 * The session restores the original source even on failed setup.
 */
int pmi8998_session_prepare(struct pmi8998_ima *ima)
{
	struct regmap *map = ima->map;
	unsigned int val, cfg;

	lockdep_assert_held(&pmi8998_ima_lock);
	if (ima->error)
		return ima->error;
	if (regmap_read(map, FG_MEM_SUBTYPE, &val) || val != 0x0d ||
	    regmap_read(map, FG_MEM_CFG, &val) || (val & FG_MEM_REQ) ||
	    regmap_read(map, FG_IMA_CTL, &val) || (val & FG_WRITE) ||
	    regmap_read(map, FG_IMA_CFG, &cfg) || (cfg & FG_CLEAR) ||
	    pmi8998_ima_errors(map))
		return -EBUSY;
	if (cfg & FG_IRQ_READY)
		return 0;
	ima->restore_irq = true;
	return gen3_irq_source(map, true);
}

int pmi8998_session_read(struct pmi8998_ima *ima, u8 word, u8 *data, unsigned int words)
{
	lockdep_assert_held(&pmi8998_ima_lock);
	/* A failed transfer may have left the interface in an unknown state. */
	if (!ima->error)
		ima->error = data ? pmi8998_ima_read(ima->map, word, data, words) : -EINVAL;
	return ima->error;
}

#define FG_IMA_BYTE_EN	0x4460
#define FG_IMA_WR_DATA	0x4463

/*
 * WR_DATA3 commits even a partial word. Never retry an
 * ambiguous commit, clear exceptions, or allow arbitrary SRAM writes.
 */
static int gen3_transfer(struct regmap *map, u8 word, const u8 *data, unsigned int mask,
			 int (*verify)(void *ctx), void *ctx)
{
	u8 addr[] = { word, 0 };
	unsigned int mode = FG_WRITE | (verify ? FG_BURST : 0);
	unsigned int words = verify ? 56 : 1;
	unsigned int val, ctl, start, end, saved;
	int ret, restore, release;

	if (regmap_read(map, FG_MEM_SUBTYPE, &val) || val != 0x0d ||
	    regmap_read(map, FG_MEM_CFG, &val) || (val & FG_MEM_REQ) ||
	    regmap_read(map, FG_IMA_CTL, &ctl) || (ctl & FG_WRITE) ||
	    regmap_read(map, FG_IMA_CFG, &val) ||
	    (val & (FG_IRQ_READY | FG_CLEAR)) != FG_IRQ_READY ||
	    regmap_read(map, FG_IMA_HW, &val) || (val >> 4) != (val & 15) ||
	    regmap_read(map, FG_IMA_BYTE_EN, &saved))
		return -EBUSY;

	ret = pmi8998_ima_errors(map);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, FG_MEM_CFG, FG_MEM_REQ, FG_MEM_REQ);
	if (ret)
		goto release;
	ret = regmap_update_bits(map, FG_IMA_CTL, FG_BURST | FG_WRITE, mode);
	if (ret)
		goto restore;
	ret = pmi8998_ima_ready(map);
	if (ret)
		goto restore;
	if (regmap_read(map, FG_IMA_CTL, &val) ||
	    (val & (FG_BURST | FG_WRITE)) != mode ||
	    regmap_read(map, FG_MEM_CFG, &val) || (val & FG_MEM_REQ) != FG_MEM_REQ) {
		ret = -EIO;
		goto restore;
	}
	ret = regmap_bulk_write(map, FG_IMA_ADDR, addr, sizeof(addr));
	if (ret)
		goto restore;
	ret = regmap_read(map, FG_IMA_BEAT, &start);
	if (ret)
		goto restore;
	do {
		if (regmap_write(map, FG_IMA_BYTE_EN, mask) ||
		    regmap_read(map, FG_IMA_BYTE_EN, &val) || val != mask) {
			ret = -EIO;
			goto restore_mask;
		}
		if (verify) {
			ret = verify(ctx);
			if (ret)
				goto restore_mask;
		}
		if (mask == BIT(3))
			ret = regmap_write(map, FG_IMA_WR_DATA + 3, *data);
		else
			ret = regmap_bulk_write(map, FG_IMA_WR_DATA, data, mask == 0x03 ? 2 : 4);
		if (!ret && mask == 0x03)
			ret = regmap_write(map, FG_IMA_WR_DATA + 3, 0);
		if (!ret && verify)
			ret = pmi8998_ima_errors(map);
		if (!ret)
			ret = pmi8998_ima_ready(map);
		if (!ret)
			ret = pmi8998_ima_errors(map);
		if (ret)
			goto restore_mask;
		if (verify)
			data += 4;
	} while (--words);
	ret = regmap_read(map, FG_IMA_BEAT, &end);
	if (!ret && ((start ^ end) & GENMASK(3, 0)))
		ret = -EAGAIN;
restore_mask:
	if (regmap_write(map, FG_IMA_BYTE_EN, saved) ||
	    regmap_read(map, FG_IMA_BYTE_EN, &val) || val != saved)
		ret = -EIO;
restore:
	restore = regmap_update_bits(map, FG_IMA_CTL, FG_BURST | FG_WRITE, ctl);
	if (restore || regmap_read(map, FG_IMA_CTL, &val) || val != ctl)
		ret = -EIO;
release:
	release = regmap_update_bits(map, FG_MEM_CFG, FG_MEM_REQ, 0);
	if (release || regmap_read(map, FG_MEM_CFG, &val) || (val & FG_MEM_REQ)) {
		regmap_update_bits(map, FG_MEM_CFG, FG_MEM_REQ, 0);
		return -EIO;
	}
	return ret;
}

static int gen3_write(struct regmap *map, u8 word, u32 value, unsigned int mask)
{
	__le32 data = cpu_to_le32(value);

	return gen3_transfer(map, word, (const u8 *)&data, mask, NULL, NULL);
}

int pmi8998_session_profile(struct pmi8998_ima *ima, const u8 data[224],
			     int (*verify)(void *ctx), void *ctx)
{
	lockdep_assert_held(&pmi8998_ima_lock);
	if (ima->error)
		return ima->error;
	if (!data || !verify)
		ima->error = -EINVAL;
	else
		ima->error = gen3_transfer(ima->map, 24, data, 0x0f, verify, ctx);
	return ima->error;
}

int pmi8998_session_integrity(struct pmi8998_ima *ima, u8 value)
{
	lockdep_assert_held(&pmi8998_ima_lock);
	if (ima->error)
		return ima->error;
	if (value != 0 && value != 9)
		ima->error = -EINVAL;
	else
		ima->error = gen3_transfer(ima->map, 79, &value, BIT(3), NULL, NULL);
	return ima->error;
}

static int gen3_commit(struct regmap *map, u8 word, u32 value)
{
	unsigned int mask;

	switch (word) {
	case 74:
	case 117:
		if (!value || value > 32767)
			return -ERANGE;
		mask = 0x03;
		break;
	case 96:
		if (value > GENMASK(29, 0))
			return -ERANGE;
		mask = 0x0f;
		break;
	default:
		return -EINVAL;
	}

	return gen3_write(map, word, value, mask);
}

int pmi8998_session_commit(struct pmi8998_ima *ima, u8 word, u32 value)
{
	lockdep_assert_held(&pmi8998_ima_lock);
	if (!ima->error)
		ima->error = gen3_commit(ima->map, word, value);
	return ima->error;
}

/* The only permitted cycle mutation is a single increment. Recheck the
 * entire word and select just one half, including when WR_DATA3 commits it.
 */
int pmi8998_session_cycle(struct pmi8998_ima *ima, unsigned int bucket, u32 previous)
{
	u32 shift = (bucket & 1) * 16;
	u8 data[4], word;
	u32 next;
	int ret;

	lockdep_assert_held(&pmi8998_ima_lock);
	if (bucket >= 8)
		return -EINVAL;
	if ((u16)(previous >> shift) == U16_MAX)
		return -EOVERFLOW;
	word = 75 + bucket / 2;
	ret = pmi8998_session_read(ima, word, data, 1);
	if (ret)
		return ret;
	if (get_unaligned_le32(data) != previous)
		return -ESTALE;
	next = previous + BIT(shift);
	ima->error = gen3_write(ima->map, word, next, shift ? 0x0c : 0x03);
	ret = pmi8998_session_read(ima, word, data, 1);
	if (!ret && get_unaligned_le32(data) != next)
		ima->error = -EIO;
	return ima->error;
}

/* Gen3 stores maximum and retry as adjacent little-endian halfwords.
 * Commit the pair together, allowing only the VS1 operating points.
 */
int pmi8998_session_esr(struct pmi8998_ima *ima, bool charging, u32 timers)
{
	u8 data[4], word = charging ? 18 : 17;
	int ret;

	lockdep_assert_held(&pmi8998_ima_lock);
	if (charging) {
		if (timers != 96 && timers != (16 | 8 << 16))
			return -EINVAL;
	} else if (timers != 96 && timers != 256 &&
		   timers != (96 | 96 << 16) && timers != (256 | 256 << 16)) {
		return -EINVAL;
	}
	ret = pmi8998_session_read(ima, word, data, 1);
	if (ret || get_unaligned_le32(data) == timers)
		return ret;
	ima->error = gen3_write(ima->map, word, timers, 0x0f);
	ret = pmi8998_session_read(ima, word, data, 1);
	if (!ret && get_unaligned_le32(data) != timers)
		ima->error = -EIO;
	return ima->error;
}
