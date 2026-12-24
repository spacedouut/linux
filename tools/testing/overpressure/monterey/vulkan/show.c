// SPDX-License-Identifier: GPL-2.0-only
/* Present a verified Vulkan readback once on both Samsung panels. */
#include <nolibc.h>
#include <drm/drm.h>

#define WIDTH 1440
#define HEIGHT 1600
#include "../display/panel-kms.h"

#define SOURCE_WIDTH 73
#define SOURCE_HEIGHT 53
#define SCALE 19
#define LEFT ((WIDTH - SCALE * SOURCE_WIDTH) / 2)
#define TOP ((HEIGHT - SCALE * SOURCE_HEIGHT) / 2)

static uint8_t image[SOURCE_HEIGHT][SOURCE_WIDTH][4];

static void read_image(const char *path)
{
	size_t done = 0;
	uint8_t extra;
	int fd = open(path, O_RDONLY);

	require(fd >= 0, "open RGBA file");
	while (done < sizeof(image)) {
		ssize_t n = read(fd, (uint8_t *)image + done, sizeof(image) - done);

		require(n > 0, "short RGBA file");
		done += n;
	}
	require(!read(fd, &extra, 1), "unexpected data after RGBA frame");
	close(fd);
	for (int y = 0; y < SOURCE_HEIGHT; y++)
		for (int x = 0; x < SOURCE_WIDTH; x++)
			require(image[y][x][3] == 255, "expected opaque pixels");
}

/* Integer scaling preserves the grid. Keep the two-second picture dim. */
static uint32_t pixel(int x, int y)
{
	const uint8_t *rgba;

	if (x < LEFT || x >= LEFT + SOURCE_WIDTH * SCALE ||
	    y < TOP || y >= TOP + SOURCE_HEIGHT * SCALE)
		return 0;
	rgba = image[(y - TOP) / SCALE][(x - LEFT) / SCALE];
	return ((rgba[0] >> 3) << 16) | ((rgba[1] >> 3) << 8) | (rgba[2] >> 3);
}

static uint32_t picture(void)
{
	struct drm_mode_create_dumb bo = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	struct drm_mode_fb_cmd fb = { .width = WIDTH, .height = HEIGHT, .bpp = 32, .depth = 24 };
	struct drm_mode_map_dumb map = {};
	uint8_t *base;
	struct timespec begin, end;

	request(MODE_CREATE_DUMB, bo);
	require(bo.pitch >= WIDTH * 4 && bo.size >= (uint64_t)bo.pitch * HEIGHT,
		"scanout buffer dimensions");
	map.handle = bo.handle;
	request(MODE_MAP_DUMB, map);
	base = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, map.offset);
	require(base != MAP_FAILED, "mapping pixels");
	require(!clock_gettime(CLOCK_MONOTONIC, &begin), "start timer");
	for (int y = 0; y < HEIGHT; y++) {
		uint32_t *row = (uint32_t *)(base + bo.pitch * y);

		for (int x = 0; x < WIDTH; x++)
			row[x] = pixel(x, y);
	}
	require(!clock_gettime(CLOCK_MONOTONIC, &end), "end timer");
	for (int y = 0; y < HEIGHT; y++) {
		volatile uint32_t *row = (volatile uint32_t *)(base + bo.pitch * y);

		for (int x = 0; x < WIDTH; x++)
			require(row[x] == pixel(x, y), "scanout pixel mismatch");
	}
	munmap(base, bo.size);
	fb.pitch = bo.pitch;
	fb.handle = bo.handle;
	request(MODE_ADDFB, fb);
	printf("Verified %dx%d framebuffer %u, CPU copy and scaling took %lld us\n",
	       WIDTH, HEIGHT, fb.fb_id, ((end.tv_sec - begin.tv_sec) * 1000000000LL +
	       end.tv_nsec - begin.tv_nsec) / 1000);
	return fb.fb_id;
}

static int read_active(struct eye *eye, uint64_t *sequence)
{
	struct drm_mode_crtc crtc = { .crtc_id = eye->crtc };
	struct drm_crtc_get_sequence current = { .crtc_id = eye->crtc };

	if (ioctl(card, DRM_IOCTL_MODE_GETCRTC, &crtc) < 0) {
		perror("DRM get CRTC");
		return -1;
	}
	if (!crtc.mode_valid || crtc.fb_id != eye->fb) {
		printf("CRTC %u is not scanning framebuffer %u\n", eye->crtc, eye->fb);
		return -1;
	}
	if (ioctl(card, DRM_IOCTL_CRTC_GET_SEQUENCE, &current) < 0) {
		perror("DRM get CRTC sequence");
		return -1;
	}
	if (!current.active) {
		printf("CRTC %u reports inactive sequence counter\n", eye->crtc);
		return -1;
	}
	*sequence = current.sequence;
	return 0;
}

/* Keep errors recoverable until both panels have been switched off. */
static int measure(struct eye eyes[2])
{
	uint64_t start[2], finish, count[2];
	struct timespec begin, end;
	long long ms;

	for (int i = 0; i < 2; i++) {
		/* Keep vblank interrupts enabled past the end of the measurement. */
		struct drm_crtc_queue_sequence event = {
			.crtc_id = eyes[i].crtc,
			.flags = DRM_CRTC_SEQUENCE_RELATIVE,
			.sequence = 4 * 72,
		};

		if (ioctl(card, DRM_IOCTL_CRTC_QUEUE_SEQUENCE, &event) < 0) {
			perror("queue vblank");
			return 1;
		}
	}
	if (clock_gettime(CLOCK_MONOTONIC, &begin))
		return 1;
	for (int i = 0; i < 2; i++)
		if (read_active(&eyes[i], &start[i]))
			return 1;
	if (sleep(2) || clock_gettime(CLOCK_MONOTONIC, &end))
		return 1;
	ms = (end.tv_sec - begin.tv_sec) * 1000 +
		(end.tv_nsec - begin.tv_nsec) / 1000000;
	if (ms < 1990 || ms > 2100)
		return 1;
	for (int i = 0; i < 2; i++) {
		if (read_active(&eyes[i], &finish) || finish < start[i])
			return 1;
		count[i] = finish - start[i];
		printf("CRTC %u framebuffer %u refreshed %llu times in %lld ms\n",
		       eyes[i].crtc, eyes[i].fb, (unsigned long long)count[i], ms);
		if (count[i] < (70ULL * ms + 999) / 1000 || count[i] > 74ULL * ms / 1000)
			return 1;
	}
	/* Consecutive reads can straddle one refresh. */
	return count[0] > count[1] + 1 || count[1] > count[0] + 1;
}

int main(int argc, char **argv)
{
	struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_ATOMIC, .value = 1 };
	struct eye eyes[2] = {};
	struct commit on = {}, off = {};
	int failed;

	require(argc == 2, "usage: vk-show frame.rgba");
	read_image(argv[1]);
	card = open("/dev/dri/card0", O_RDWR);
	require(card >= 0, "DRM card");
	request(SET_CLIENT_CAP, cap);
	discover(eyes);
	for (int i = 0; i < 2; i++) {
		eyes[i].fb = picture();
		configure(&on, &eyes[i], 1);
		configure(&off, &eyes[i], 0);
	}
	apply(&on, 1);
	apply(&on, 0);
	failed = measure(eyes);
	apply(&off, 0);
	for (int i = 0; i < 2; i++)
		frames(&eyes[i], 0);
	puts("Both panels are off");
	close(card);
	require(!failed, "two active displays at 72 Hz");
	return 0;
}
