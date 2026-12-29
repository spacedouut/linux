// SPDX-License-Identifier: GPL-2.0-only
/* PMI8998 Gen3 learned charge. The sysfs path never requests MEM_IF. */
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/crc32.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/power/pmi8998-report.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "pmi8998-gen3.h"
#include "pmi8998-session.h"

enum gen3_event_type {
	GEN3_STATE, GEN3_INVALIDATE, GEN3_INPUT, GEN3_TEMP, GEN3_MSOC,
};

struct gen3_watch {
	struct pmi8998_report *report;
	int irq;
	enum gen3_event_type type;
};

struct pmi8998_report {
	struct power_supply *battery;
	struct regmap *map;
	struct pmi8998_report_owner owner;
	struct pmi8998_learning state;
	u64 generation;
	int status;
	enum { GEN3_NORMAL, GEN3_INIT, GEN3_SLEEP, GEN3_RESUME } timers;
	u8 started;
	u8 initial_soc[8];
	bool failed;
	bool paused;
	u64 retained_until;
	struct mutex update_lock;
	struct notifier_block notifier;
	struct delayed_work work;
	struct completion soc_update;
	struct completion soc_ready;
	bool restarting;
	int soc_irq;
	struct gen3_watch watches[7];
	atomic64_t changes;
	atomic64_t inputs;
	atomic64_t temperatures;
	atomic64_t states;
	u64 last_state;
	u64 last_temp;
	u64 published;
	u64 last_input;
	bool invalidated;
	/* Keep property reads independent of sleepable transfers. */
	struct mutex lock;
	u64 expires;
	int cycles;
	int full;
	int counter;
	bool primed;
};

struct gen3_sample {
	struct pmi8998_report *report;
	const struct pmi8998_event *event;
	struct pmi8998_ima *ima;
	u64 changes;
	u64 inputs;
	u64 temperatures;
	u64 states;
	u64 expires;
	int cycles;
	s64 counter;
};

static int gen3_verify(struct gen3_sample *s)
{
	struct pmi8998_report *r = s->report;
	u64 generation = 0, expiry = 0, now;
	int ret;

	ret = r->owner.verify(r->owner.ctx, &generation, &expiry);
	if (ret)
		return ret < 0 ? ret : -EPERM;
	if (r->owner.verify_prime && r->owner.verify_prime(r->owner.ctx, generation))
		return -ESTALE;
	now = ktime_get_boottime_ns();
	if (READ_ONCE(r->invalidated) || atomic64_read(&r->changes) != s->changes ||
	    atomic64_read(&r->inputs) != s->inputs ||
	    atomic64_read(&r->temperatures) != s->temperatures ||
	    atomic64_read(&r->states) != s->states ||
	    !generation || (r->generation && r->generation != generation) ||
	    expiry <= now || (s->expires && s->expires <= now))
		return -ESTALE;
	r->generation = generation;
	s->expires = expiry;
	return 0;
}

static int gen3_word(struct gen3_sample *s, u8 word, u32 *value)
{
	u8 data[4];
	int ret;

	ret = gen3_verify(s);
	if (ret)
		return ret;
	ret = pmi8998_session_read(s->ima, word, data, 1);
	if (!ret)
		*value = get_unaligned_le32(data);
	return ret;
}

static int gen3_soc(void *ctx, u32 *soc)
{
	return gen3_word(ctx, 91, soc);
}

static int gen3_cc(void *ctx, s32 *cc)
{
	u32 raw;
	int ret = gen3_word(ctx, 96, &raw);

	if (!ret)
		*cc = (s32)raw;
	return ret;
}

/* An edge can disappear from the live status before the next poll.
 * Withdraw this generation even on reinsertion of an identical pack.
 */
static irqreturn_t gen3_invalidate(int irq, void *data)
{
	struct gen3_watch *watch = data;

	if (watch == &watch->report->watches[1] && READ_ONCE(watch->report->restarting))
		complete_all(&watch->report->soc_ready);
	else
		WRITE_ONCE(watch->report->invalidated, true);
	return IRQ_HANDLED;
}

/* IRQs can arrive during SOC_UPDATE, including unplug followed by replug
 * with identical register values. Never touch the sleeping bus here.
 */
static irqreturn_t gen3_changed_irq(int irq, void *data)
{
	struct gen3_watch *watch = data;
	struct pmi8998_report *r = watch->report;

	/* MSOC requests a fresh sample. It can coincide with the very
	 * SOC_UPDATE we're awaiting and doesn't change charger state.
	 */
	if (watch->type != GEN3_MSOC) {
		if (watch->type == GEN3_INPUT)
			atomic64_inc(&r->inputs);
		else if (watch->type == GEN3_TEMP)
			atomic64_inc(&r->temperatures);
		else
			atomic64_inc(&r->states);
		atomic64_inc(&r->changes);
	}
	mod_delayed_work(system_freezable_power_efficient_wq, &r->work, 0);
	return IRQ_HANDLED;
}

