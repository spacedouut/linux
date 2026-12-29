// SPDX-License-Identifier: GPL-2.0-only
#include <linux/dma-buf.h>
#include <linux/errno.h>
#include <linux/string.h>
#include "camss-legacy-lifecycle.h"

void camss_legacy_lifecycle_init(struct camss_legacy_lifecycle *lc,
                                const struct camss_legacy_backend_ops *ops,
                                void *ctx)
{
 memset(lc, 0, sizeof(*lc));
 lc->ops = ops;
 lc->ctx = ctx;
}

static bool backend_ready(const struct camss_legacy_backend_ops *ops)
{
 return ops && ops->configure && ops->unconfigure && ops->queue &&
        ops->unqueue && ops->start && ops->stop && ops->event;
}

/* Reverse order. On failure retain all resources needed for a later retry. */
static int teardown(struct camss_legacy_lifecycle *lc)
{
 struct camss_axi_transaction tx;
 int ret;

 if (lc->running) {
  ret = lc->ops->stop(lc->ctx);
  if (ret)
   return ret;
  lc->running = false;
 }
 if (lc->active) {
  ret = camss_axi_prepare(&lc->ledger, &lc->handle, 1, false, &tx);
  if (ret)
   return ret;
  ret = camss_axi_commit(&lc->ledger, &tx);
  if (ret)
   return ret;
  lc->active = false;
 }
 if (lc->queued) {
  ret = lc->ops->unqueue(lc->ctx);
  if (ret)
   return ret;
  lc->queued = false;
 }
 camss_legacy_buffer_release(&lc->buffer);
 if (lc->configured) {
  ret = lc->ops->unconfigure(lc->ctx);
  if (ret)
   return ret;
  lc->configured = false;
 }
 if (lc->handle) {
  ret = camss_axi_release(&lc->ledger, lc->handle);
  if (ret)
   return ret;
  lc->handle = 0;
 }
 lc->owner = NULL;
 return 0;
}

int camss_legacy_lifecycle_start(struct camss_legacy_lifecycle *lc,
 const void *owner, const void __user *csi, const struct legacy_ispif_cfg *ispif,
 const struct camss_axi_request *request,
 const struct camss_legacy_buffer_refs *refs, u32 *handle)
{
 struct monterey_csid_config config;
 int ret;

 ret = monterey_csid_copy_config(&config, csi);
 if (ret)
  return ret;
 return camss_legacy_lifecycle_start_config(lc, owner, &config, ispif,
                                             request, refs, handle);
}

int camss_legacy_lifecycle_start_config(struct camss_legacy_lifecycle *lc,
 const void *owner, const struct monterey_csid_config *csi, const struct legacy_ispif_cfg *ispif,
 const struct camss_axi_request *request,
 const struct camss_legacy_buffer_refs *refs, u32 *handle)
{
 struct legacy_ispif_routes routes;
 struct camss_axi_transaction tx;
 int ret, cleanup;

 if (!lc || !owner || !csi || !ispif || !request || !refs || !handle)
  return -EINVAL;
 if (refs->count != 1 || !refs->planes[0].buf)
  return -EINVAL;
 if (!backend_ready(lc->ops))
  return -EOPNOTSUPP;
 if (lc->owner)
  return -EBUSY;
 ret = camss_ispif_parse_legacy(ispif, &routes);
 if (ret)
  return ret;
 lc->owner = owner;
 lc->request = *request;
 ret = camss_axi_request(&lc->ledger, request, &lc->handle);
 if (ret)
  goto rollback;
 ret = camss_axi_prepare(&lc->ledger, &lc->handle, 1, true, &tx);
 if (ret)
  goto rollback;
 ret = lc->ops->configure(lc->ctx, csi, &routes);
 if (ret)
  goto rollback;
 lc->configured = true;
 /* Keep the QBUF object even if the submitting process reused the fd. */
 lc->buffer = *refs;
 get_dma_buf(lc->buffer.planes[0].buf);
 ret = lc->ops->queue(lc->ctx, &lc->buffer);
 if (ret)
  goto rollback;
 lc->queued = true;
 ret = lc->ops->start(lc->ctx, request);
 if (ret)
  goto rollback;
 lc->running = true;
 ret = camss_axi_commit(&lc->ledger, &tx);
 if (ret)
  goto rollback;
 lc->active = true;
 *handle = lc->handle;
 return 0;
rollback:
 cleanup = teardown(lc);
 return cleanup ? cleanup : ret;
}

int camss_legacy_lifecycle_complete(struct camss_legacy_lifecycle *lc,
 const void *owner, u32 handle, const struct camss_legacy_buf_event_input *input)
{
 struct camss_legacy_buf_event_input event_input;
 struct camss_legacy_buf_event event;
 int ret;

 if (!lc || !owner || !input)
  return -EINVAL;
 if (lc->owner != owner)
  return -EPERM;
 if (!lc->running || !lc->active || !lc->queued || lc->handle != handle)
  return -EINVAL;
 /* Backend reports completion only after DMA relinquishes this buffer. */
 ret = lc->ops->unqueue(lc->ctx);
 if (ret)
  return ret;
 lc->queued = false;
 event_input = *input;
 event_input.handle = lc->handle;
 event_input.session_id = lc->request.session_id;
 event_input.stream_id = lc->request.stream_id;
 event_input.output_format = lc->request.format;
 camss_legacy_encode_buf_event(&event, &event_input);
 camss_legacy_buffer_release(&lc->buffer);
 lc->ops->event(lc->ctx, &event);
 return 0;
}

int camss_legacy_lifecycle_stop(struct camss_legacy_lifecycle *lc,
 const void *owner)
{
 if (!lc || !owner)
  return -EINVAL;
 if (lc->owner != owner)
  return -EPERM;
 return teardown(lc);
}
