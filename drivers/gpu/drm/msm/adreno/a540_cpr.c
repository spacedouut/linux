// SPDX-License-Identifier: GPL-2.0-only
/* MSM8998 v2 GFX open-loop corners from the corrected QFPROM cells. */
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/pm_opp.h>

#include "adreno_gpu.h"

/*
 * Downstream cpr3-mmss-regulator.c, msm8998-v2.dtsi and vs1.dtsi.
 * CPR interpolates at nominal MHz, whereas OPP uses the actual PLL rates.
 * The 180 MHz anchor is not an active KGSL power level.
 */
static const unsigned long gfx_rates[] = {
	257000024, 342000000, 414000000, 515000097, 596000097, 670000048, 710000097,
};

static int gfx_voltages(u32 rev, u32 raw, u32 limit, u32 force, int *uv)
{
	static const int base[][4] = {
		{ 616000, 740000, 828000, 1024000 },
		{ 516000, 628000, 752000, 924000 },
	};
	static const int ceiling[][7] = {
		{ 716000, 772000, 880000, 908000, 948000, 1016000, 1088000 },
		{ 724000, 772000, 832000, 916000, 968000, 1024000, 1088000 },
	};
	static const int floor[] = { 516000, 532000, 584000, 632000, 672000, 712000, 756000 };
	static const int mhz[] = { 180, 257, 342, 414, 515, 596, 670, 710 };
	static const int anchor[] = { 0, 2, 4, 7 };
	bool partial[2] = {};
	int fuse[4], i, k;

	if (rev > 7 || raw > GENMASK(19, 0) || limit > 3 || force > 1)
		return -EINVAL;
	/* CPR limitation 2 identifies an unsupported part. */
	if (limit == 2)
		return -EOPNOTSUPP;

	for (i = 0; i < ARRAY_SIZE(fuse); i++) {
		int code = (raw >> (15 - i * 5)) & 31;

		/* As in cpr3-mmss-regulator, keep bin markers out of the
		 * monotonicity adjustment by decoding the minimum instead.
		 */
		if (i < ARRAY_SIZE(partial) && (code == 0xe || code == 0xf)) {
			partial[i] = true;
			code = 0x1f;
		}
		fuse[i] = base[!!rev][i] + (code & 16 ? -1 : 1) * (code & 15) * 10000;
		if (!i)
			fuse[i] += 60000;
		else
			fuse[i] = max(fuse[i], fuse[i - 1]);
	}

	for (k = 0; k < ARRAY_SIZE(anchor) - 1; k++) {
		int a = anchor[k], b = anchor[k + 1];

		for (i = a + 1; i <= b; i++) {
			int v = fuse[k + 1];

			/* Limitation 3 uses the upper fuse at every mapped OPP. */
			if (limit != 3)
				v -= (mhz[b] - mhz[i]) * (fuse[k + 1] - fuse[k]) /
				     (mhz[b] - mhz[a]);
			uv[i - 1] = clamp(roundup(v, 4000), floor[i - 1],
					  ceiling[!!rev][i - 1]);
		}
	}

	/*
	 * CPR substitutes after applying per-corner limits. Both markers use
	 * the next unrestricted anchor for voltage (only the closed-loop
	 * quotients differ). Walk downwards to resolve adjacent markers.
	 * Anchor zero, 180 MHz, has no corresponding active OPP.
	 */
	for (k = ARRAY_SIZE(partial) - 1; k >= 0; k--)
		if (partial[k])
			for (i = max(1, anchor[k]); i < anchor[k + 1]; i++)
				uv[i - 1] = uv[anchor[k + 1] - 1];

	for (i = 0; i < ARRAY_SIZE(gfx_rates); i++) {
		if (force)
			uv[i] = uv[ARRAY_SIZE(gfx_rates) - 1];
		if (uv[i] > 1052000 || (i && uv[i] < uv[i - 1]))
			return -ERANGE;
	}
	return 0;
}

static void gfx_remove_opps(void *dev)
{
	dev_pm_opp_remove_all_dynamic(dev);
}

int a540_cpr_add_opps(struct device *dev)
{
	struct device_node *table __free(device_node) = NULL;
	struct dev_pm_opp_data rows[ARRAY_SIZE(gfx_rates)] = {};
	int uv[ARRAY_SIZE(gfx_rates)];
	u32 rev, raw, limit, force;
	int i, ret;

	ret = nvmem_cell_read_variable_le_u32(dev, "gfx-revision", &rev);
	if (ret)
		return ret;
	ret = nvmem_cell_read_variable_le_u32(dev, "gfx-limitation", &limit);
	if (ret)
		return ret;
	ret = nvmem_cell_read_variable_le_u32(dev, "gfx-force-highest", &force);
	if (ret)
		return ret;
	ret = nvmem_cell_read_variable_le_u32(dev, "gfx-voltage", &raw);
	if (ret)
		return ret;
	ret = gfx_voltages(rev, raw, limit, force, uv);
	if (ret)
		return ret;

	/* Validate the entire table before publishing a single voltage vote. */
	table = of_parse_phandle(dev->of_node, "operating-points-v2", 0);
	if (!table || of_get_available_child_count(table) != ARRAY_SIZE(rows))
		return -EINVAL;

	for_each_available_child_of_node_scoped(table, opp) {
		u32 level, mask;
		u64 hz;

		if (of_property_read_u64(opp, "opp-hz", &hz) ||
		    of_property_read_u32(opp, "opp-level", &level) ||
		    of_property_read_u32(opp, "opp-supported-hw", &mask) || mask != 0xff)
			return -EINVAL;
		for (i = 0; i < ARRAY_SIZE(rows); i++)
			if (gfx_rates[i] == hz)
				break;
		if (i == ARRAY_SIZE(rows) || rows[i].freq)
			return -EINVAL;
		rows[i].freq = hz;
		rows[i].level = level;
		rows[i].u_volt = uv[i];
	}

	ret = devm_add_action_or_reset(dev, gfx_remove_opps, dev);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		ret = dev_pm_opp_add_dynamic(dev, &rows[i]);
		if (ret)
			return ret;
	}
	return dev_pm_opp_get_opp_count(dev) == ARRAY_SIZE(rows) ? 0 : -EINVAL;
}
