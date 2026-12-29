/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAMSS_LEGACY_LIFECYCLE_H
#define CAMSS_LEGACY_LIFECYCLE_H

#include "monterey-csid-compat.h"
#include "camss-ispif-legacy.h"
#include "camss-axi-legacy.h"
#include "camss-legacy-buffer.h"
#include "camss-event-legacy.h"

/* All calls, including completion, must be serialized by the caller. Backend
 * callbacks must not re-enter. A successful stop synchronously prevents new
 * DMA and completions; unqueue synchronously relinquishes the buffer. Failed
 * callbacks leave their stage owned and retryable. Failed forward callbacks
 * must have no side effects. No callback may retain snapshot pointers.
 */
struct camss_legacy_backend_ops {
 int (*configure)(void *ctx, const struct monterey_csid_config *csi,
                  const struct legacy_ispif_routes *routes);
 int (*unconfigure)(void *ctx);
 int (*queue)(void *ctx, const struct camss_legacy_buffer_refs *refs);
 int (*unqueue)(void *ctx);
 int (*start)(void *ctx, const struct camss_axi_request *request);
 int (*stop)(void *ctx);
 void (*event)(void *ctx, const struct camss_legacy_buf_event *event);
};

struct camss_legacy_lifecycle {
 const struct camss_legacy_backend_ops *ops;
 void *ctx;
 const void *owner;
 struct camss_axi_ledger ledger;
 struct camss_legacy_buffer_refs buffer;
 struct camss_axi_request request;
 u32 handle;
 bool configured, queued, running, active;
};

void camss_legacy_lifecycle_init(struct camss_legacy_lifecycle *lc,
                                const struct camss_legacy_backend_ops *ops,
                                void *ctx);
int camss_legacy_lifecycle_start_config(struct camss_legacy_lifecycle *lc,
 const void *owner, const struct monterey_csid_config *csi, const struct legacy_ispif_cfg *ispif,
 const struct camss_axi_request *request,
 const struct camss_legacy_buffer_refs *refs, u32 *handle);
int camss_legacy_lifecycle_start(struct camss_legacy_lifecycle *lc,
 const void *owner, const void __user *csi, const struct legacy_ispif_cfg *ispif,
 const struct camss_axi_request *request,
 const struct camss_legacy_buffer_refs *refs, u32 *handle);
int camss_legacy_lifecycle_complete(struct camss_legacy_lifecycle *lc,
 const void *owner, u32 handle, const struct camss_legacy_buf_event_input *input);
int camss_legacy_lifecycle_stop(struct camss_legacy_lifecycle *lc,
 const void *owner);
#endif