static void gen3_unwatch(struct pmi8998_report *r)
{
	int i;

	for (i = ARRAY_SIZE(r->watches) - 1; i >= 0; i--) {
		struct gen3_watch *watch = &r->watches[i];

		if (!watch->irq)
			continue;
		WARN_ON(disable_irq_wake(watch->irq));
		free_irq(watch->irq, watch);
		watch->irq = 0;
	}
}

/* Called with update_lock held after work initialization. Exclusive IRQs
 * only. The board composition leaves the separate SMBx driver disabled.
 */
static int gen3_watch_events(struct pmi8998_report *r)
{
	static const struct {
		const char *name;
		enum gen3_event_type type;
	} events[] = {
		{ "batt-missing", GEN3_INVALIDATE },
		{ "soc-ready", GEN3_INVALIDATE },
		{ "chg-state-change", GEN3_STATE },
		{ "usbin-plugin", GEN3_INPUT },
		{ "dcin-plugin", GEN3_INPUT },
		{ "batt-temp-delta", GEN3_TEMP },
		{ "msoc-delta", GEN3_MSOC },
	};
	struct device *dev = r->battery->dev.parent;
	int i, irq, ret;

	init_completion(&r->soc_ready);
	BUILD_BUG_ON(ARRAY_SIZE(events) != ARRAY_SIZE(r->watches));
	if (!dev_is_platform(dev))
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(events); i++) {
		struct gen3_watch *watch = &r->watches[i];

		if (events[i].type == GEN3_MSOC &&
		    of_property_match_string(dev->of_node, "interrupt-names", events[i].name) < 0)
			continue;
		irq = platform_get_irq_byname(to_platform_device(dev), events[i].name);
		if (irq < 0)
			return irq;
		watch->report = r;
		watch->type = events[i].type;
		ret = request_irq(irq, events[i].type == GEN3_INVALIDATE ?
				  gen3_invalidate : gen3_changed_irq,
				  0, events[i].name, watch);
		if (ret)
			return ret;
		ret = enable_irq_wake(irq);
		if (ret) {
			free_irq(irq, watch);
			return ret;
		}
		watch->irq = irq;
	}
	return 0;
}

static irqreturn_t gen3_soc_update(int irq, void *data)
{
	complete_all(data);
	return IRQ_HANDLED;
}

static int gen3_request_update(struct pmi8998_report *r)
{
	struct device *dev = r->battery->dev.parent;
	int irq, ret;

	if (!dev_is_platform(dev) || !of_device_is_compatible(dev->of_node,
							      "qcom,pmi8998-batt-info") ||
	    !dev->parent || dev_get_regmap(dev->parent, NULL) != r->map)
		return -ENODEV;
	irq = platform_get_irq_byname(to_platform_device(dev), "soc-update");
	if (irq < 0)
		return irq;
	init_completion(&r->soc_update);
	ret = request_irq(irq, gen3_soc_update, IRQF_NO_AUTOEN, "gen3-soc-update",
			  &r->soc_update);
	if (!ret) {
		/* qpnpint_irq_unmask clears the latch only for a masked line.
		 * Don't let a lazy disable replay an old update on the next prime.
		 * The IRQ core clears this flag when the last action is freed.
		 */
		irq_set_status_flags(irq, IRQ_DISABLE_UNLAZY);
		r->soc_irq = irq;
	}
	return ret;
}

static int gen3_wait_update(struct gen3_sample *s)
{
	struct pmi8998_report *r = s->report;
	long waited;
	int tries, ret;

	if (!r->soc_irq) {
		ret = gen3_request_update(r);
		if (ret)
			return ret;
	}
	reinit_completion(&r->soc_update);
	/* The SPMI arbiter clears a stale latch when unmasking the IRQ. */
	enable_irq(r->soc_irq);
	for (tries = 0; tries < 2; tries++) {
		waited = wait_for_completion_interruptible_timeout(&r->soc_update,
								  msecs_to_jiffies(1500));
		if (waited) {
			ret = waited < 0 ? waited : 0;
			break;
		}
		ret = gen3_verify(s);
		if (ret)
			break;
		ret = -ETIMEDOUT;
	}
	disable_irq(r->soc_irq);
	return ret ?: gen3_verify(s);
}

/* SOC_UPDATE can take seconds. Reject a stale learning decision before
 * committing its anchor, even while exclusive access remains valid.
 */
