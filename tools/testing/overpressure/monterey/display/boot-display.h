/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MONTEREY_BOOT_DISPLAY_H
#define MONTEREY_BOOT_DISPLAY_H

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

static int live(int fd, volatile uint32_t **timing)
{
	volatile uint32_t *a = map(fd, VIG0, 4096, PROT_READ);
	volatile uint32_t *b = map(fd, VIG1, 4096, PROT_READ);
	volatile uint32_t *intf = map(fd, INTF1 & ~4095UL, 8192, PROT_READ);
	volatile uint32_t *left = intf + (INTF1 & 4095) / 4;
	volatile uint32_t *right = left + (INTF2 - INTF1) / 4;
	uint32_t l, r;

	if (!pipe_matches(a, 0) || !pipe_matches(b, 1) || *left != 1 || *right != 1)
		return 0;
	if (timing)
		*timing = left;
	l = left[FRAMES / 4];
	r = right[FRAMES / 4];
	sleep(1);
	l = left[FRAMES / 4] - l;
	r = right[FRAMES / 4] - r;
	printf("Frames in one second: %u %u\n", l, r);
	return l >= 70 && l <= 75 && r >= 70 && r <= 75;
}

static volatile uint32_t *boot_display(volatile uint32_t **timing)
{
	static const char model[] = "Oculus Quest (PVT, Samsung)";
	static const uint8_t range[16] = { [4] = 0x9d, [5] = 0x40, [12] = 2, [13] = 0x40 };
	int fd;

	if (!matches("/proc/device-tree/model", model, sizeof(model)) ||
	    !matches("/proc/device-tree/soc@0/display-subsystem@c900000/status",
		     "disabled", sizeof("disabled")) ||
	    !matches(RESERVE "reg", range, sizeof(range)) ||
	    access(RESERVE "no-map", F_OK) || !access("/dev/dri/card0", F_OK)) {
		puts("Wrong board, reservation or display owner");
		return NULL;
	}

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0 || syscall(__NR_flock, fd, LOCK_EX | LOCK_NB)) {
		puts("Display memory unavailable or already in use");
		return NULL;
	}
	if (!live(fd, timing)) {
		puts("No matching active display");
		return NULL;
	}
	return map(fd, FB, BYTES, PROT_READ | PROT_WRITE);
}

#endif
