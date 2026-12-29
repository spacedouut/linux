// SPDX-License-Identifier: GPL-2.0-only
/* Standalone reference acquisition for the legacy camera plane ABI. */
#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/limits.h>
#include <linux/overflow.h>

#include "camss-legacy-buffer.h"

void camss_legacy_buffer_release(struct camss_legacy_buffer_refs *refs)
{
	while (refs->count) {
		struct camss_legacy_plane_ref *plane = &refs->planes[--refs->count];

		dma_buf_put(plane->buf);
		plane->buf = NULL;
		plane->offset = 0;
		plane->length = 0;
	}
}

int camss_legacy_buffer_acquire(struct camss_legacy_buffer_refs *refs,
				const struct camss_legacy_plane_input *input,
				unsigned int count)
{
	u64 offset = 0, end;
	unsigned int i;
	int ret;

	if (!refs || !input || !count || count > VIDEO_MAX_PLANES)
		return -EINVAL;
	if (refs->count)
		return -EBUSY;

	for (i = 0; i < count; i++) {
		struct camss_legacy_plane_ref *plane = &refs->planes[i];
		struct dma_buf *buf;

		if (input[i].fd > INT_MAX || !input[i].length ||
		    check_add_overflow(offset, input[i].length, &end)) {
			ret = -EINVAL;
			goto err_release;
		}
		buf = dma_buf_get((int)input[i].fd);
		if (IS_ERR(buf)) {
			ret = PTR_ERR(buf);
			goto err_release;
		}
		plane->buf = buf;
		plane->fd = input[i].fd;
		plane->offset = offset;
		plane->length = input[i].length;
		refs->count++;
		if (end > buf->size) {
			ret = -EINVAL;
			goto err_release;
		}
		offset = end;
	}
	return 0;

err_release:
	camss_legacy_buffer_release(refs);
	return ret;
}
