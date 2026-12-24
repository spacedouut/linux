/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Monterey Quest 1 charging policy, adapted from Meta's 4.4 kernel:
 * drivers/power/supply/qcom/step-chg-jeita.c and
 * arch/arm64/boot/dts/oculus/vs1.dtsi. The battery-ID profile matcher follows
 * drivers/of/of_batterydata.c. The original step-charging driver is Copyright
 * (c) 2017 The Linux Foundation.
 */

#ifndef _MONTEREY_CHARGE_H
#define _MONTEREY_CHARGE_H

#include <linux/errno.h>

#define MONTEREY_CHARGE_PROFILE_COUNT	2
#define MONTEREY_CHARGE_CYCLE_MAX	(1 << 16)
#define MONTEREY_CHARGE_FCC_MAX_UA	1900000
#define MONTEREY_CHARGE_FV_MAX_UV	4300000

/* Board FG JEITA cutoffs: <= 1 C and >= 50 C must not charge. */
#define MONTEREY_CHARGE_TEMP_COLD_DECIC	10
#define MONTEREY_CHARGE_TEMP_HOT_DECIC	500

struct monterey_limits {
	int fcc_ua;
	int fv_uv;
};

/* Zero initialize this structure before the first call. */
struct monterey_charge_state {
	int profile;
	int cycle_index;
	int step_index;
	int jeita_fcc_index;
	int jeita_fv_index;
	unsigned int initialized;
};

struct monterey_charge_range {
	int low;
	int high;
	int value;
};

/*
 * The five FG battery-data IDs are listed in the same order as vs1.dtsi.
 * The result is an FG battery-data table index, not charge_profile: the
 * vendor driver initializes charge_profile to 0 and exposes it as a separate
 * writable power-supply property, with no resistance-to-charge-profile map.
 *
 * QCOM's selector truncates resistance to kOhms, accepts IDs within
 * qcom,batt-id-range-pct (15 percent here), then picks the closest ID. Ties
 * keep the first entry in device-tree order.
 */
static inline int
monterey_fg_profile_from_resistance_ohms(int resistance_ohms)
{
	static const int batt_id_kohms[] = { 10, 15, 19, 30, 100 };
	const int range_pct = 15;
	int measured_kohms, best_delta = 0, best_profile = -1;
	unsigned int i;

	if (resistance_ohms < 0)
		return -EINVAL;

	measured_kohms = resistance_ohms / 1000;
	/* The live 4.4 DT still contains a 75 kOhm demo pack. Reject its
	 * entire tolerance band, including the overlap with the 100 kOhm pack.
	 */
	if (measured_kohms >= 64 && measured_kohms <= 86)
		return -ENODATA;

	for (i = 0; i < sizeof(batt_id_kohms) / sizeof(batt_id_kohms[0]); i++) {
		int delta = measured_kohms - batt_id_kohms[i];
		int allowed_delta = batt_id_kohms[i] * range_pct / 100;

		if (delta < 0)
			delta = -delta;
		if (delta > allowed_delta)
			continue;
		if (best_profile < 0 || delta < best_delta) {
			best_profile = i;
			best_delta = delta;
		}
	}

	return best_profile < 0 ? -ENODATA : best_profile;
}

static inline int
monterey_charge_range_value(const struct monterey_charge_range *ranges,
			    unsigned int count, int threshold, int hysteresis,
			    int current_index, int *index, int *value)
{
	int raw_index = -1;
	int selected_index;
	unsigned int i;

	for (i = 0; i < count; i++) {
		if (threshold >= ranges[i].low && threshold <= ranges[i].high) {
			raw_index = i;
			break;
		}
	}
	if (raw_index < 0)
		return -ENODATA;

	selected_index = raw_index;
	if (current_index >= 0 && current_index < (int)count) {
		if (raw_index == current_index + 1 &&
		    threshold < ranges[raw_index].low + hysteresis)
			selected_index = current_index;
		else if (raw_index == current_index - 1 &&
			 threshold > ranges[raw_index].high - hysteresis)
			selected_index = current_index;
	}

	/* A transition to a lower (more restrictive) cap is immediate. */
	if (ranges[raw_index].value < ranges[selected_index].value)
		selected_index = raw_index;

	*index = selected_index;
	*value = ranges[selected_index].value;
	return 0;
}

/* VBAT ranges and FCC values from step_chg_config in the vendor driver. */
static const struct monterey_charge_range
monterey_step_fcc[MONTEREY_CHARGE_PROFILE_COUNT][3][2] = {
	{
		{ { 3600000, 4300000, 1900000 } },
		{ { 3600000, 4300000, 1900000 } },
		{ { 3600000, 4300000, 1900000 } },
	},
	{
		{
			{ 3600000, 4060000, 1900000 },
			{ 4061000, 4300000, 1000000 },
		},
		{
			{ 3600000, 4060000, 1900000 },
			{ 4061000, 4300000, 800000 },
		},
		{
			{ 3600000, 4060000, 1900000 },
			{ 4061000, 4300000, 600000 },
		},
	},
};

