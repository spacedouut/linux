/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MONTEREY_POWER_H
#define MONTEREY_POWER_H

#include <linux/types.h>

struct platform_device;
struct pmi8998_sink;
struct regmap;

/*
 * The owner pins exclusive firmware release of MEM_IF, primary limits,
 * USBIN and (for PD) the PHY from entry through successful cleanup. It
 * owns independent isolation, detach/fault IRQs and the expiry timer.
 * Stop synchronously before suspend, removal or returning ownership.
 * Expiry is a future jiffies value. Refresh must fail on stale evidence.
 * generation changes on reattachment, pack or policy change. Profile 0
 * and thermal level 0 are valid, so the validity flag is mandatory.
 */
struct monterey_permit {
	u64 generation;
	unsigned long expires;
	int id_kohm;
	int cycles;
	int profile;
	int thermal_level;
	int fcc_ua;
	int fv_uv;
	int icl_ua;
	bool exclusive;
	bool pack_verified;
	bool votes_valid;
	bool parallel_inactive;
	bool protections_verified;
	bool vbus_5v;
	bool pd_allowed;
};

#define MONTEREY_PROFILE_LEN	148

struct monterey_owner {
	void *ctx;
	/* Approved profile prefix from this pack's board data, never SRAM. */
	const u8 *profile;
	size_t profile_len;
	int (*refresh)(void *ctx, struct monterey_permit *permit);
	/* Independent emergency shutdown on uncertain state or failed cleanup. */
	void (*isolate)(void *ctx);
	/* Report the fixed 5 V contract in mA. Zero withdraws it. */
	void (*contract)(void *ctx, unsigned int ma);
};

/*
 * Sleepable and serialized by the owner. Use the battery child for a
 * standalone reduction and a dedicated PD PHY child for one attachment.
 * Stop PD with pmi8998_sink_stop() before releasing ownership. Keep the
 * callbacks and their context alive through devres release. No reentry.
 */
int monterey_charge_reduce(struct platform_device *pdev, const struct monterey_owner *owner,
			   unsigned int cc);
struct pmi8998_sink *monterey_pd_start(struct platform_device *pdev,
				       const struct monterey_owner *owner, unsigned int cc);

/* Private interface to the read-only Gen3 gauge and VS1 vote tables. */
struct monterey_limits {
	int fcc_ua;
	int fv_uv;
	int voltage_uv;
	int current_ua;
};

int monterey_pack_limits(struct regmap *map, bool v1, const struct monterey_permit *permit,
			 struct monterey_limits *limits);
#endif
