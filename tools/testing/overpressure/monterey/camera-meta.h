/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAMERA_META_H
#define CAMERA_META_H

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>

/* At 60 Hz this crosses one sensor counter wrap and nine pulse ID wraps. */
enum { CAMERAS = 4, SETS = 300, SKIP = 3, FRAMES = SETS + SKIP, PREFIX = 90 };

struct frame {
	uint64_t delivered;
	uint8_t id, tag, counter, gain;
	uint16_t exposure;
};

struct pulse {
	uint64_t received, hub_us;
	uint32_t counter;
	uint8_t id;
};

struct samples {
	struct frame frames[CAMERAS][FRAMES];
	struct pulse pulses[SETS];
	unsigned int count[CAMERAS], npulses;
};

static struct frame decode(const volatile uint8_t *row, uint64_t delivered)
{
	return (struct frame) {
		.delivered = delivered,
		.id = row[82] >> 4,
		.tag = row[80] & 2 ? 0 : row[82] & 15,
		.counter = row[89],
		.exposure = (row[6] << 8) | row[7],
		.gain = row[3],
	};
}

static int mismatch(const char *what, int cam, int index)
{
	fprintf(stderr, "%s camera=%d index=%d\n", what, cam, index);
	return -1;
}

/* Never realign after the initial shared pair. Counters are sensor-local. */
static int align_start(const struct samples *s, int first[CAMERAS])
{
	for (int n = 0; n <= SKIP; n++) {
		int id = s->frames[0][n].id;
		int c;

		for (c = 0; c < CAMERAS; c++) {
			int k;

			for (k = 0; k <= SKIP; k++) {
				const struct frame *f = &s->frames[c][k];

				if (f[0].tag == 0 && f[1].tag == 1 &&
				    f[0].id == id && f[1].id == id)
					break;
			}
			if (k > SKIP)
				break;
			first[c] = k;
		}
		if (c == CAMERAS)
			return id;
	}
	return -1;
}

static int validate(const struct samples *s)
{
	int first[CAMERAS], id, p = -1;
	uint64_t worst = 0, gap = 0;
	uint64_t slowest = 0, min_dt = UINT64_MAX, max_dt = 0;

	for (int c = 0; c < CAMERAS; c++) {
		if (s->count[c] != FRAMES)
			return mismatch("incomplete", c, s->count[c]);
		for (int n = 1; n < FRAMES; n++) {
			const struct frame *f = &s->frames[c][n];

			if ((uint8_t)(f->counter - f[-1].counter) != 1)
				return mismatch("counter jump", c, n);
			if (f->delivered <= f[-1].delivered)
				return mismatch("nonmonotonic timestamp", c, n);
			uint64_t delta = f->delivered - f[-1].delivered;

			if (delta > gap)
				gap = delta;
		}
	}
	id = align_start(s, first);
	if (id < 0 || gap > 40000)
		return mismatch("startup or delivery gap", -1, id);
	for (int c = 0; c < CAMERAS; c++) {
		const struct frame *f = &s->frames[c][first[c]];
		uint64_t duration = f[SETS - 1].delivered - f->delivered;

		if (duration > slowest)
			slowest = duration;
		if (duration * 54 > (SETS - 1) * 1000000ULL)
			return mismatch("rate below 54 Hz", c, SETS);
	}
	for (int n = 0; n < SETS; n++) {
		uint64_t earliest = UINT64_MAX, latest = 0;
		int expected = (id + n / 2) & 15;

		for (int c = 0; c < CAMERAS; c++) {
			const struct frame *f = &s->frames[c][first[c] + n];

			if (f->id != expected || f->tag != (n & 1))
				return mismatch("bad ID/tag", c, n);
			if (n >= 10 && f->tag && (f->gain != 32 || f->exposure < 210 ||
						  f->exposure > 212))
				return mismatch("tag 1 exposure/gain", c, n);
			if (f->delivered < earliest)
				earliest = f->delivered;
			if (f->delivered > latest)
				latest = f->delivered;
		}
		if (latest - earliest > 8000)
			return mismatch("delivery skew", -1, n);
		if (latest - earliest > worst)
			worst = latest - earliest;

		/* received is host FIFO read time, not the shutter instant. */
		if (n == 0) {
			for (unsigned int j = 0; j < s->npulses; j++) {
				const struct pulse *pulse = &s->pulses[j];

				if (pulse->id == expected &&
				    pulse->received <= earliest + 10000 &&
				    earliest <= pulse->received + 50000) {
					if (p >= 0)
						return mismatch("ambiguous pulse", -1, n);
					p = j;
				}
			}
		} else if (!(n & 1)) {
			p++;
		}
		if (p < 0 || (unsigned int)p >= s->npulses)
			return mismatch("missing pulse", -1, n);
		const struct pulse *pulse = &s->pulses[p];

		if (pulse->id != expected || pulse->received > earliest + 10000 ||
		    earliest > pulse->received + 50000)
			return mismatch("pulse mismatch", -1, n);
		if (n && !(n & 1)) {
			uint64_t dt = pulse->hub_us - pulse[-1].hub_us;

			if (pulse->counter != pulse[-1].counter + 1U || dt < 32000 || dt > 35000)
				return mismatch("pulse discontinuity", -1, n);
			if (dt < min_dt)
				min_dt = dt;
			if (dt > max_dt)
				max_dt = dt;
		}
	}
	printf("hub_period_us=%" PRIu64 "..%" PRIu64 "\n", min_dt, max_dt);
	printf("sets=%d pulses=%d min_millihz=%" PRIu64 " max_skew_us=%" PRIu64
	       " max_gap_us=%" PRIu64 " skip=%d,%d,%d,%d\n",
	       SETS, SETS / 2, (uint64_t)(SETS - 1) * 1000000000 / slowest,
	       worst, gap, first[0], first[1], first[2], first[3]);
	for (int c = 0; c < CAMERAS; c++) {
		const struct frame *last = &s->frames[c][first[c] + SETS - 1];

		printf("camera=%d dequeued=%u last_tag1_ticks=%u gain_x16=%u\n",
		       c, s->count[c], last->exposure, last->gain);
	}
	return 0;
}
#endif