/* CYCLE_LOW, CYCLE_MID, CYCLE_HIGH; cycle-FV hysteresis is zero. */
static const int monterey_cycle_fv_uv[3] = {
	4300000, 4250000, 4200000,
};

static const struct monterey_charge_range monterey_jeita_fcc[2][3] = {
	{
		{ 0, 120, 800000 },
		{ 121, 150, 1000000 },
		{ 151, 550, 1900000 },
	},
	{
		{ 0, 120, 800000 },
		{ 121, 150, 1000000 },
		{ 151, 550, 1900000 },
	},
};

static const struct monterey_charge_range monterey_jeita_fv[2][2] = {
	{
		{ 0, 430, 4300000 },
		{ 431, 550, 4060000 },
	},
	{
		{ 0, 350, 4300000 },
		{ 351, 550, 4060000 },
	},
};

/*
 * Evaluate the vendor step-charging and JEITA tables as pure logic. The
 * caller supplies the vendor charge_profile value (0 or 1), cycle count,
 * battery temperature in deci-degrees C, and voltage in microvolts.
 *
 * Unknown cycles (-1) select CYCLE_HIGH to keep both current and voltage
 * conservative. Invalid cycles, profile IDs, and uncovered table ranges
 * return a negative errno. On failure neither state nor limits is changed.
 */
static inline int monterey_charge_limits(struct monterey_charge_state *state,
					 int profile, int cycles,
					 int temp_decic, int voltage_uv,
					 struct monterey_limits *limits)
{
	int cycle_index, step_index, jeita_fcc_index, jeita_fv_index;
	int fcc_step, fcc_jeita, fv_jeita;
	int current_step_index, current_jeita_fcc_index;
	int current_jeita_fv_index;
	unsigned int step_count;
	struct monterey_limits next_limits;
	int rc;

	if (!state || !limits || profile < 0 ||
	    profile >= MONTEREY_CHARGE_PROFILE_COUNT)
		return -EINVAL;
	if (cycles < -1 || cycles > MONTEREY_CHARGE_CYCLE_MAX)
		return -EINVAL;
	if (temp_decic <= MONTEREY_CHARGE_TEMP_COLD_DECIC ||
	    temp_decic >= MONTEREY_CHARGE_TEMP_HOT_DECIC)
		return -ERANGE;

	if (cycles < 0)
		cycle_index = 2;
	else if (cycles <= 300)
		cycle_index = 0;
	else if (cycles <= 500)
		cycle_index = 1;
	else
		cycle_index = 2;

	step_count = profile == 0 ? 1 : 2;
	current_step_index = -1;
	current_jeita_fcc_index = -1;
	current_jeita_fv_index = -1;
	if (state->initialized && state->profile == profile) {
		current_step_index = state->step_index;
		current_jeita_fcc_index = state->jeita_fcc_index;
		current_jeita_fv_index = state->jeita_fv_index;
	}

	rc = monterey_charge_range_value(
		monterey_step_fcc[profile][cycle_index], step_count,
		voltage_uv, 100000, current_step_index,
		&step_index, &fcc_step);
	if (rc < 0)
		return rc;

	rc = monterey_charge_range_value(monterey_jeita_fcc[profile], 3,
		temp_decic, 10, current_jeita_fcc_index,
		&jeita_fcc_index, &fcc_jeita);
	if (rc < 0)
		return rc;

	rc = monterey_charge_range_value(monterey_jeita_fv[profile], 2,
		temp_decic, 10, current_jeita_fv_index,
		&jeita_fv_index, &fv_jeita);
	if (rc < 0)
		return rc;

	next_limits.fcc_ua = fcc_step < fcc_jeita ? fcc_step : fcc_jeita;
	next_limits.fv_uv = monterey_cycle_fv_uv[cycle_index] < fv_jeita ?
		monterey_cycle_fv_uv[cycle_index] : fv_jeita;
	if (next_limits.fcc_ua > MONTEREY_CHARGE_FCC_MAX_UA)
		next_limits.fcc_ua = MONTEREY_CHARGE_FCC_MAX_UA;
	if (next_limits.fv_uv > MONTEREY_CHARGE_FV_MAX_UV)
		next_limits.fv_uv = MONTEREY_CHARGE_FV_MAX_UV;

	state->profile = profile;
	state->cycle_index = cycle_index;
	state->step_index = step_index;
	state->jeita_fcc_index = jeita_fcc_index;
	state->jeita_fv_index = jeita_fv_index;
	state->initialized = 1;
	*limits = next_limits;
	return 0;
}

/* smb-lib.c uses level zero for no thermal vote and level four for stop. */
#define MONTEREY_CHARGE_STOP 4

static inline int monterey_thermal_limit(int level, int fcc_ua)
{
	static const int caps[] = { 3000000, 2500000, 1500000, 500000 };

	if (level < 0 || level >= MONTEREY_CHARGE_STOP || fcc_ua <= 0)
		return 0;
	return fcc_ua < caps[level] ? fcc_ua : caps[level];
}

#endif /* _MONTEREY_CHARGE_H */