static int gen3_confirm_event(struct gen3_sample *s)
{
	const struct pmi8998_event *e = s->event;
	struct pmi8998_event live;
	int ret;

	if (!s->report->owner.native_events)
		return 0;
	ret = monterey_gauge_event(s->report->map, &live);
	if (ret)
		return ret;
	if (live.status != e->status || live.input != e->input || live.done != e->done ||
	    live.qnovo != e->qnovo || live.temp < e->min_temp || live.temp > e->max_temp)
		return -ESTALE;
	return 0;
}

/*
 * An edge can still be pending when we sample the live registers,
 * especially after sleep or a SOC_UPDATE wait. Read INT_LATCHED_STS
 * without acknowledging the IRQ.
 * A clear latch cannot establish continuity. The owner must still
 * account for acknowledged or coalesced transitions across sleep.
 */
static int gen3_check_session(struct gen3_sample *s)
{
	static const struct {
		unsigned int reg;
		u8 mask;
	} watches[] = {
		{ 0x4018, BIT(1) },		/* SOC ready */
		{ 0x4118, BIT(3) | BIT(6) },	/* Battery missing, temperature */
		{ 0x1018, BIT(1) },		/* Charge state */
		{ 0x1318, BIT(4) },		/* USB plugin */
		{ 0x1418, BIT(4) },		/* DC plugin */
	};
	struct pmi8998_report *r = s->report;
	unsigned int i, val;
	int ret;

	if (r->owner.check_pack) {
		ret = r->owner.check_pack(r->map, r->owner.vs1_id_kohm);
		if (ret)
			return ret;
	}
	if (!r->owner.acquired_generation)
		return gen3_verify(s);

	for (i = 0; i < ARRAY_SIZE(watches); i++) {
		ret = regmap_read(s->report->map, watches[i].reg, &val);
		if (ret)
			return ret;
		if (val & watches[i].mask)
			return -ESTALE;
	}

	return gen3_verify(s);
}

static int gen3_prime(void *ctx, s32 cc)
{
	struct gen3_sample *s = ctx;
	struct pmi8998_report_owner *o = &s->report->owner;
	u32 actual;
	int ret = gen3_verify(s);

	if (ret || o->prime)
		return ret ?: o->prime(o->ctx, cc);
	ret = gen3_wait_update(s);
	if (ret)
		return ret;
	ret = gen3_confirm_event(s);
	if (!ret)
		ret = gen3_check_session(s);
	if (ret)
		return ret;
	ret = pmi8998_session_commit(s->ima, 96, cc);
	if (ret)
		return ret;
	ret = gen3_word(s, 96, &actual);
	return ret ?: (actual == (u32)cc ? 0 : -EIO);
}

static int gen3_capacity(struct gen3_sample *s, u32 *mah)
{
	u32 backup, actual;
	int ret;

	ret = gen3_word(s, 74, &backup);
	if (ret)
		return ret;
	ret = gen3_word(s, 117, &actual);
	if (ret)
		return ret;
	if ((u16)backup != (u16)actual)
		return -ENODATA;
	*mah = (u16)backup;
	return 0;
}

static int gen3_save(void *ctx, u32 mah)
{
	struct gen3_sample *s = ctx;
	struct pmi8998_report_owner *o = &s->report->owner;
	u32 readback;
	int ret;

	ret = gen3_check_session(s);
	if (ret)
		return ret;
	if (o->save) {
		ret = o->save(o->ctx, mah);
	} else {
		ret = pmi8998_session_commit(s->ima, 74, mah);
		if (ret)
			return ret;
		ret = gen3_word(s, 74, &readback);
		if (ret || (u16)readback != mah)
			return ret ?: -EIO;
		ret = gen3_check_session(s);
		if (ret)
			return ret;
		ret = pmi8998_session_commit(s->ima, 117, mah);
	}
	if (ret)
		return ret;
	ret = gen3_capacity(s, &readback);
	if (ret)
		return ret;
	return readback == mah ? 0 : -EIO;
}

static const struct pmi8998_learning_ops gen3_ops = {
	.batt_soc = gen3_soc,
	.counter = gen3_cc,
	.prime = gen3_prime,
	.save = gen3_save,
};

#define GEN3_RESTART	0x4048
#define GEN3_GO		BIT(0)

/* Only a dedicated native grant can replace a pack profile. Keep the
 * invalid integrity byte until a fresh SOC_READY and verified restart.
 */
