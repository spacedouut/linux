/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PMI8998_SESSION_H
#define PMI8998_SESSION_H

#include <linux/types.h>

struct regmap;
struct pmi8998_ima;

/*
 * Call only with exclusive access. The callback may sleep, may not
 * reenter, and must discard the session before returning.
 */
int pmi8998_ima_run(struct regmap *map,
		    int (*fn)(struct pmi8998_ima *ima, void *ctx), void *ctx);
int pmi8998_session_prepare(struct pmi8998_ima *ima);
int pmi8998_session_idle(struct pmi8998_ima *ima);
int pmi8998_session_read(struct pmi8998_ima *ima, u8 word, u8 *data, unsigned int words);
int pmi8998_session_commit(struct pmi8998_ima *ima, u8 word, u32 value);
int pmi8998_session_cycle(struct pmi8998_ima *ima, unsigned int bucket, u32 previous);
int pmi8998_session_esr(struct pmi8998_ima *ima, bool charging, u32 timers);
/* Verify the grant immediately before each word without reentering MEM_IF. */
int pmi8998_session_profile(struct pmi8998_ima *ima, const u8 data[224],
			     int (*verify)(void *ctx), void *ctx);
int pmi8998_session_integrity(struct pmi8998_ima *ima, u8 value);
#endif
