// SPDX-License-Identifier: GPL-2.0-only
/* Check inputs or play a short rumble on paired Quest 1 controllers. */
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

struct hand {
	const char *name;
	const char *keys[4];
	unsigned int codes[4];
	unsigned int down[4], up[4];
	int min[4], max[4];
};

static struct hand hands[] = {
	{ .name = "Oculus Touch Left", .keys = { "X", "Y", "Stick", "Menu" },
	  .codes = { BTN_X, BTN_Y, BTN_THUMBL, BTN_SELECT } },
	{ .name = "Oculus Touch Right", .keys = { "A", "B", "Stick", "Oculus" },
	  .codes = { BTN_A, BTN_B, BTN_THUMBR, BTN_MODE } },
};

static const unsigned int axes[] = { ABS_X, ABS_Y, ABS_Z, ABS_RZ };
static const char * const labels[] = { "Stick X", "Stick Y", "Trigger", "Grip" };

static void usage(const char *program)
{
	fprintf(stderr, "Usage: %s [--rumble left|right]\n", program);
}

static int write_ff_event(int fd, int id, int value)
{
	struct input_event event = {
		.type = EV_FF,
		.code = id,
		.value = value,
	};
	ssize_t written = write(fd, &event, sizeof(event));

	if (written < 0)
		return -1;
	if (written != sizeof(event)) {
		errno = EIO;
		return -1;
	}
	return 0;
}

static int play_rumble(const struct hand *h, const char *path)
{
	unsigned long ff_bits[(FF_MAX / (sizeof(unsigned long) * 8)) + 1] = { 0 };
	struct ff_effect effect = {
		.type = FF_RUMBLE,
		.id = -1,
		.u.rumble.strong_magnitude = 0x4000,
		.replay.length = 250,
	};
	struct timespec remaining = { .tv_nsec = effect.replay.length * 1000000L };
	char name[128] = { 0 };
	int fd, uploaded = 0, result = 1;

	fd = open(path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "Could not open %s for rumble: %s\n", path,
			strerror(errno));
		return 1;
	}
	if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0) {
		fprintf(stderr, "Could not read the input name from %s: %s\n", path,
			strerror(errno));
		goto out;
	}
	name[sizeof(name) - 1] = '\0';
	if (strcmp(name, h->name)) {
		fprintf(stderr, "Expected %s at %s, found %s\n", h->name, path,
			name[0] ? name : "an unnamed input");
		goto out;
	}
	if (ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ff_bits)), ff_bits) < 0) {
		fprintf(stderr, "Could not check force-feedback support on %s: %s\n",
			h->name, strerror(errno));
		goto out;
	}
	if (!(ff_bits[FF_RUMBLE / (sizeof(unsigned long) * 8)] &
	      (1UL << (FF_RUMBLE % (sizeof(unsigned long) * 8))))) {
		fprintf(stderr, "%s does not support FF_RUMBLE\n", h->name);
		goto out;
	}
	if (ioctl(fd, EVIOCSFF, &effect) < 0) {
		fprintf(stderr, "Could not upload a rumble effect to %s: %s\n",
			h->name, strerror(errno));
		goto out;
	}
	uploaded = 1;
	if (write_ff_event(fd, effect.id, 1)) {
		fprintf(stderr, "Could not start rumble on %s: %s\n", h->name,
			strerror(errno));
		goto out;
	}
	printf("Requested %u ms of rumble on %s\n", effect.replay.length, h->name);
	while (nanosleep(&remaining, &remaining) < 0) {
		if (errno == EINTR)
			continue;
		fprintf(stderr, "Could not wait for the rumble pulse to finish: %s\n",
			strerror(errno));
		goto out;
	}
	result = 0;
out:
	if (uploaded) {
		if (write_ff_event(fd, effect.id, 0)) {
			fprintf(stderr, "Could not stop rumble on %s: %s\n", h->name,
				strerror(errno));
			result = 1;
		}
		if (ioctl(fd, EVIOCRMFF, effect.id) < 0) {
			fprintf(stderr, "Could not remove the rumble effect from %s: %s\n",
				h->name, strerror(errno));
			result = 1;
		}
	}
	close(fd);
	return result;
}