static int gen3_restart(struct gen3_sample *s)
{
	struct pmi8998_report *r = s->report;
	unsigned int ctl;
	long waited;
	int ret, clear;

	ret = gen3_verify(s);
	if (ret)
		return ret;
	if (regmap_read(r->map, GEN3_RESTART, &ctl) || (ctl & GEN3_GO))
		return -EBUSY;
	reinit_completion(&r->soc_ready);
	WRITE_ONCE(r->restarting, true);
	ret = regmap_update_bits(r->map, GEN3_RESTART, GEN3_GO, GEN3_GO);
	if (!ret) {
		waited = wait_for_completion_interruptible_timeout(&r->soc_ready,
								  msecs_to_jiffies(2000));
		if (waited == -ERESTARTSYS)
			waited = wait_for_completion_interruptible_timeout(&r->soc_ready,
									  msecs_to_jiffies(2000));
		if (waited <= 0)
			ret = waited ?: -ETIMEDOUT;
	}
	/* The owner pins cleanup rights even after a timeout or revocation. */
	clear = regmap_update_bits(r->map, GEN3_RESTART, GEN3_GO, 0);
	WRITE_ONCE(r->restarting, false);
	if (clear || regmap_read(r->map, GEN3_RESTART, &ctl) || (ctl & GEN3_GO))
		return -EUCLEAN;
	return ret ?: gen3_verify(s);
}

static int gen3_transfer_check(void *ctx)
{
	return gen3_verify(ctx);
}

static int gen3_reload(struct gen3_sample *s, u32 meta, const u8 *live, u32 crc)
{
	struct pmi8998_report *r = s->report;
	const struct pmi8998_report_owner *o = &r->owner;
	u8 image[224], readback[224];
	u32 check;
	unsigned int ctl;
	int ret;

	if (!o->allow_profile_reload || !o->reload_image || !o->acquired_generation ||
	    r->timers != GEN3_INIT || !r->watches[1].irq)
		return -ESTALE;
	memcpy(image, *o->reload_image, sizeof(image));
	if ((crc32_le(~0U, image, sizeof(image)) ^ ~0U) != crc ||
	    memcmp(image, *o->vs1_profile, 148) || image[223])
		return -EINVAL;
	if (meta & BIT(0)) {
		image[40] = live[40];
		image[108] = live[108];
	}
	if (regmap_read(r->map, GEN3_RESTART, &ctl) || (ctl & GEN3_GO))
		return -EBUSY;

	/* Resolve the IRQ before changing SRAM. Subsequent retries require a
	 * new owner attachment. Never leave the old valid marker on torn data.
	 */
	if (!r->soc_irq) {
		ret = gen3_request_update(r);
		if (ret)
			return ret;
	}
	ret = gen3_wait_update(s);
	if (!ret)
		ret = gen3_confirm_event(s);
	if (!ret)
		ret = gen3_check_session(s);
	if (!ret)
		ret = gen3_word(s, 79, &check);
	if (ret || check != meta)
		return ret ?: -ESTALE;
	if (meta >> 24) {
		ret = gen3_verify(s);
		if (!ret)
			ret = pmi8998_session_integrity(s->ima, 0);
		if (!ret)
			ret = gen3_word(s, 79, &check);
		if (ret || check != (meta & 0x00ffffff))
			return ret ?: -EIO;
	}
	ret = gen3_verify(s);
	if (!ret)
		ret = pmi8998_session_profile(s->ima, image, gen3_transfer_check, s);
	if (!ret)
		ret = gen3_verify(s);
	if (!ret)
		ret = pmi8998_session_read(s->ima, 24, readback, sizeof(readback) / 4);
	if (ret || memcmp(image, readback, sizeof(image)))
		return ret ?: -EIO;

	ret = gen3_restart(s);
	if (!ret)
		ret = gen3_confirm_event(s);
	if (!ret)
		ret = gen3_verify(s);
	if (!ret)
		ret = pmi8998_session_read(s->ima, 24, readback, 148 / 4);
	if (ret || memcmp(image, readback, 148))
		return ret ?: -EIO;
	ret = gen3_word(s, 79, &check);
	if (ret || (check >> 24))
		return ret ?: -ESTALE;
	ret = gen3_verify(s);
	if (!ret)
		ret = pmi8998_session_integrity(s->ima, 9);
	if (!ret)
		ret = gen3_word(s, 79, &meta);
	return ret ?: (meta == (check | (9U << 24)) ? 0 : -EIO);
}

/* Match the board-selected profile, with the two RCONN bytes handled as
 * in fg_update_batt_profile(). Only the first sample may replace it.
 */
