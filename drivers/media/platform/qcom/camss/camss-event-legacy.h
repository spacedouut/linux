/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAMSS_EVENT_LEGACY_H
#define CAMSS_EVENT_LEGACY_H

#include <linux/types.h>

/* LP64 V2 msm_isp_event_data buffer payload, in v4l2_event.u.data. */
struct camss_legacy_buf_event {
	s64 sec;
	s64 usec;
	s64 mono_sec;
	s64 mono_usec;
	u32 frame_id;
	u32 session_id;
	u32 stream_id;
	u32 handle;
	u32 output_format;
	s8 buf_idx;
	u8 reserved[11];
};

struct camss_legacy_buf_event_input {
	u64 timestamp_ns;
	u32 frame_id;
	u32 session_id;
	u32 stream_id;
	u32 handle;
	u32 output_format;
	s8 buf_idx;
};

void camss_legacy_encode_buf_event(struct camss_legacy_buf_event *out,
				   const struct camss_legacy_buf_event_input *in);

#endif
