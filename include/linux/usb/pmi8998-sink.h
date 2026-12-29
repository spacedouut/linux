/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PMI8998_SINK_H
#define PMI8998_SINK_H

#include <linux/usb/pd.h>

struct platform_device;
struct pmi8998_sink;

/*
 * Called serially in sleepable context. check must confirm exclusive
 * firmware release, safe VBUS, unchanged CC and all battery interlocks.
 * begin, receive and abort implement the sink policy. No role switching.
 * receive returns 0 for a transition, positive for an exact retransmission
 * (no deadline change), negative to shut down. timeout_ms returns zero in
 * contract. From then on the PHY handles Get_Sink_Cap and rejects
 * Get_Source_Cap and role swaps. Other new frames end the session.
 * abort must be idempotent and safe after a partial begin.
 * Keep ops and ctx alive through devres release. Never call stop from an
 * IRQ thread or a callback. Stop on detach, suspend, shutdown or revocation
 * and verify success before releasing exclusive ownership.
 */
struct pmi8998_sink_ops {
	int (*check)(void *ctx);
	int (*begin)(void *ctx, struct pmi8998_sink *phy);
	int (*receive)(void *ctx, const struct pd_message *msg, unsigned int len);
	unsigned int (*timeout_ms)(void *ctx);
	int (*abort)(void *ctx);
	/* Independent isolation when rollback cannot be confirmed. */
	void (*isolate)(void *ctx);
	/* Explicit live-contract close only, after IRQ and worker drain. */
	int (*recover_input)(void *ctx);
	/* Check the original attachment before an explicit legacy handoff. */
	bool (*same_owner)(void *ctx, void *owner, u64 generation);
};

/* One attachment per instance. Caller stops before relinquishing ownership. */
struct pmi8998_sink *pmi8998_sink_open(struct platform_device *pdev,
				       const struct pmi8998_sink_ops *ops, void *ctx);
/* Only valid from callbacks while serialized by the transport. */
bool pmi8998_sink_faulted(struct pmi8998_sink *phy);
int pmi8998_sink_stop(struct pmi8998_sink *phy);
/* Only valid synchronously inside receive. */
int pmi8998_sink_request(struct pmi8998_sink *phy, const struct pd_message *msg);

/* Exclusive VS1 source. Success retains the live slot and services RX.
 * Pin the device, driver and context until close. Serialize with sink,
 * PM and removal. Worker callbacks must not wait on the event owner.
 * Isolation must revoke the grant independently and arrange owner teardown.
 * On -EUCLEAN retain isolation and retry close. Other errors release IRQs.
 */
int pmi8998_source_offer(struct platform_device *pdev, struct pmi8998_sink **slot,
			 int (*check)(void *), void (*isolate)(void *), void *ctx);
/* Opt in to returning USBIN to the original owner. Serialize like close.
 * Keep the owner pinned and monitoring non-PD input on success. A failed
 * shutdown retains the slot. Once drained, consume it even on recovery
 * failure. Return 1 if USBIN remains suspended after vote withdrawal.
 */
int pmi8998_sink_recover(struct pmi8998_sink **slot, void *owner, u64 generation);
/* Consume a stopped or live handle before changing roles. A successful
 * close drains callbacks and frees the seven exclusive IRQs for reuse.
 * Never call from the PHY's IRQ thread or concurrently with its owner.
 */
int pmi8998_phy_close(struct pmi8998_sink **slot);
#endif
