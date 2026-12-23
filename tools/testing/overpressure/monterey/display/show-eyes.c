// SPDX-License-Identifier: GPL-2.0-only
/* Temporary scanout test for the Samsung PVT bootloader's live framebuffer. */
#include <nolibc.h>
#include <asm/signal.h>
#include <asm/fcntl.h>
#include "pattern.h"

#include "boot-display.h"

/* An unplug or Ctrl-C must still leave time to put the old pixels back. */
static int wait_for_stop(int seconds)
{
	unsigned long pending;

	while (seconds--) {
		sleep(1);
		if (syscall(__NR_rt_sigpending, &pending, sizeof(pending)))
			return 1;
		if (pending)
			break;
	}
	return 0;
}

static int paint(volatile uint32_t *fb, const uint32_t *image)
{
	int i;

	for (i = 0; i < PIXELS; i++)
		fb[i] = image[i];
	for (i = 0; i < PIXELS; i++)
		if (fb[i] != image[i])
			return 1;
	return 0;
}

int main(int argc, char **argv)
{
	volatile uint32_t *fb;
	uint32_t *saved, *image;
	unsigned long signals = (1UL << (SIGHUP - 1)) | (1UL << (SIGINT - 1)) |
				(1UL << (SIGTERM - 1)) | (1UL << (SIGQUIT - 1));
	int i, failed, seconds = 15;
	int black = argc == 2 && !strcmp(argv[1], "--black");
	char *end;

	if (argc == 2 && !black) {
		long duration = strtol(argv[1], &end, 10);

		if (*end || duration < 1 || duration > 90)
			goto usage;
		seconds = duration;
	} else if (argc != 1 && !black) {
		goto usage;
	}

	image = malloc(BYTES);
	if (!image)
		return 1;

	for (i = 0; i < PIXELS; i++) {
		int x = i % WIDTH, y = i / (2 * WIDTH);
		int eye = (i / WIDTH) & 1;

		image[i] = 0xff000000 | (black ? 0 : pixel(x, y, eye));
	}

	fb = boot_display(NULL);
	if (!fb)
		return 1;
	if (black) {
		if (paint(fb, image)) {
			puts("Black pixel readback failed");
			return 1;
		}
		puts("Verified black pixels in both halves of the boot framebuffer");
		return 0;
	}

	saved = malloc(BYTES);
	if (!saved)
		return 1;
	for (i = 0; i < PIXELS; i++)
		saved[i] = fb[i];

	if (syscall(__NR_rt_sigprocmask, SIG_BLOCK, &signals, NULL, sizeof(signals)))
		return 1;
	failed = paint(fb, image);
	if (!failed) {
		printf("Verified %d pixels, holding for %d seconds\n", PIXELS, seconds);
		failed = wait_for_stop(seconds);
	} else {
		puts("Pixel readback failed");
	}

	if (paint(fb, saved)) {
		puts("Restore failed");
		return 1;
	}
	puts("Restored original framebuffer");
	return failed;

usage:
	puts("Usage: show-eyes [--black | seconds from 1 to 90]");
	return 1;
}
