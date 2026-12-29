/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MONTEREY_OTG_H
#define _MONTEREY_OTG_H

#include <linux/types.h>

struct monterey_otg;
struct platform_device;
struct regmap;

/*
 * Use only after exclusive firmware handoff of USBIN, DCIN and OTG.
 * The port owner holds that handoff through successful set_vbus(false).
 * It serializes with sink control, owns detach, fault and PM events and
 * stops the source before relinquishing control. No callback may reenter.
 */
struct monterey_otg_owner {
	void *ctx;
	/*
	 * Return a fresh measured voltage and a nonzero attachment generation.
	 * Fail on detach, lost power role, stale data or missing protection.
	 * Only authorize the VS1 5 V, 1.5 A source. No data-role inference.
	 */
	int (*sample)(void *ctx, u64 *generation, int *vbus_uv);
	/* Add or withdraw the USB input suspend vote, preserving other votes. */
	int (*suspend_input)(void *ctx, bool suspend);
	/* Independent isolation for failed switch-off or ambiguous state. */
	void (*isolate)(void *ctx);
};

struct monterey_otg *monterey_otg_create(struct platform_device *pdev,
					 const struct monterey_otg_owner *owner);
int monterey_otg_set_vbus(struct monterey_otg *otg, bool enable);
int monterey_otg_fault(struct monterey_otg *otg);

bool monterey_otg_matches(struct monterey_otg *otg, struct regmap *map);
int monterey_otg_check_vbus(struct monterey_otg *otg);

/*
 * TYPEC_PMI8998_OTG only. Call after exclusive handoff and source CC
 * negotiation. Pin the sibling OTG device and port through successful off.
 * Serialize with all other power operations. Never reenter from an owner
 * callback. Stop before suspend, unbind or revoking the grant. On -EUCLEAN
 * keep isolation and resources pinned, then retry off. No automatic restart.
 */
int pmi8998_typec_source(struct platform_device *port, struct monterey_otg *otg, bool on);

int monterey_source_try_sink(struct monterey_otg *otg);
int pmi8998_source_lane(struct regmap *map);
int pmi8998_source_stage(struct platform_device *port, struct monterey_otg *otg, bool finish);

struct monterey_source;

struct monterey_source_grant {
	u64 generation;
	unsigned long expires;
	unsigned int mv, ma;
	bool exclusive, protected_source, sink_idle;
};

struct monterey_source_ops {
	/* Opt in only with exclusive PBS, role and debounce ownership.
	 * Pass a fixed expiry for the attachment through partner selection.
	 * Keep cleanup authority on expiry. -EALREADY means peer VBUS.
	 */
	bool try_sink;
	void *ctx;
	/*
	 * Issue one 5 V / 1.5 A Source_Capabilities transaction as DFP.
	 * Return 0 only at SRC_READY, -ENOMSG only for absent GoodCRC.
	 * Acknowledged but incomplete negotiation is a hard error.
	 * Abort on detach or revoke and quiesce the PHY before returning.
	 */
	int (*offer)(void *ctx, u64 generation);
	/* Alternatively, pin the exclusive sibling PD PHY for native offers. */
	struct platform_device *pdphy;
	int (*refresh)(void *ctx, struct monterey_source_grant *grant);
	int (*suspend_input)(void *ctx, bool suspend);
	void (*isolate)(void *ctx);
};

/*
 * Bind once at exclusive charger probe. The independent owner pins both
 * drivers and callbacks through teardown. Refresh attests exclusive
 * control, sink arbitration, protection and allowed limits, not a PD contract.
 * Use a future jiffies deadline and revoke synchronously before expiry,
 * suspend, detach or unbind. Serialize events. Pass a fresh nonzero ID
 * at plain Rd (after Try.SNK if handled externally) and zero to stop,
 * including after automatic trips.
 * Keep isolation on -EUCLEAN or failed stop and retry zero before release.
 */
struct monterey_source *
monterey_source_bind(struct platform_device *charger, struct platform_device *port,
		     const struct monterey_source_ops *ops);
int monterey_source_event(struct monterey_source *src, u64 generation);

#endif
