/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MONTEREY_CHARGE_H
#define MONTEREY_CHARGE_H

/* VS1 battery-data in order. A tie retains the first profile. */
static inline int monterey_match_kohm(int kohm)
{
	static const int ids[] = { 10, 15, 19, 30, 100 };
	int best = 0, distance = 1000;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ids); i++) {
		int delta = abs(ids[i] - kohm);

		if (delta <= ids[i] * 15 / 100 && delta < distance) {
			distance = delta;
			best = ids[i];
		}
	}
	return best;
}

static inline int monterey_pack_id(int adc5, int adc15, int adc150)
{
	int kohm;

	if (adc5 < 0 || adc5 > 1023 || adc15 < 0 || adc15 > 1023 ||
	    adc150 < 0 || adc150 > 1023)
		return 0;

	/* RRADC scales to whole kilohms before converting to ohms. */
	if (adc150 <= 820)
		kohm = adc150 * 2500 / (1024 * 150);
	else if (adc15 <= 820)
		kohm = adc15 * 2500 / (1024 * 15);
	else
		kohm = adc5 * 2500 / (1024 * 5);

	return monterey_match_kohm(kohm);
}

/* Zero means no previous range. Hysteresis only applies to adjacent ranges. */
struct monterey_ranges {
	int fcc;
	int fv;
	int step;
};

struct monterey_votes {
	int fcc_ua;
	int fv_uv;
	bool parallel_disabled;
	bool disabled;
};

static inline int monterey_band(int old, int next, int sample,
				int lower, int upper, int hysteresis)
{
	if (old && ((next == old + 1 && sample < lower + hysteresis) ||
		    (next == old - 1 && sample > upper - hysteresis)))
		return old;
	return next;
}

/* Meta step-chg-jeita.c uses deci-Celsius and microvolts. */
static inline void monterey_update_ranges(struct monterey_ranges *r, int profile,
					 int temp, int uv)
{
	int warm = profile ? 350 : 430;

	if (temp < 0 || temp > 550) {
		r->fcc = 0;
		r->fv = 0;
	} else {
		if (temp <= 120)
			r->fcc = monterey_band(r->fcc, 1, temp, 0, 120, 10);
		else if (temp <= 150)
			r->fcc = monterey_band(r->fcc, 2, temp, 121, 150, 10);
		else
			r->fcc = monterey_band(r->fcc, 3, temp, 151, 550, 10);

		if (temp <= warm)
			r->fv = monterey_band(r->fv, 1, temp, 0, warm, 10);
		else
			r->fv = monterey_band(r->fv, 2, temp, warm + 1, 550, 10);
	}

	/* Outside the step table (including its 1 mV gap) drop that vote. */
	if (uv < 3600000 || uv > 4300000)
		r->step = 0;
	else if (!profile || uv <= 4060000)
		r->step = monterey_band(r->step, 1, uv, 3600000, 4060000, 100000);
	else if (uv >= 4061000)
		r->step = monterey_band(r->step, 2, uv, 4061000, 4300000, 100000);
	else
		r->step = 0;
}

/* Conditional software votes only. No caller may treat them as authorization. */
static inline struct monterey_votes monterey_vote(const struct monterey_ranges *r,
						 int cycles, int level)
{
	static const int jeita[] = { 0, 800000, 1000000, 1900000 };
	static const int step[] = { 1000000, 800000, 600000 };
	static const int age[] = { 4300000, 4250000, 4200000 };
	static const int thermal[] = { 3000000, 2500000, 1500000, 500000 };
	struct monterey_votes v = { .disabled = true, .parallel_disabled = true };
	int band;

	if (!r->fcc || !r->fv || cycles < 0 || cycles > 65536 || level < 0 || level >= 4)
		return v;

	band = cycles <= 300 ? 0 : cycles <= 500 ? 1 : 2;
	v.disabled = false;
	v.parallel_disabled = level != 0;
	/* All five VS1 packs cap FCC at 1.9 A and FV at 4.30 V. */
	v.fcc_ua = jeita[r->fcc];
	if (r->step == 2)
		v.fcc_ua = min(v.fcc_ua, step[band]);
	if (level)
		v.fcc_ua = min(v.fcc_ua, thermal[level]);
	v.fv_uv = min(age[band], r->fv == 2 ? 4060000 : 4300000);
	return v;
}

#endif