static int gen3_profile(struct gen3_sample *s)
{
	const struct pmi8998_report_owner *owner = &s->report->owner;
	const u8 *expected = *owner->vs1_profile;
	u8 live[148];
	u32 crc, full_crc, meta, check;
	bool valid;
	int ret, i;

	switch (owner->vs1_id_kohm) {
	case 10:
		crc = 0xc1c4fffb;
		full_crc = 0x00459d34;
		break;
	case 15:
		crc = 0xe190172b;
		full_crc = 0x1d5791d3;
		break;
	case 19:
		crc = 0xf60f4f1e;
		full_crc = 0xe3ca2592;
		break;
	case 30:
	case 100:
		crc = 0xba19af1c;
		full_crc = 0x497fae3d;
		break;
	default:
		return -ENODEV;
	}
	if ((crc32_le(~0U, expected, sizeof(live)) ^ ~0U) != crc)
		return -EINVAL;
	ret = gen3_word(s, 79, &meta);
	if (ret)
		return ret;
	valid = (meta >> 24) == 3 || (meta >> 24) == 7 || (meta >> 24) == 9;
	if (!valid && !owner->reload_image)
		return -ENODATA;
	ret = gen3_verify(s);
	if (ret)
		return ret;
	ret = pmi8998_session_read(s->ima, 24, live, sizeof(live) / 4);
	if (ret)
		return ret;
	for (i = 0; i < sizeof(live); i++) {
		if ((meta & BIT(0)) && (i == 40 || i == 108))
			continue;
		if (live[i] != expected[i])
			valid = false;
	}
	ret = gen3_word(s, 79, &check);
	if (ret || meta != check)
		return ret ?: -ESTALE;
	return valid ? 0 : gen3_reload(s, meta, live, full_crc);
}

/* Only the initial attach may recover capacity. The backup is authoritative
 * across reboot. An unexplained change in a running session is still fatal.
 */
static int gen3_restore(struct gen3_sample *s)
{
	const u8 *profile = *s->report->owner.vs1_profile;
	u32 nominal = get_unaligned_le16(profile + (58 - 24) * 4);
	u32 backup, actual, check, mah;
	int ret;

	if (!nominal || nominal > 32767)
		return -ENODATA;
	ret = gen3_word(s, 74, &backup);
	if (ret)
		return ret;
	ret = gen3_word(s, 117, &actual);
	if (ret)
		return ret;

	mah = (u16)backup;
	if (mah < nominal - nominal / 2 || mah > nominal + nominal / 2)
		mah = nominal;
	if (mah == (u16)backup && mah == (u16)actual)
		return 0;
	ret = gen3_word(s, 74, &check);
	if (ret || (u16)check != (u16)backup)
		return ret ?: -ESTALE;
	ret = gen3_word(s, 117, &check);
	if (ret || (u16)check != (u16)actual)
		return ret ?: -ESTALE;
	ret = gen3_confirm_event(s);
	return ret ?: gen3_save(s, mah);
}

/* Track the first charging sample in each eighth of the raw SOC range.
 * As on Gen3 an increment requires a gain strictly greater than two.
 */
static int gen3_track_cycles(struct gen3_sample *s, u8 *buckets)
{
	struct pmi8998_report *r = s->report;
	const struct pmi8998_event *e = s->event;
	u32 soc, word;
	int ret, i;

	ret = gen3_soc(s, &soc);
	if (ret)
		return ret;
	soc >>= 24;
	if (e->status == POWER_SUPPLY_STATUS_CHARGING) {
		i = soc / 32;
		if (!(r->started & BIT(i))) {
			r->started |= BIT(i);
			r->initial_soc[i] = soc;
		}
	} else if (e->done || !e->input) {
		for (i = 0; i < 8; i++) {
			if (!(r->started & BIT(i)) || soc <= r->initial_soc[i] + 2)
				continue;
			ret = gen3_confirm_event(s);
			if (!ret)
				ret = gen3_verify(s);
			if (ret)
				return ret;
			word = get_unaligned_le32(buckets + (i / 2) * 4);
			ret = pmi8998_session_cycle(s->ima, i, word);
			if (ret)
				return ret;
			put_unaligned_le32(word + BIT(16 * (i & 1)), buckets + (i / 2) * 4);
			r->started &= ~BIT(i);
		}
	}
	return 0;
}

/* PMI8998 timer pairs from msm-pmi8998.dtsi and fg_esr_timer_config(). */
static int gen3_timers(struct gen3_sample *s)
{
	struct pmi8998_report *r = s->report;
	bool end = s->event->input && s->event->done;
	u32 max_cycles = r->timers == GEN3_SLEEP ? 256 : 96;
	u32 retry = end && r->timers != GEN3_INIT ? 0 : max_cycles;
	u32 charge = 96;
	int ret;

	ret = gen3_confirm_event(s);
	if (!ret)
		ret = gen3_verify(s);
	if (!ret)
		ret = pmi8998_session_esr(s->ima, false, max_cycles | (retry << 16));
	if (ret || (r->timers == GEN3_RESUME && !s->event->input))
		return ret;
	if (r->timers == GEN3_RESUME && !end)
		charge = 16 | (8 << 16);
	ret = gen3_verify(s);
	return ret ?: pmi8998_session_esr(s->ima, true, charge);
}

