// SPDX-License-Identifier: GPL-2.0-only
/* Run in a disposable QEMU guest with one virtio GPU per eye. */
#include <nolibc.h>
#include <drm/drm.h>

#include "pattern.h"

#define checked(expr) do { if ((expr) < 0) { perror(#expr); exit(1); } } while (0)

static void scanout(const char *card, int right, const struct drm_mode_modeinfo *mode)
{
	uint32_t connector, crtc;
	struct drm_mode_card_res res = {
		.count_crtcs = 1, .crtc_id_ptr = (uintptr_t)&crtc,
		.count_connectors = 1, .connector_id_ptr = (uintptr_t)&connector,
	};
	struct drm_mode_create_dumb bo = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	struct drm_mode_map_dumb map = {};
	struct drm_mode_fb_cmd fb = { .width = WIDTH, .height = HEIGHT, .bpp = 32, .depth = 24 };
	struct drm_mode_crtc set = {
		.count_connectors = 1, .set_connectors_ptr = (uintptr_t)&connector,
		.mode_valid = 1, .mode = *mode,
	};
	struct drm_mode_crtc actual = {};
	uint8_t *base, rgb[WIDTH * 3];
	int fd, out, x, y;

	fd = open(card, O_RDWR);
	checked(fd);
	checked(ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res));
	if (res.count_crtcs != 1 || res.count_connectors != 1)
		exit(1);

	checked(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bo));
	map.handle = bo.handle;
	checked(ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map));
	base = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	if (base == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}

	out = open(right ? "/right.rgb" : "/left.rgb", O_WRONLY | O_CREAT | O_TRUNC, 0600);
	checked(out);
	for (y = 0; y < HEIGHT; y++) {
		uint32_t *row = (uint32_t *)(base + bo.pitch * y);

		for (x = 0; x < WIDTH; x++) {
			uint32_t color = pixel(x, y, right);

			row[x] = color;
			rgb[3 * x] = color >> 16;
			rgb[3 * x + 1] = color >> 8;
			rgb[3 * x + 2] = color;
		}
		if (write(out, rgb, sizeof(rgb)) != sizeof(rgb))
			exit(1);
	}
	close(out);

	fb.pitch = bo.pitch;
	fb.handle = bo.handle;
	checked(ioctl(fd, DRM_IOCTL_MODE_ADDFB, &fb));
	set.fb_id = fb.fb_id;
	set.crtc_id = crtc;
	checked(ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set));
	actual.crtc_id = crtc;
	checked(ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &actual));
	if (!actual.mode_valid || actual.fb_id != fb.fb_id ||
	    memcmp(&actual.mode, mode, offsetof(struct drm_mode_modeinfo, vrefresh))) {
		puts("KMS timing mismatch");
		exit(1);
	}
	printf("KMS %s %ux%u %u Hz %u kHz\n", right ? "right" : "left",
	       actual.mode.hdisplay, actual.mode.vdisplay, actual.mode.vrefresh, actual.mode.clock);
	/* Keep the card open until the host has captured both scanouts. */
}

int main(int argc, char **argv)
{
	struct drm_mode_modeinfo mode = { .type = DRM_MODE_TYPE_USERDEF, .name = "1440x1600" };
	char ack[8];

	if (argc != 12)
		return 1;
	mode.clock = atoi(argv[3]);
	mode.hdisplay = atoi(argv[4]);
	mode.hsync_start = atoi(argv[5]);
	mode.hsync_end = atoi(argv[6]);
	mode.htotal = atoi(argv[7]);
	mode.vdisplay = atoi(argv[8]);
	mode.vsync_start = atoi(argv[9]);
	mode.vsync_end = atoi(argv[10]);
	mode.vtotal = atoi(argv[11]);
	if (mode.hdisplay != WIDTH || mode.vdisplay != HEIGHT)
		return 1;
	scanout(argv[1], 0, &mode);
	scanout(argv[2], 1, &mode);
	puts("Capture both eyes");
	return read(0, ack, sizeof(ack)) < 1;
}
