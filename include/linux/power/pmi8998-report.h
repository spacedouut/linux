/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PMI8998_REPORT_H
#define PMI8998_REPORT_H

#include <linux/types.h>

struct power_supply;
struct regmap;
struct pmi8998_report;

/*
 * The owner pins the Gen3 battery, its verified pack/profile, exclusive
 * access and reset generation through detach. Serialize updates and detach.
 * Call on each transition and refresh before consuming a counter sample.
 * Detach before pack removal, reset, ownership loss or unprotected sleep.
 * No callback may reenter the supply or IMA. The owner handles recovery.
 */
struct pmi8998_event {
	int status, temp, min_temp, max_temp;
	u32 start_pct, max_inc, max_dec, max_limit, min_limit;
	bool missing, done, input, qnovo;
};

int monterey_gauge_event(struct regmap *map, struct pmi8998_event *event);

struct pmi8998_report_owner {
	void *ctx;
	/* Installed by the pack driver after fresh VS1 identification. */
	int (*check_pack)(struct regmap *map, int id_kohm);
	/* Revalidate pack, learning settings, measurement and exclusive grant. */
	int (*verify)(void *ctx, u64 *generation, u64 *expires_boottime_ns);
	/* Synchronous, SOC_UPDATE-aligned prime with hardware confirmation. */
	int (*prime)(void *ctx, s32 cc);
	/* Persist both backup and actual capacity, in that order. */
	int (*save)(void *ctx, u32 mah);
	/*
	 * Alternative to prime/save. Explicitly grant native Gen3 writes.
	 * Grant exclusive SOC_UPDATE IRQ access on the battery parent.
	 * Pin ownership and pack through the transfer and all cleanup.
	 */
	bool native_writes;
	/*
	 * Optional VS1 native maintenance grant. Pin the 148-byte board
	 * profile prefix through detach. In addition to learning, authorize
	 * startup restoration, cycle buckets and suspend/resume ESR timers.
	 * The provider still verifies the physical pack on every refresh.
	 */
	const u8 (*vs1_profile)[148];
	int vs1_id_kohm;
	/* acquire_vs1 only. Additional authority to replace the entire
	 * pack profile (including capacity and cycles) and restart Gen3.
	 * Pin exclusive access and cleanup through release. The battery
	 * driver sets reload_image from the selected VS1 board data.
	 */
	bool allow_profile_reload;
	const u8 (*reload_image)[224];
	/* Preserve the original acquisition through the first SRAM read. */
	u64 acquired_generation, acquired_until;
	/* Use live VS1 SMB2 events and Gen3 defaults. Supply no event or snapshot. */
	bool native_events;
	/* Confirm continuous grant, pack, CC_SOC_SW and learning history
	 * over sleep, including absence of missed learning transitions.
	 */
	int (*retained)(void *ctx, u64 generation);
	/* Alternative for acquired VS1 sessions only. Keep exclusive access,
	 * pack and generation pinned over sleep but discard all volatile
	 * learning history. Never infer a prime from surviving SRAM.
	 */
	bool discard_history;
	/*
	 * Optional fresh event on battery notification. Serialize owner
	 * callbacks with IRQ-driven refreshes. Detach drains pending work.
	 */
	int (*snapshot)(void *ctx, struct pmi8998_event *event);
	/*
	 * Observe an already synchronized counter without learning or SRAM
	 * commits. Return zero only for a confirmed CC_SOC_SW prime
	 * for this generation. Require snapshot and no write permissions.
	 */
	int (*verify_prime)(void *ctx, u64 generation);
};

static inline bool pmi8998_sleep_policy(const struct pmi8998_report_owner *owner)
{
	return owner->discard_history ? !owner->retained : !!owner->retained;
}

/* Trusted board provider, pinned until unbind or driver removal.
 * acquire must pin exclusive access, pack/profile and IRQ rights.
 * On failure acquire owns its cleanup. release runs after all IMA and
 * notifier activity stops. No callback may take the battery device lock.
 */
struct monterey_gauge_provider {
	void *ctx;
	int (*acquire)(void *ctx, int id_kohm, struct pmi8998_report_owner *owner);
	void (*release)(void *ctx);
	/* Alternative to acquire. Pin the physical pack, exclusive access,
	 * exclusive gauge, SMB2 state and input wake IRQs, RRADC and
	 * battery-missing detector through release. Supply
	 * native events, native writes, verify and a sleep policy. The battery
	 * driver selects the profile. Never infer a grant from a DT match.
	 */
	int (*acquire_vs1)(void *ctx, struct pmi8998_report_owner *owner);
};

/* Built-in board code only, before battery probe. The provider and its
 * context must have static lifetime, including across driver rebind.
 */
int monterey_gauge_boot_provider(const struct monterey_gauge_provider *provider);

int monterey_gauge_bind(struct power_supply *battery,
			const struct monterey_gauge_provider *provider, bool bind);

struct pmi8998_report *pmi8998_report_attach(struct power_supply *battery, struct regmap *map,
					     const struct pmi8998_report_owner *owner,
					     const struct pmi8998_event *event);
int pmi8998_report_update(struct pmi8998_report *r, const struct pmi8998_event *event);
/* Native events only. Serialize with updates and detach. Keep the grant
 * pinned throughout sleep. On any PM error detach before further use.
 */
int pmi8998_report_suspend(struct pmi8998_report *r);
int pmi8998_report_resume(struct pmi8998_report *r);
void pmi8998_report_detach(struct pmi8998_report *r);

#endif
