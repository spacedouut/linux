/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAMSS_LEGACY_BUFFER_H
#define CAMSS_LEGACY_BUFFER_H

#include <linux/types.h>
#include <linux/videodev2.h>

struct dma_buf;

/* Decoded USERPTR is an fd, not a userspace address. */
struct camss_legacy_plane_input {
	u64 fd;
	u64 length;
};

struct camss_legacy_plane_ref {
	int fd;
	struct dma_buf *buf;
	u64 offset;
	u64 length;
};

/* Initialize to zero before first use; release before reuse. */
struct camss_legacy_buffer_refs {
	unsigned int count;
	struct camss_legacy_plane_ref planes[VIDEO_MAX_PLANES];
};

int camss_legacy_buffer_acquire(struct camss_legacy_buffer_refs *refs,
				const struct camss_legacy_plane_input *input,
				unsigned int count);
void camss_legacy_buffer_release(struct camss_legacy_buffer_refs *refs);

#endif