/* Gen3 restores eight little-endian buckets from SRAM words 75..78. */
static int gen3_cycles(struct gen3_sample *s)
{
	unsigned int i, total = 0;
	u8 buckets[16];
	int ret;

	ret = gen3_verify(s);
	if (ret)
		return ret;
	ret = pmi8998_session_read(s->ima, 75, buckets, 4);
	if (ret)
		return ret;
	if (s->report->owner.vs1_profile) {
		ret = gen3_track_cycles(s, buckets);
		if (ret)
			return ret;
	}
	for (i = 0; i < sizeof(buckets); i += 2)
		total += get_unaligned_le16(buckets + i);
	s->cycles = DIV_ROUND_CLOSEST(total, 8);
	return 0;
}

static int gen3_sample_locked(struct pmi8998_ima *ima, void *ctx)
{
	struct gen3_sample *s = ctx;
	struct pmi8998_report *r = s->report;
	const struct pmi8998_event *e = s->event;
	struct pmi8998_transition t = {
		.status = e->status, .prev_status = r->status, .temp = e->temp,
		.min_temp = e->min_temp, .max_temp = e->max_temp,
		.start_pct = e->start_pct, .max_inc = e->max_inc, .max_dec = e->max_dec,
		.max_limit = e->max_limit, .min_limit = e->min_limit,
		.done = e->done, .input = e->input, .qnovo = e->qnovo,
	};
	u32 mah, nominal;
	int ret;

	if (e->missing || e->status < POWER_SUPPLY_STATUS_CHARGING ||
	    e->status > POWER_SUPPLY_STATUS_FULL || e->min_temp > e->max_temp ||
	    e->start_pct > 100)
		return -ENODATA;

	s->ima = ima;
	if (r->owner.native_events) {
		ret = pmi8998_session_idle(ima);
		if (ret)
			return ret;
		if (r->owner.acquired_generation) {
			ret = gen3_verify(s);
			if (!ret)
				ret = pmi8998_session_prepare(ima);
			if (ret)
				return ret;
		}
	}
	if (r->owner.vs1_profile && r->timers != GEN3_NORMAL) {
		ret = gen3_profile(s);
		if (!ret && r->timers == GEN3_INIT)
			ret = gen3_restore(s);
		if (ret)
			return ret;
	}
	ret = gen3_capacity(s, &mah);
	if (ret)
		return ret;
	if (!r->state.learned_uah) {
		ret = gen3_word(s, 58, &nominal);
		if (ret)
			return ret;
		ret = pmi8998_learning_load(&r->state, (u16)nominal, mah, mah);
		if (ret)
			return ret;
	} else if (r->state.learned_uah / 1000 != mah) {
		return -ESTALE;
	}

	ret = gen3_cycles(s);
	if (ret)
		return ret;
	if (r->owner.verify_prime)
		r->state.primed = true;
	else
		ret = pmi8998_learning_update(&r->state, &t, &gen3_ops, s);
	/* Temperature outside the learning window aborts this cycle only.
	 * Keep independently verified capacity and any prior valid prime.
	 */
	if (ret == -ERANGE && (e->temp < e->min_temp || e->temp > e->max_temp))
		ret = 0;
	if (ret)
		return ret;
	if (r->state.primed) {
		ret = pmi8998_learning_counter(&r->state, &gen3_ops, s, &s->counter);
		if (ret)
			return ret;
	}
	if (r->owner.vs1_profile && r->timers != GEN3_NORMAL) {
		ret = gen3_timers(s);
		if (ret)
			return ret;
	}
	return gen3_verify(s);
}

