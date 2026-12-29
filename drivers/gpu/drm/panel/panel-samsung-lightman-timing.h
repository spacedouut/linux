/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _PANEL_SAMSUNG_LIGHTMAN_TIMING_H
#define _PANEL_SAMSUNG_LIGHTMAN_TIMING_H

#include <linux/errno.h>
#include <drm/drm_modes.h>

/*
 * Calculate candidate timings only. A caller must separately preserve the
 * running clocks and atomically latch both links and DPU interfaces. This
 * helper neither programs hardware nor advertises a mode.
 *
 * The reference is the unmodified 72 Hz bonded Samsung mode. Its DSC 8-bpp
 * 1440-pixel slice consumes 480 pixel clocks per link; porches are not
 * compressed. Like the downstream driver, calculate every request from the
 * saved 72 Hz total and porch, with integer truncation.
 */
static inline int lightman_fixed_clock_mode(const struct drm_display_mode *base,
		unsigned int links, unsigned int slice_width,
		unsigned int bits_per_pixel, unsigned int fps,
		struct drm_display_mode *mode)
{
	unsigned int delta, hfp;

	if (!base || !mode || links != 2 || slice_width != 1440 ||
	    bits_per_pixel != 8 || base->clock != 437311 ||
	    base->hdisplay != 2880 || base->hsync_start != 3380 ||
	    base->hsync_end != 3520 || base->htotal != 3740 ||
	    base->vdisplay != 1600 || base->vsync_start != 1610 ||
	    base->vsync_end != 1618 || base->vtotal != 1624)
		return -EINVAL;

	switch (fps) {
	case 60:
	case 72:
	case 80:
	case 90:
		break;
	default:
		return -EINVAL;
	}

	/* 910 = 480 compressed active + 250 HFP + 70 sync + 110 HBP. */
	delta = 910 * (fps > 72 ? fps - 72 : 72 - fps) / fps;
	if (fps > 72 && delta > 250)
		return -ERANGE;
	hfp = fps > 72 ? 250 - delta : 250 + delta;
	*mode = *base;
	mode->hsync_start = mode->hdisplay + 2 * hfp;
	mode->hsync_end = mode->hsync_start + 140;
	mode->htotal = mode->hsync_end + 220;
	return 0;
}
#endif
