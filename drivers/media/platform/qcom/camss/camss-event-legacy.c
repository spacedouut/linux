// SPDX-License-Identifier: GPL-2.0-only
#include <linux/math64.h>
#include <linux/string.h>

#include "camss-event-legacy.h"

/* Caller supplies the V2 buffer clock, not the event wall clock. */
void camss_legacy_encode_buf_event(struct camss_legacy_buf_event *out,
				   const struct camss_legacy_buf_event_input *in)
{
	u32 rem;

	memset(out, 0, sizeof(*out));
	out->sec = div_u64_rem(in->timestamp_ns, 1000000000, &rem);
	out->usec = rem / 1000;
	out->frame_id = in->frame_id;
	out->session_id = in->session_id;
	out->stream_id = in->stream_id;
	out->handle = in->handle;
	out->output_format = in->output_format;
	out->buf_idx = in->buf_idx;
}