static int gen3_update(struct pmi8998_report *r, const struct pmi8998_event *event)
{
	struct gen3_sample sample = { .report = r, .event = event };
	struct pmi8998_event live;
	u64 inputs, temperatures, states;
	int ret;

	if (r->paused)
		return -EBUSY;
	if (r->failed)
		return -ESTALE;
	scoped_guard(mutex, &r->lock) {
		sample.expires = r->expires ?: r->retained_until;
		r->expires = 0;
		r->retained_until = 0;
	}
	if (r->owner.native_events) {
		sample.changes = atomic64_read(&r->changes);
		sample.inputs = atomic64_read(&r->inputs);
		sample.temperatures = atomic64_read(&r->temperatures);
		sample.states = atomic64_read(&r->states);
		if (r->timers == GEN3_RESUME &&
		    ((r->owner.retained && r->owner.retained(r->owner.ctx, r->generation)) ||
		     ktime_get_boottime_ns() >= sample.expires)) {
			r->failed = true;
			return -ESTALE;
		}
		ret = monterey_gauge_event(r->map, &live);
		if (ret) {
			r->failed = true;
			return ret;
		}
		/* Count delivered edges across frozen work and the retained
		 * callback. Two changes of one type can hide an intermediate
		 * status, unplug or excursion outside the learning window.
		 */
		inputs = sample.inputs - r->last_input;
		temperatures = sample.temperatures - r->last_temp;
		states = sample.states - r->last_state;
		/* Preserve the previous status so an unchanged level cannot
		 * start a cycle or re-prime the counter on thaw.
		 */
		if (inputs > 1 || states > 1 || temperatures > 1 ||
		    (r->timers == GEN3_RESUME && r->owner.discard_history)) {
			r->state.active = false;
			r->state.primed = false;
			r->state.init_uah = 0;
			r->state.init_cc = 0;
			r->started = 0;
		}
		sample.event = event = &live;
	}
	/* MEM_IF setup itself touches hardware. Verify before requesting it. */
	ret = event ? gen3_verify(&sample) : -EINVAL;
	if (!ret)
		ret = gen3_check_session(&sample);
	if (!ret)
		ret = pmi8998_ima_run(r->map, gen3_sample_locked, &sample);
	if (!ret)
		ret = gen3_check_session(&sample);
	if (ret) {
		/* Require a fresh, verified attach after any ambiguous transfer. */
		r->failed = true;
		return ret < 0 ? ret : -EIO;
	}
	r->timers = GEN3_NORMAL;
	r->status = event->status;
	guard(mutex)(&r->lock);
	r->published = sample.changes;
	r->last_input = sample.inputs;
	r->last_temp = sample.temperatures;
	r->last_state = sample.states;
	r->expires = sample.expires;
	r->cycles = sample.cycles;
	r->full = r->state.learned_uah;
	r->counter = sample.counter;
	r->primed = r->state.primed;
	return 0;
}

int pmi8998_report_update(struct pmi8998_report *r, const struct pmi8998_event *event)
{
	if (r->owner.native_events && event)
		return -EINVAL;
	guard(mutex)(&r->update_lock);
	return gen3_update(r, event);
}

int pmi8998_report_suspend(struct pmi8998_report *r)
{
	int ret;

	if (!r->owner.native_events || !pmi8998_sleep_policy(&r->owner) ||
	    (r->owner.discard_history && (!r->owner.acquired_generation ||
					  !r->owner.vs1_profile || !r->owner.native_writes)))
		return -EOPNOTSUPP;
	/* Owner serializes PM and detach. Drain before taking update_lock. */
	if (r->paused)
		return -EBUSY;
	disable_delayed_work_sync(&r->work);
	guard(mutex)(&r->update_lock);
	r->timers = GEN3_SLEEP;
	ret = gen3_update(r, NULL);
	if (ret)
		return ret;
	scoped_guard(mutex, &r->lock) {
		r->retained_until = r->expires;
		r->expires = 0;
	}
	r->paused = true;
	return 0;
}

int pmi8998_report_resume(struct pmi8998_report *r)
{
	int ret;

	guard(mutex)(&r->update_lock);
	if (!r->paused)
		return -EINVAL;
	r->paused = false;
	r->timers = GEN3_RESUME;
	ret = gen3_update(r, NULL);
	if (ret)
		return ret;
	enable_delayed_work(&r->work);
	mod_delayed_work(system_freezable_power_efficient_wq, &r->work, 0);
	return 0;
}

static void gen3_refresh(struct work_struct *work)
{
	struct pmi8998_report *r = container_of(to_delayed_work(work),
						struct pmi8998_report, work);
	struct pmi8998_event event = {};
	int ret;

	guard(mutex)(&r->update_lock);
	if (r->failed)
		return;
	ret = r->owner.native_events ? 0 : r->owner.snapshot(r->owner.ctx, &event);
	/* Withdraw all properties on a missing or ambiguous event. */
	ret = gen3_update(r, ret ? NULL : &event);
	if (!ret)
		queue_delayed_work(system_freezable_power_efficient_wq, &r->work,
				   msecs_to_jiffies(5000));
}

static int gen3_changed(struct notifier_block *nb, unsigned long action, void *data)
{
	struct pmi8998_report *r = container_of(nb, struct pmi8998_report, notifier);

	if (action == PSY_EVENT_PROP_CHANGED && data == r->battery)
		mod_delayed_work(system_freezable_power_efficient_wq, &r->work, 0);
	return NOTIFY_OK;
}

