/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAMSS_LEGACY_VIDEO_H
#define CAMSS_LEGACY_VIDEO_H

#include <linux/types.h>

struct camss_legacy_video;


/* The caller owns the returned reference until unregister. */
struct camss_legacy_video *
camss_legacy_video_register(void);
/* Select the peer VFE RDI node explicitly. The active route is pinned by bind. */
int camss_legacy_video_publish(struct camss_legacy_video *legacy, unsigned int peer_rdi);
/* Close the gate before unregistering any dependent media nodes. */
void camss_legacy_video_unpublish(struct camss_legacy_video *legacy);
void camss_legacy_video_unregister(struct camss_legacy_video *legacy);

/*
 * Serialize lookup of legacy with unregister at the integration boundary.
 * A successful native_open holds a reference until native_close, including
 * across unregister. Call native_close on every subsequent open failure too.
 */
int camss_legacy_native_open(struct camss_legacy_video *legacy);
void camss_legacy_native_close(struct camss_legacy_video *legacy);
bool camss_legacy_daemon_present(struct camss_legacy_video *legacy);

#include "camss-legacy-lifecycle.h"
struct file;

/* Private kernel API. Hold a file reference throughout each call.
 * Backend storage lives through unregister. Callbacks run under the
 * ownership mutex and must never wait on a thread acquiring that mutex.
 * drain must synchronously cancel DMA, retire callbacks and release all
 * backend resources even when normal stop failed. No hardware backend
 * may bind without this guarantee.
 */
int camss_legacy_bind(struct camss_legacy_video *legacy,
		      const struct camss_legacy_backend_ops *ops, void *data,
		      void (*drain)(void *));
/* Stage owned snapshots for the next one-shot STREAMON. */
int camss_legacy_arm(struct file *file, const void __user *csi,
		     const struct legacy_ispif_cfg *ispif,
		     const struct camss_axi_request *req, unsigned int index);
int camss_legacy_start(struct file *file, const void __user *csi,
		       const struct legacy_ispif_cfg *ispif,
		       const struct camss_axi_request *req,
		       unsigned int index, u32 *handle);
int camss_legacy_complete(struct file *file, u32 handle,
			  const struct camss_legacy_buf_event_input *event);
int camss_legacy_stop(struct file *file);
#endif
