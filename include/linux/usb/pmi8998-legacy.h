/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PMI8998_LEGACY_H
#define PMI8998_LEGACY_H

#include <linux/mutex.h>
#include <linux/types.h>

/*
 * Optional owner-side SMB2 election. Initialize once per attachment before
 * publication, from the actual live votes. Keep pinned until all users drain.
 * A disabled vote differs from a zero vote. other_ua is the minimum of all
 * remaining limits, including board, cable, contract and protection policy.
 */
struct pmi8998_icl {
	unsigned int other_ua, usb_ua, unknown_ua;
	bool usb, unknown, pd_suspend, otg_suspend, short_block;
};

enum pmi8998_client {
	PMI8998_OTHER,
	PMI8998_USB_PSY,
	PMI8998_PD_SUSPEND,
	PMI8998_OTG_SUSPEND,
};

struct pmi8998_votes {
	struct mutex lock;
	void *ctx;
	u64 generation;
	struct pmi8998_icl live;
	bool failed;
	/*
	 * Revalidate ownership and enforce at most ua before caching the
	 * event. cc is five bytes or NULL. apsd is two bytes or NULL.
	 * Both NULL means an independent voter update. Never raise current
	 * from a recommendation alone or enable HV. No port or vote reentry.
	 * Isolation must be independent, idempotent and non-reentrant.
	 */
	void (*isolate)(void *ctx);
	/* Replaces source and changed together. Same ctx and generation.
	 * Lock order is port then bank. verify must never take bank.lock.
	 */
	struct pmi8998_votes *votes;
	int (*apply)(void *ctx, u64 generation, const struct pmi8998_icl *next,
		     unsigned int ua, const u8 *cc, const u8 *apsd);
};

/* Initialize lock with mutex_init(). Serialize detach against all clients.
 * Replace OTHER atomically, never withdraw it. Suspend clients vote zero.
 * After apply failure discard this bank under isolation after teardown.
 */
int pmi8998_vote_input(struct pmi8998_votes *bank, u64 generation,
		       enum pmi8998_client client, bool enabled, unsigned int ua);

struct platform_device;
struct pmi8998_sink;
struct power_supply;

/*
 * SMB2 voter inputs in microamps, never permission to raise a limit.
 * For legacy SDP establish the USB_PSY floor only if that vote is absent,
 * then withdraw LEGACY_UNKNOWN. Never override an existing USB_PSY vote.
 */
struct pmi8998_legacy_vote {
	unsigned int unknown_ua;
	unsigned int usb_if_absent_ua;
	bool release_unknown;
};

/*
 * One owner per attachment. Pin the Type-C device, USBIN, DPDM, PHY,
 * votes and independent isolation through synchronous cancel. Serialize
 * begin, fallback and cancel outside driver callbacks and device locks.
 * Cancel before starting PD, changing data roles or releasing the IRQs.
 * Callbacks may sleep but must not reenter the port or lock its device.
 * A failed start with -EUCLEAN still owns resources. Keep callbacks and
 * grant pinned and retry cancel until cleanup succeeds. If CC disable
 * remains set, independent owner recovery under isolation is required.
 * A successful suspend detaches the session. Resume needs a fresh grant.
 * The DPDM release must tolerate an ambiguous failed acquisition.
 * No callback may delegate protection to a worker sleeping for 1400 ms.
 */
struct pmi8998_legacy_owner {
	void *ctx;
	/* Pinned USB supply registered by the sibling BATT_INFO child. */
	struct power_supply *usb;
	u64 generation;
	/*
	 * Fail on a changed attachment, stale grant, live PD/source/data,
	 * Try.SNK, CC2 workaround, unsafe voltage, lost protection, or
	 * previously completed legacy detection. During disable, distinguish
	 * the expected VBUS drop from loss of the physical attachment.
	 */
	int (*verify)(void *ctx, u64 generation, bool disabled);
	/* Boot only. Acquire DPDM before APSD and release it at teardown. */
	int (*dpdm)(void *ctx, bool enable);
	/*
	 * Run initial handlers with the cached five bytes. Leave USBIN
	 * source-change to this driver. Arm remaining charger IRQs and
	 * complete post-init, supply and wake checks in ready().
	 */
	int (*initial_status)(void *ctx, const u8 *cc);
	int (*ready)(void *ctx);
	/*
	 * Combine the recommendation with other votes before USB notification.
	 * NULL means no vote change. Never enable HV or exceed a verified
	 * board, contract, cable, thermal or enumeration limit.
	 */
	int (*source)(void *ctx, u8 status, u8 result,
		      const struct pmi8998_legacy_vote *vote);
	/*
	 * Update Type-C before USB notification. Only after a nonboot cycle may
	 * legacy_unknown be withdrawn. Keep VBUS_CC_SHORT on legacy/high Rp.
	 * Never release other input or safety votes. Return zero or -errno.
	 */
	int (*changed)(void *ctx, const u8 *cc, bool release_unknown,
		       bool release_short);
	void (*isolate)(void *ctx);
	/* Replaces source and changed together. Same ctx and generation.
	 * Lock order is port then bank. verify must never take bank.lock.
	 */
	struct pmi8998_votes *votes;
};

/* Only for a verified boot-with-USB attachment. Never called from probe. */
int pmi8998_legacy_boot(struct platform_device *port, const struct pmi8998_legacy_owner *owner);
/* Internal transport hook, only after successful synchronous PHY stop. */
int pmi8998_legacy_pd_off(struct platform_device *port, const struct pmi8998_legacy_owner *owner);
int pmi8998_legacy_cancel(struct platform_device *port, u64 generation);
/* Explicit PD withdrawal only. Ordinary stop and fault cleanup never cycle CC. */
int pmi8998_sink_fallback(struct pmi8998_sink *phy, struct platform_device *port,
			  const struct pmi8998_legacy_owner *owner);

#endif
