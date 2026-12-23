// SPDX-License-Identifier: GPL-2.0-only
/* Temporary scanout test for the Samsung PVT bootloader's live framebuffer. */
#include <nolibc.h>
#include <asm/signal.h>
#include <asm/fcntl.h>
#include "pattern.h"

#define FB 0x9d400000UL
#define PIXELS (2 * WIDTH * HEIGHT)
#define BYTES (PIXELS * sizeof(uint32_t))
#define RESERVE "/proc/device-tree/reserved-memory/memory@9d400000/"
#define VIG0 0xc905000
#define VIG1 0xc907000
#define INTF1 0xc96b800
#define INTF2 0xc96c000
#define FRAMES 0xac

static int matches(const char *name, const void *expected, size_t size)
{
	char data[64];
	int fd = open(name, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return 0;
	n = read(fd, data, sizeof(data));
	close(fd);
	return n == (ssize_t)size && !memcmp(data, expected, size);
}

static volatile uint32_t *map(int fd, unsigned long addr, size_t len, int prot)
{
	void *ptr = mmap(NULL, len, prot, MAP_SHARED, fd, addr);

	if (ptr == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	return ptr;
}

/* DPU 3.0 offsets from dpu_hw_sspp.c. Check both crops, stride and packing. */
static int pipe_matches(volatile uint32_t *pipe, int right)
{
	return pipe[0x00 / 4] == (HEIGHT << 16 | WIDTH) &&
	       pipe[0x04 / 4] == (HEIGHT << 16 | WIDTH * 2) &&
	       pipe[0x08 / 4] == (right ? 0 : WIDTH) &&
	       pipe[0x0c / 4] == (HEIGHT << 16 | WIDTH) &&
	       pipe[0x10 / 4] == (right ? WIDTH : 0) &&
	       pipe[0x14 / 4] == FB && pipe[0x24 / 4] == WIDTH * 8 &&
	       pipe[0x30 / 4] == 0x237ff && pipe[0x34 / 4] == 0x03020001 &&
	       pipe[0x38 / 4] == 0x80006000;
}

static int live(int fd)
{
	volatile uint32_t *a = map(fd, VIG0, 4096, PROT_READ);
	volatile uint32_t *b = map(fd, VIG1, 4096, PROT_READ);
	volatile uint32_t *intf = map(fd, INTF1 & ~4095UL, 8192, PROT_READ);
	volatile uint32_t *left = intf + (INTF1 & 4095) / 4;
	volatile uint32_t *right = left + (INTF2 - INTF1) / 4;
	uint32_t l, r;

	if (!pipe_matches(a, 0) || !pipe_matches(b, 1) || *left != 1 || *right != 1)
		return 0;
	l = left[FRAMES / 4];
	r = right[FRAMES / 4];
	sleep(1);
	l = left[FRAMES / 4] - l;
	r = right[FRAMES / 4] - r;
	printf("Frames in one second: %u %u\n", l, r);
	return l >= 70 && l <= 75 && r >= 70 && r <= 75;
}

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
	static const char model[] = "Oculus Quest (PVT, Samsung)";
	static const uint8_t range[16] = { [4] = 0x9d, [5] = 0x40, [12] = 2, [13] = 0x40 };
	volatile uint32_t *fb;
	uint32_t *saved, *image;
	unsigned long signals = (1UL << (SIGHUP - 1)) | (1UL << (SIGINT - 1)) |
				(1UL << (SIGTERM - 1)) | (1UL << (SIGQUIT - 1));
	int fd, i, failed, seconds = 15;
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

	if (!matches("/proc/device-tree/model", model, sizeof(model)) ||
	    !matches("/proc/device-tree/soc@0/display-subsystem@c900000/status",
		     "disabled", sizeof("disabled")) ||
	    !matches(RESERVE "reg", range, sizeof(range)) ||
	    access(RESERVE "no-map", F_OK) || !access("/dev/dri/card0", F_OK)) {
		puts("Wrong board, reservation or display owner");
		return 1;
	}

	image = malloc(BYTES);
	if (!image)
		return 1;

	for (i = 0; i < PIXELS; i++) {
		int x = i % WIDTH, y = i / (2 * WIDTH);
		int eye = (i / WIDTH) & 1;

		image[i] = 0xff000000 | (black ? 0 : pixel(x, y, eye));
	}

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0 || syscall(__NR_flock, fd, LOCK_EX | LOCK_NB)) {
		puts("Display memory unavailable or already in use");
		return 1;
	}
	if (!live(fd)) {
		puts("No matching active display");
		return 1;
	}
	fb = map(fd, FB, BYTES, PROT_READ | PROT_WRITE);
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