static int gen3_property(struct power_supply *psy, const struct power_supply_ext *ext,
			 void *data, enum power_supply_property prop,
			 union power_supply_propval *val)
{
	struct pmi8998_report *r = data;

	guard(mutex)(&r->lock);
	if (READ_ONCE(r->invalidated) || atomic64_read(&r->changes) != r->published ||
	    atomic64_read(&r->inputs) != r->last_input ||
	    atomic64_read(&r->temperatures) != r->last_temp ||
	    atomic64_read(&r->states) != r->last_state ||
	    ktime_get_boottime_ns() >= r->expires)
		return -ENODATA;
	switch (prop) {
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		val->intval = r->cycles;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = r->full;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		if (!r->primed)
			return -ENODATA;
		val->intval = r->counter;
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property gen3_props[] = {
	POWER_SUPPLY_PROP_CHARGE_FULL, POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
};

static const struct power_supply_ext gen3_ext = {
	.name = "pmi8998-gen3",
	.properties = gen3_props,
	.num_properties = ARRAY_SIZE(gen3_props),
	.get_property = gen3_property,
};

struct pmi8998_report *pmi8998_report_attach(struct power_supply *battery, struct regmap *map,
					     const struct pmi8998_report_owner *owner,
					     const struct pmi8998_event *event)
{
	struct pmi8998_report *r;
	int ret;

	if (!battery || !battery->dev.parent || battery->desc->type != POWER_SUPPLY_TYPE_BATTERY ||
	    !map || !owner || !owner->verify ||
	    (owner->vs1_profile && (!owner->native_events || !owner->native_writes)) ||
	    (owner->native_events ? (event || owner->snapshot) : !event))
		return ERR_PTR(-EINVAL);
	if (owner->verify_prime) {
		if (owner->native_writes || owner->prime || owner->save ||
		    (!owner->snapshot && !owner->native_events))
			return ERR_PTR(-EINVAL);
	} else if (owner->native_writes ? (owner->prime || owner->save) :
					 (!owner->prime || !owner->save))
		return ERR_PTR(-EINVAL);
	r = kzalloc_obj(*r);
	if (!r)
		return ERR_PTR(-ENOMEM);
	r->battery = battery;
	r->map = map;
	r->owner = *owner;
	r->generation = owner->acquired_generation;
	r->retained_until = owner->acquired_until;
	r->timers = GEN3_INIT;
	mutex_init(&r->lock);
	mutex_init(&r->update_lock);
	if (owner->acquired_generation && (!owner->vs1_profile || !owner->acquired_until)) {
		ret = -EINVAL;
		goto free_report;
	}
	/* Reserve the properties before any potentially persistent action. */
	ret = power_supply_register_extension(battery, &gen3_ext, battery->dev.parent, r);
	if (ret)
		goto free_report;
	mutex_lock(&r->update_lock);
	if (owner->snapshot || owner->native_events) {
		INIT_DELAYED_WORK(&r->work, gen3_refresh);
		r->notifier.notifier_call = gen3_changed;
		ret = power_supply_reg_notifier(&r->notifier);
		if (ret) {
			mutex_unlock(&r->update_lock);
			goto unregister;
		}
	}
	ret = owner->acquired_generation ? gen3_watch_events(r) : 0;
	/* Reserve SOC_UPDATE before restore or timer writes, even when
	 * the first sample does not yet require a prime.
	 */
	if (!ret && owner->acquired_generation)
		ret = gen3_request_update(r);
	if (!ret)
		ret = gen3_update(r, event);
	if (ret)
		r->failed = true;
	if (!ret && (owner->snapshot || owner->native_events))
		queue_delayed_work(system_freezable_power_efficient_wq, &r->work,
				   msecs_to_jiffies(5000));
	mutex_unlock(&r->update_lock);
	if (!ret)
		return r;
	if (owner->snapshot || owner->native_events) {
		power_supply_unreg_notifier(&r->notifier);
		disable_delayed_work_sync(&r->work);
		gen3_unwatch(r);
	}
unregister:
	power_supply_unregister_extension(battery, &gen3_ext);
free_report:
	if (r->soc_irq)
		free_irq(r->soc_irq, &r->soc_update);
	kfree(r);
	return ERR_PTR(ret);
}

void pmi8998_report_detach(struct pmi8998_report *r)
{
	if (r->owner.snapshot || r->owner.native_events) {
		power_supply_unreg_notifier(&r->notifier);
		disable_delayed_work_sync(&r->work);
		gen3_unwatch(r);
	}
	power_supply_unregister_extension(r->battery, &gen3_ext);
	if (r->soc_irq)
		free_irq(r->soc_irq, &r->soc_update);
	kfree(r);
}
