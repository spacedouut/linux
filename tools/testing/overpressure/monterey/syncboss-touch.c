// SPDX-License-Identifier: GPL-2.0-only
/* Passive Quest 1 Touch stream ABI check. See syncboss.md before use. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>
#include <linux/syncboss.h>

#define PULSAR_DATA	0x8f
#define DEVICES_CHANGED	0x93
#define WINDOW_MS	5000
#define SKIP		4

struct counts {
	unsigned int hand[2];
	unsigned int changes;
	unsigned int other;
};

static int count_record(struct counts *counts, const uint8_t *buf, size_t len)
{
	const size_t header = sizeof(struct syncboss_driver_data_header_t);
	const uint8_t *packet, *type;

	if (len < header + 3 || buf[0] != SYNCBOSS_DRIVER_HEADER_VERSION_V1 ||
	    buf[1] != header || buf[2])
		return -EPROTO;

	packet = buf + header;
	if (packet[1] || len != header + 3 + packet[2])
		return -EPROTO;

	if (packet[0] == DEVICES_CHANGED) {
		counts->changes++;
		return 0;
	}
	if (packet[0] != PULSAR_DATA)
		return -EPROTO;

	/* The Pulsar type follows an opaque 64-bit ID. Leave input to the runtime. */
	if (packet[2] >= 19 && packet[2] <= 71) {
		type = packet + 3 + 8;
		if (type[0] == 1 && type[1] == 0x11 && type[2] < 2) {
			counts->hand[type[2]]++;
			return 0;
		}
	}
	counts->other++;
	return 0;
}

static int64_t now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_BOOTTIME, &ts))
		return -1;
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int observe(int fd, struct counts *counts)
{
	struct syncboss_driver_stream_type_filter filter = {
		.selected_types = { PULSAR_DATA, DEVICES_CHANGED },
		.num_selected = 2,
	};
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int64_t start, now;
	bool draining = true;
	uint8_t buf[255];

	if (ioctl(fd, SYNCBOSS_SET_STREAMFILTER_IOCTL, &filter))
		return -errno;
	start = now_ms();
	if (start < 0)
		return -errno;

	/* An open reader can receive unfiltered packets before its ioctl. */
	for (;;) {
		ssize_t n;
		int rc;

		now = now_ms();
		if (now < 0)
			return -errno;
		if (now - start >= WINDOW_MS)
			return draining ? -ETIMEDOUT : 0;
		if (!draining) {
			rc = poll(&pfd, 1, WINDOW_MS - (now - start));
			if (rc < 0 && errno == EINTR)
				continue;
			if (rc <= 0)
				return rc ? -errno : 0;
			if (pfd.revents != POLLIN)
				return -EIO;
		}

		n = read(fd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EAGAIN)
				draining = false;
			else if (errno != EINTR)
				return -errno;
			continue;
		}
		if (!n)
			return -EIO;
		if (!draining) {
			rc = count_record(counts, buf, n);
			if (rc)
				return rc;
		}
	}
}

static int selftest(void)
{
	struct counts counts = {};
	uint8_t data[25] = { 1, 3, 0, PULSAR_DATA, 0, 19, [14] = 1, 0x11, 0 };
	uint8_t change[] = { 1, 3, 0, DEVICES_CHANGED, 0, 0 };

	if (count_record(&counts, data, sizeof(data)) ||
	    count_record(&counts, change, sizeof(change)))
		return 1;
	change[3] = 0x90;
	if (count_record(&counts, change, sizeof(change)) != -EPROTO)
		return 1;
	change[3] = DEVICES_CHANGED;
	change[2] = 1;
	if (count_record(&counts, change, sizeof(change)) != -EPROTO ||
	    count_record(&counts, change, 2) != -EPROTO)
		return 1;
	data[16] = 1;
	if (count_record(&counts, data, sizeof(data)))
		return 1;
	data[15] = 0;
	if (count_record(&counts, data, sizeof(data)) ||
	    count_record(&counts, data, sizeof(data) - 1) != -EPROTO)
		return 1;
	data[4] = 7;
	if (count_record(&counts, data, sizeof(data)) != -EPROTO ||
	    counts.hand[0] != 1 || counts.hand[1] != 1 ||
	    counts.changes != 1 || counts.other != 1)
		return 1;
	puts("PASS synthetic Touch stream records");
	return 0;
}

int main(int argc, char **argv)
{
	struct counts counts = {};
	int fd, rc;

	if (argc == 1)
		return selftest();
	if (argc != 2 || strcmp(argv[1], "--observe")) {
		fprintf(stderr, "usage: %s [--observe]\n", argv[0]);
		return 2;
	}

	if (prctl(PR_SET_DUMPABLE, 0L)) {
		perror("disable core dumps");
		return 1;
	}
	fd = open("/dev/syncboss_stream0", O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		perror("open SyncBoss stream");
		return 1;
	}
	rc = observe(fd, &counts);
	close(fd);
	if (rc) {
		fprintf(stderr, "stream check failed: %s\n", strerror(-rc));
		return 1;
	}
	printf("LCON left=%u right=%u changes=%u other=%u\n",
	       counts.hand[0], counts.hand[1], counts.changes, counts.other);
	return counts.hand[0] && counts.hand[1] ? 0 : SKIP;
}
