// SPDX-License-Identifier: GPL-2.0-only
/* Exercise two independent DSI outputs in one atomic modeset. */
#include <nolibc.h>
#include <drm/drm.h>
#include "pattern.h"
#include "panel-kms.h"

static uint32_t picture(int right)
{
	struct drm_mode_create_dumb bo = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	struct drm_mode_fb_cmd fb = { .width = WIDTH, .height = HEIGHT, .bpp = 32, .depth = 24 };
	struct drm_mode_map_dumb map = {};
	uint8_t *base;

	request(MODE_CREATE_DUMB, bo);
	map.handle = bo.handle;
	request(MODE_MAP_DUMB, map);
	base = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, map.offset);
	require(base != MAP_FAILED, "mapping pixels");
	for (int y = 0; y < HEIGHT; y++) {
		uint32_t *row = (uint32_t *)(base + bo.pitch * y);

		for (int x = 0; x < WIDTH; x++)
			row[x] = pixel(x, y, right);
	}
	munmap(base, bo.size);
	fb.pitch = bo.pitch;
	fb.handle = bo.handle;
	request(MODE_ADDFB, fb);
	return fb.fb_id;
}

int main(int argc, char **argv)
{
	struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_ATOMIC, .value = 1 };
	struct eye eyes[2] = {};
	struct commit on = {}, off = {};
	int test = argc == 2 && !strcmp(argv[1], "--check");

	require(test || argc == 1, "usage: cycle-panels [--check]");
	card = open("/dev/dri/card0", O_RDWR);
	require(card >= 0, "DRM card");
	request(SET_CLIENT_CAP, cap);
	discover(eyes);
	for (int i = 0; i < 2; i++) {
		eyes[i].fb = picture(i);
		configure(&on, &eyes[i], 1);
		configure(&off, &eyes[i], 0);
	}
	apply(&on, 1);
	puts("Both panels passed the atomic check");
	if (test)
		return 0;
	for (int pass = 1; pass <= 2; pass++) {
		uint64_t start[2], count[2];

		apply(&on, 0);
		printf("Pass %d on\n", pass);
		/*
		 * Keep vblank interrupts enabled for the entire measurement.
		 * The DPU reports serviced interrupts, which stop when idle.
		 * Disabling each CRTC completes its outstanding event.
		 */
		for (int i = 0; i < 2; i++) {
			struct drm_crtc_queue_sequence event = {
				.crtc_id = eyes[i].crtc,
				.flags = DRM_CRTC_SEQUENCE_RELATIVE,
				.sequence = 2 * 5 * 72,
			};

			request(CRTC_QUEUE_SEQUENCE, event);
			start[i] = frames(&eyes[i], 1);
		}
		sleep(5);
		for (int i = 0; i < 2; i++)
			count[i] = frames(&eyes[i], 1) - start[i];
		apply(&off, 0);
		for (int i = 0; i < 2; i++)
			frames(&eyes[i], 0);
		printf("Pass %d off, frames %llu %llu\n", pass,
		       (unsigned long long)count[0], (unsigned long long)count[1]);
		for (int i = 0; i < 2; i++)
			require(count[i] >= 350 && count[i] <= 375, "72 Hz");
		sleep(3);
	}
	puts("Both display cycles passed");
	return 0;
}