static int collect(struct hand *h, int fd)
{
	struct input_event events[64];
	ssize_t size = read(fd, events, sizeof(events));
	unsigned int i, j;

	if (size < 0 && errno == EAGAIN)
		return 0;
	if (size <= 0 || size % sizeof(*events))
		return -1;
	for (i = 0; i < size / sizeof(*events); i++) {
		struct input_event *ev = &events[i];

		if (ev->type == EV_SYN && ev->code == SYN_DROPPED)
			return -1;
		for (j = 0; j < 4; j++) {
			if (ev->type == EV_KEY && ev->code == h->codes[j]) {
				h->down[j] += ev->value == 1;
				h->up[j] += ev->value == 0;
			}
			if (ev->type == EV_ABS && ev->code == axes[j]) {
				if (ev->value < h->min[j])
					h->min[j] = ev->value;
				if (ev->value > h->max[j])
					h->max[j] = ev->value;
			}
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct pollfd fds[2] = { { -1, POLLIN, 0 }, { -1, POLLIN, 0 } };
	glob_t paths;
	unsigned int hand, i;
	struct timespec start, now;
	const struct hand *selected = NULL;

	if (argc == 3 && !strcmp(argv[1], "--rumble")) {
		if (!strcmp(argv[2], "left"))
			selected = &hands[0];
		else if (!strcmp(argv[2], "right"))
			selected = &hands[1];
		else {
			usage(argv[0]);
			return 2;
		}
	} else if (argc != 1) {
		usage(argv[0]);
		return 2;
	}

	if (glob("/sys/class/input/event*/device/name", 0, NULL, &paths)) {
		fprintf(stderr, "No input devices found\n");
		return 1;
	}
	for (i = 0; i < paths.gl_pathc; i++) {
		char name[64], path[64];
		unsigned int number;
		FILE *file = fopen(paths.gl_pathv[i], "r");

		if (!file)
			continue;
		if (!fgets(name, sizeof(name), file))
			name[0] = '\0';
		fclose(file);
		name[strcspn(name, "\n")] = '\0';
		if (sscanf(paths.gl_pathv[i], "/sys/class/input/event%u/", &number) != 1)
			continue;
		for (hand = 0; hand < 2; hand++) {
			if (strcmp(name, hands[hand].name))
				continue;
			snprintf(path, sizeof(path), "/dev/input/event%u", number);
			if (selected) {
				if (selected != &hands[hand])
					continue;
				globfree(&paths);
				return play_rumble(selected, path);
			}
			fds[hand].fd = open(path, O_RDONLY | O_NONBLOCK);
			if (fds[hand].fd < 0) {
				perror(path);
				return 1;
			}
		}
	}
	globfree(&paths);
	if (selected) {
		fprintf(stderr, "%s input not found\n", selected->name);
		return 1;
	}
	if (fds[0].fd < 0 && fds[1].fd < 0) {
		fprintf(stderr, "No Touch inputs. Check SyncBoss and existing pairings.\n");
		return 1;
	}
	puts("For 15 seconds, press the buttons, squeeze the triggers and grips and move the sticks.");
	fflush(stdout);
	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		if (poll(fds, 2, 100) < 0) {
			perror("poll");
			return 1;
		}
		for (hand = 0; hand < 2; hand++) {
			if (fds[hand].revents && collect(&hands[hand], fds[hand].fd)) {
				fprintf(stderr, "%s lost events\n", hands[hand].name);
				return 1;
			}
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while (now.tv_sec - start.tv_sec < 15 ||
		 (now.tv_sec - start.tv_sec == 15 && now.tv_nsec < start.tv_nsec));

	for (hand = 0; hand < 2; hand++) {
		struct hand *h = &hands[hand];

		if (fds[hand].fd < 0) {
			printf("%s missing\n", h->name);
			continue;
		}
		close(fds[hand].fd);
		puts(h->name);
		for (i = 0; i < 4; i++)
			printf("  %s %u down %u up\n", h->keys[i], h->down[i], h->up[i]);
		for (i = 0; i < 4; i++)
			printf("  %s %d to %d\n", labels[i], h->min[i], h->max[i]);
	}
	return 0;
}
