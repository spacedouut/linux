/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _PMI8998_LEARNING_H
#define _PMI8998_LEARNING_H

#include <linux/errno.h>
#include <linux/math64.h>
#include <linux/types.h>

/* Gen3 CC_SOC_SW represents full charge as 30 set bits, not 2^30. */
#define PMI8998_CC_SOC_FULL ((1U << 30) - 1)
#define PMI8998_BATT_SOC_FULL ((u32)~0U)

static inline int pmi8998_learning_begin(u32 batt_soc, u32 learned_uah,
					u32 *init_uah, s32 *init_cc)
{
	if (!learned_uah || !init_uah || !init_cc)
		return -EINVAL;

	*init_uah = div_u64((u64)learned_uah * (batt_soc >> 24), 255);
	*init_cc = div_u64((u64)batt_soc * PMI8998_CC_SOC_FULL,
			   PMI8998_BATT_SOC_FULL);
	return 0;
}

static inline int pmi8998_cc_soc_to_uah(s32 cc, u32 learned_uah, s64 *uah)
{
	if (!learned_uah || !uah)
		return -EINVAL;
	*uah = div64_s64((s64)cc * learned_uah, PMI8998_CC_SOC_FULL);
	return 0;
}

static inline int pmi8998_learning_finish(s32 cc, s32 init_cc, u32 init_uah,
					 u32 learned_uah, u32 *final_uah)
{
	s64 pct, final;

	if (!learned_uah || !final_uah)
		return -EINVAL;
	pct = div64_s64(((s64)cc - init_cc) * 100, PMI8998_CC_SOC_FULL);
	if (pct < 50)
		return -ERANGE;
	final = init_uah + div64_s64((s64)learned_uah * pct, 100);
	if (final > (u32)~0U)
		return -ERANGE;
	*final_uah = final;
	return 0;
}

/* Limits are in tenths of a percent. Match Gen3's final-value comparisons. */
static inline int pmi8998_learning_limit(u32 final_uah, u32 learned_uah,
					u32 nominal_uah, u32 max_inc,
					u32 max_dec, u32 max_limit,
					u32 min_limit, bool qnovo,
					u32 *result)
{
	u64 final = final_uah, upper, lower, value;

	if (!result || !learned_uah || !nominal_uah || max_dec > 1000 ||
	    min_limit > 1000 || max_inc > (u32)~0U - 1000 ||
	    max_limit > (u32)~0U - 1000)
		return -EINVAL;
	if (qnovo)
		final = div_u64(final * 970, 1000);
	upper = div_u64((u64)learned_uah * (1000 + max_inc), 1000);
	lower = div_u64((u64)learned_uah * (1000 - max_dec), 1000);
	value = final > upper ? upper : (final < lower ? lower : final);
	if (max_limit) {
		upper = div_u64((u64)nominal_uah * (1000 + max_limit), 1000);
		if (final > upper)
			value = upper;
	}
	if (min_limit) {
		lower = div_u64((u64)nominal_uah * (1000 - min_limit), 1000);
		if (final < lower)
			value = lower;
	}
	if (value > (u32)~0U)
		return -ERANGE;
	*result = value;
	return 0;
}
#endif
