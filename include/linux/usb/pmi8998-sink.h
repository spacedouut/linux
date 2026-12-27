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
 * contract. abort must be idempotent and safe after a partial begin.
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
};

/* One attachment per instance. Caller stops before relinquishing ownership. */
struct pmi8998_sink *pmi8998_sink_open(struct platform_device *pdev,
				       const struct pmi8998_sink_ops *ops, void *ctx);
/* Only valid from callbacks while serialized by the transport. */
bool pmi8998_sink_faulted(struct pmi8998_sink *phy);
int pmi8998_sink_stop(struct pmi8998_sink *phy);
/* Only valid synchronously inside receive. */
int pmi8998_sink_request(struct pmi8998_sink *phy, const struct pd_message *msg);
#endif
