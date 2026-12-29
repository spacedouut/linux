/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PMI8998_GEN3_H
#define PMI8998_GEN3_H

#include <linux/power_supply.h>
#include "pmi8998-learning.h"

struct pmi8998_learning {
	u32 nominal_uah, learned_uah, init_uah;
	s32 init_cc;
	bool active, primed;
};

struct pmi8998_transition {
	int status, prev_status;
	int temp, min_temp, max_temp;
	u32 start_pct, max_inc, max_dec, max_limit, min_limit;
	bool missing, done, input, qnovo;
};

/*
 * Only within a verified pack's exclusive session. The owner supplies
 * fresh SOC, a SOC_UPDATE-synchronized prime and verified persistence
 * (backup then actual capacity, in mAh). Invalidate on handoff or reset.
 */
struct pmi8998_learning_ops {
	int (*batt_soc)(void *ctx, u32 *soc);
	int (*counter)(void *ctx, s32 *cc);
	int (*prime)(void *ctx, s32 cc);
	int (*save)(void *ctx, u32 mah);
};

/* Never substitute nominal capacity for an unverified or torn backup. */
static inline int pmi8998_learning_load(struct pmi8998_learning *s, u32 nominal_mah,
					u32 backup_mah, u32 actual_mah)
{
	*s = (struct pmi8998_learning){};
	if (!nominal_mah || nominal_mah > 65535 || !backup_mah ||
	    backup_mah > 32767 || backup_mah != actual_mah ||
	    backup_mah < nominal_mah - nominal_mah / 2 ||
	    backup_mah > nominal_mah + nominal_mah / 2)
		return -ENODATA;
	s->nominal_uah = nominal_mah * 1000;
	s->learned_uah = backup_mah * 1000;
	return 0;
}

static inline int pmi8998_learning_update(struct pmi8998_learning *s,
					  const struct pmi8998_transition *e,
					  const struct pmi8998_learning_ops *ops,
					  void *ctx)
{
	u32 soc, initial, final, learned = 0;
	s32 cc, anchor;
	int ret;
	bool begin = false;

	if (e->missing || !s->learned_uah) {
		*s = (struct pmi8998_learning){};
		return -ENODATA;
	}
	if (e->temp < e->min_temp || e->temp > e->max_temp) {
		s->active = false;
		s->init_uah = 0;
		return -ERANGE;
	}
	if (e->status == e->prev_status)
		return 0;
	ret = ops->batt_soc(ctx, &soc);
	if (ret)
		goto invalidate;

	if (!s->active) {
		if (e->status == POWER_SUPPLY_STATUS_CHARGING) {
			if (((soc >> 24) * 100 + 127) / 255 > e->start_pct)
				return 0;
			begin = true;
		} else if (e->status != POWER_SUPPLY_STATUS_DISCHARGING && !e->done) {
			return 0;
		}
	} else if (e->done) {
		s->active = false;
		ret = ops->counter(ctx, &cc);
		if (ret)
			goto invalidate;
		/* A short, forward cycle is not a failed SRAM transfer. Keep
		 * the previous capacity and counter without a full re-prime.
		 */
		if (cc >= s->init_cc &&
		    ((s64)cc - s->init_cc) * 2 < PMI8998_CC_SOC_FULL) {
			s->init_uah = 0;
			s->init_cc = 0;
			return 0;
		}
		ret = pmi8998_learning_finish(cc, s->init_cc, s->init_uah,
					       s->learned_uah, &final);
		s->init_uah = 0;
		if (ret)
			return ret;
		ret = pmi8998_learning_limit(final, s->learned_uah, s->nominal_uah,
					      e->max_inc, e->max_dec, e->max_limit,
					      e->min_limit, e->qnovo, &learned);
		if (ret || learned < 1000 || learned / 1000 > 32767)
			return ret ?: -ERANGE;
	} else if (!(e->status == POWER_SUPPLY_STATUS_DISCHARGING && !e->input) &&
		   !(e->status == POWER_SUPPLY_STATUS_NOT_CHARGING && !(e->qnovo && e->input))) {
		return 0;
	}

	ret = pmi8998_learning_begin(soc, s->learned_uah, &initial, &anchor);
	if (ret)
		goto invalidate;
	if (!begin && e->done)
		anchor = PMI8998_CC_SOC_FULL;
	ret = ops->prime(ctx, anchor);
	if (ret)
		goto invalidate;
	if (learned) {
		ret = ops->save(ctx, learned / 1000);
		if (ret)
			goto invalidate;
		s->learned_uah = learned;
	}
	s->primed = true;
	s->active = begin;
	s->init_uah = begin ? initial : 0;
	s->init_cc = begin ? anchor : 0;
	return 0;

invalidate:
	*s = (struct pmi8998_learning){};
	return ret;
}

static inline int pmi8998_learning_counter(const struct pmi8998_learning *s,
					   const struct pmi8998_learning_ops *ops,
					   void *ctx, s64 *uah)
{
	s32 cc;
	int ret;

	if (!s->primed || !s->learned_uah)
		return -ENODATA;
	ret = ops->counter(ctx, &cc);
	return ret ?: pmi8998_cc_soc_to_uah(cc, s->learned_uah, uah);
}
#endif
