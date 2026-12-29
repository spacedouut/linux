/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAMSS_LEGACY_NATIVE_H
#define CAMSS_LEGACY_NATIVE_H
#include <linux/wait.h>
#include <linux/workqueue.h>
#include "camss-legacy-video.h"

struct camss_video;
struct csiphy_device;
struct csid_device;

bool camss_provider_csi(struct csiphy_device *phy, struct csid_device *csid,
			const struct monterey_csid_config *cfg);

/* The bridge holds the group lock through start and retirement. */
#define CAMSS_LEGACY_LINE_RETIRE 1
#define LEGACY_MAX_BUFFERS 32U

struct legacy_batch {
	const struct camss_legacy_buffer_refs *refs[LEGACY_MAX_BUFFERS];
	u8 order[LEGACY_MAX_BUFFERS];
	unsigned int queued, count;
};

/*
 * Caller keeps CAMSS live during bind and pins provider storage and the
 * event sink through disconnect. Bind reserves capture, PM and pipeline.
 * Provider must exclude writable subdevice users during bind and
 * detach, and exclude format and dynamic link changes throughout.
 * fence must synchronously retire DMA and IRQ access before VB2 cancellation,
 * even on partial start. It cannot fail or wait on the legacy, queue
 * or stream lock. It must also cover partial VFE enable.
 * No provider is assumed to meet these requirements by default.
 */
struct camss_legacy_native {
	/* Optional board group. All four pipelines are pinned as one lease. */
	struct camss_legacy_native *group;
	unsigned int pinned;
	struct camss_video *video;
	struct legacy_ispif_native_route route;
	struct monterey_csid_config csi;
	/* The pinned legacy VFE subdevice and its buffer-manager identity. */
	struct video_device *vfe_events;
	struct video_device *shared_events;
	u32 session_id, stream_id, bufq_handle;
	void (*fence)(struct camss_video *video);

	/* Private to the bridge after bind. */
	/* Borrowed only during synchronous STREAMON. */
	const struct legacy_batch *batch;
	unsigned int capacity;
	/* Staged until one-shot teardown succeeds under legacy->lock. */
	struct camss_legacy_buf_event completion;
	struct v4l2_subdev *event_sd;
	struct work_struct *collect;
	wait_queue_head_t *wait;
	wait_queue_entry_t entry;
	bool *notified;
	bool group_stop; /* coordinated teardown only, after gating all inputs */
	bool listening, allocated, started, stopping;
};

struct camss_legacy_video *
camss_legacy_register_route(struct camss_legacy_native *n, unsigned int camera,
			    unsigned int peer_rdi);
int camss_legacy_bind_native(struct camss_legacy_video *legacy,
			     struct camss_legacy_native *native);
int camss_legacy_native_submit(struct camss_legacy_native *n, unsigned int index,
			       const struct camss_legacy_buffer_refs *refs);
int camss_legacy_native_dequeue(struct camss_legacy_native *native,
				struct camss_legacy_buf_event_input *input);
extern const struct camss_legacy_backend_ops camss_native_ops;
void camss_native_abort_start(struct camss_legacy_native *native);
void camss_native_drain(void *data);
struct v4l2_subdev_fh;
struct v4l2_fh;
int camss_legacy_vfe_subscribe(struct v4l2_subdev *sd, struct v4l2_fh *fh,
			       struct v4l2_event_subscription *sub);
int camss_legacy_vfe_unsubscribe(struct v4l2_subdev *sd, struct v4l2_fh *fh,
				 struct v4l2_event_subscription *sub);
int camss_legacy_vfe_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh);
int camss_legacy_vfe_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh);
#endif
