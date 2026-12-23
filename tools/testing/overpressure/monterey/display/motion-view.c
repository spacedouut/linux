// SPDX-License-Identifier: GPL-2.0-only
/* Short, rotation-only view test for the Quest 1 Samsung PVT RAM image. */
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define WIDTH 1440
#define HEIGHT 1600
#include "boot-display.h"

#define ZERO "/run/gyro-zero"
#define NS 1000000000LL
#define GOLD 0xffefa944
#define TEAL 0xff32bcb1
#define BLACK 0xff000000
#define LINES 1624
#define LINE_COUNT 0xb0
#define MARGIN 300

struct sample {
	int32_t a[3], g[3];
	int64_t ns;
};

struct vec {
	double x, y, z;
};

struct rotation {
	double w;
	struct vec v;
};

static const struct rotation identity = { .w = 1 };
static volatile sig_atomic_t stopped;
static volatile uint32_t *screen;

static void stop(int sig)
{
	stopped = 1;
}

static struct vec add(struct vec a, struct vec b)
{
	return (struct vec){ a.x + b.x, a.y + b.y, a.z + b.z };
}

static struct vec scale(struct vec a, double k)
{
	return (struct vec){ a.x * k, a.y * k, a.z * k };
}

static struct vec cross(struct vec a, struct vec b)
{
	return (struct vec){ a.y*b.z - a.z*b.y, a.z*b.x - a.x*b.z, a.x*b.y - a.y*b.x };
}

static double dot(struct vec a, struct vec b)
{
	return a.x*b.x + a.y*b.y + a.z*b.z;
}

/* Sensor axes to right, up, back, in SI units. */
static struct vec axes(const int32_t *raw)
{
	return (struct vec){ -1e-6 * raw[1], -1e-6 * raw[0], -1e-6 * raw[2] };
}

/* Transform a fixed world direction into the current eye frame. */
static struct vec eye(struct rotation q, struct vec world)
{
	struct vec t = scale(cross(q.v, world), 2);

	return add(world, add(scale(t, -q.w), cross(q.v, t)));
}

static void update(struct rotation *q, struct vec rate, struct vec a, struct vec up, double dt)
{
	double gravity = sqrt(dot(a, a));
	struct vec half;
	double norm;

	/* Only trust gravity for slow tilt correction near one g. */
	if (fabs(gravity - 9.81) < 0.7)
		rate = add(rate, scale(cross(a, eye(*q, up)), 0.6 / gravity));
	half = scale(rate, dt / 2);
	*q = (struct rotation){
		q->w - dot(q->v, half),
		add(q->v, add(scale(half, q->w), cross(q->v, half)))
	};
	norm = sqrt(q->w*q->w + dot(q->v, q->v));
	q->w /= norm;
	q->v = scale(q->v, 1 / norm);
}

/* The handoff buffer is live. Change only the middle rows while both
 * panels are scanning the outer rows. Treat the end and start of two
 * adjacent scans as one opportunity to draw the next picture.
 */
static int read_scan(volatile uint32_t *left, uint32_t *frame, int *line)
{
	volatile uint32_t *right = left + (INTF2 - INTF1) / 4;
	uint32_t f = left[FRAMES / 4];
	int a = left[LINE_COUNT / 4], b = right[LINE_COUNT / 4];

	if (f != right[FRAMES / 4] || f != left[FRAMES / 4] ||
	    a < 0 || a > LINES || b < 0 || b > LINES || abs(a - b) > 4)
		return 0;
	if (a > LINES / 2) {
		a -= LINES;
		f++;
	}
	*frame = f;
	*line = a;
	return 1;
}

static int window(volatile uint32_t *left, uint32_t *frame, int *line)
{
	/* The counters can roll over between two MMIO reads. */
	return read_scan(left, frame, line) || read_scan(left, frame, line);
}

static uint32_t edge(uint32_t color, double coverage)
{
	uint32_t out = BLACK;
	int i;

	for (i = 0; i < 24; i += 8)
		out |= (uint32_t)(((color >> i) & 255) * coverage) << i;
	return out;
}

/* An amber center and a sparse horizon. Draw at infinity in both eyes. */
static void mark(struct rotation q, struct vec world, int radius, uint32_t color)
{
	struct vec p = eye(q, world);
	double cx, cy, outer = radius + 0.5;
	int x, y, i, j;

	if (p.z > -0.2)
		return;
	cx = WIDTH / 2 - 730 * p.x / p.z;
	cy = HEIGHT / 2 + 730 * p.y / p.z;
	x = lround(cx);
	y = lround(cy);
	if (x < radius || x >= WIDTH - radius ||
	    y < MARGIN + radius || y >= HEIGHT - MARGIN - radius)
		return;
	for (j = -radius; j <= radius; j++) {
		int off = (y + j) * WIDTH * 2 + x;
		double dy = y + j - cy;

		for (i = -radius; i <= radius; i++) {
			double dx = x + i - cx;
			double r2 = dx * dx + dy * dy;
			uint32_t rgb = color;

			if (r2 >= outer * outer)
				continue;
			if (color != BLACK && r2 > (outer - 1) * (outer - 1))
				rgb = edge(color, outer - sqrt(r2));
			screen[off + i] = rgb;
			screen[off + i + WIDTH] = rgb;
		}
	}
}

static void draw(struct rotation q, int erase)
{
	int i;

	for (i = -8; i <= 8; i++) {
		struct vec dir = { i * 0.15, 0, -1 };

		mark(q, dir, i ? 6 : 17, erase ? BLACK : (i ? TEAL : GOLD));
	}
	mark(q, (struct vec){ 0, 0.14, -1 }, 9, erase ? BLACK : GOLD);
}

static int simulate(void)
{
	const struct vec turn[] = { {0, -1, 0}, {1, 0, 0}, {0, 0, -1} };
	const struct vec forward = { 0, 0, -1 };
	const struct vec up = { 0, 1, 0 };
	struct vec zero = {};
	int i, j;

	uint32_t counters[(INTF2 - INTF1 + LINE_COUNT) / 4 + 1] = {};
	uint32_t *right = counters + (INTF2 - INTF1) / 4;
	uint32_t frame;
	int line, center = WIDTH * HEIGHT + WIDTH / 2;

	counters[LINE_COUNT / 4] = right[LINE_COUNT / 4] = LINES - 50;
	if (!window(counters, &frame, &line) || frame != 1 || line != -50)
		return 1;
	counters[FRAMES / 4] = right[FRAMES / 4] = 1;
	counters[LINE_COUNT / 4] = right[LINE_COUNT / 4] = 50;
	if (!window(counters, &frame, &line) || frame != 1 || line != 50)
		return 1;
	right[LINE_COUNT / 4] = 500;
	if (window(counters, &frame, &line))
		return 1;

	screen = calloc(PIXELS, sizeof(*screen));
	if (!screen)
		return 1;
	draw(identity, 0);
	if (screen[center] != GOLD || screen[center + WIDTH] != GOLD)
		return 1;
	draw(identity, 1);
	for (i = 0; i < 3; i++) {
		struct rotation q = identity;

		for (j = 0; j < 500; j++)
			update(&q, turn[i], zero, up, 0.001);
		if ((!i && eye(q, forward).x > -0.47) ||
		    (i == 1 && eye(q, forward).y > -0.47) ||
		    (i == 2 && eye(q, up).x > -0.47))
			return 1;
		draw(q, 0);
		draw(q, 1);
		for (j = 0; j < 500; j++)
			update(&q, scale(turn[i], -1), zero, up, 0.001);
		if (fabs(q.w - 1) > 1e-8)
			return 1;
	}
	for (i = 0; i < PIXELS; i++)
		if (screen[i] && screen[i] != BLACK)
			return 1;
	free((void *)screen);
	puts("Motion rotation and erase checks passed");
	return 0;
}

static int64_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * NS + ts.tv_nsec;
}

static int run(int view, const char *wear)
{
	struct rotation q = identity, drawn = identity;
	struct vec sum = {}, bias = {}, up = {}, rate = {};
	volatile uint32_t *timing = NULL;
	uint32_t previous = 0;
	int missed = 0, late = 0, longest = 0;
	struct pollfd fd = { .fd = STDIN_FILENO, .events = POLLIN };
	struct sample samples[64];
	int64_t first = 0, last = 0, next = 0, worst = 0, deadline;
	int count = 0, used = 0, gaps = 0, frames = 0;
	double energy = 0;
	int duration = view ? 12 : 7;
	FILE *file;

	if (view) {
		file = fopen(ZERO, "r");
		if (!file || fscanf(file, "%lf %lf %lf", &bias.x, &bias.y, &bias.z) != 3)
			return 1;
		fclose(file);
		screen = boot_display(&timing);
		if (!screen)
			return 1;
	}
	deadline = now() + (duration + 3) * NS;
	while (!stopped && now() < deadline) {
		int n, i;

		if (poll(&fd, 1, 500) != 1)
			return 1;
		n = read(0, samples, sizeof(samples));
		if (n <= 0 || n % sizeof(*samples))
			return 1;
		for (i = 0; i < n / (int)sizeof(*samples); i++) {
			struct sample *s = samples + i;
			struct vec a = axes(s->a), g = axes(s->g);
			int64_t dt = s->ns - last;

			if (!count)
				first = s->ns;
			else if (dt <= 0 || dt > NS / 20)
				return 1;
			else {
				if (dt > worst)
					worst = dt;
				gaps += dt > 1500000;
			}
			count++;
			last = s->ns;
			if (last - first < NS / 2)
				continue;
			if (last - first < (view ? 1 : 3) * NS) {
				up = add(up, a);
				sum = add(sum, g);
				energy += dot(g, g);
				used++;
				continue;
			}
			if (used) {
				double norm = sqrt(dot(up, up));

				if (fabs(norm / used - 9.81) > 1.0)
					return 1;
				up = scale(up, 1 / norm);
				if (!view) {
					bias = scale(sum, 1.0 / used);
					if (energy / used - dot(bias, bias) > 0.0004 ||
					    dot(bias, bias) > 0.04) {
						puts("Headset moved during zeroing");
						return 1;
					}
				}
				used = 0;
			}
			g = add(g, scale(bias, -1));
			update(&q, g, a, up, dt / 1e9);
			rate = add(scale(rate, 0.75), scale(g, 0.25));
		}
		if (view && last - first >= NS && last >= next) {
			struct rotation pose = q;
			uint32_t frame, end;
			int line, finish;

			if (!matches(wear, "1\n", 2))
				break;
			if (window(timing, &frame, &line) && line > -245 && line < 65 &&
			    (!frames || frame != previous)) {
				/* Predict only the displayed pose to mid-refresh. */
				double dt = (0.5 - (double)line / LINES) / 72;

				update(&pose, rate, (struct vec){}, up, dt);
				if (frames) {
					missed += frame - previous - 1;
					draw(drawn, 1);
				}
				draw(pose, 0);
				__sync_synchronize();
				if (!window(timing, &end, &finish) || end != frame ||
				    finish > MARGIN - 50) {
					late++;
				} else if (finish - line > longest) {
					longest = finish - line;
				}
				drawn = pose;
				previous = frame;
				frames++;
				next = last + NS / 110;
			}
		}
		if (last - first >= duration * NS)
			break;
	}
	printf("%d samples in %.3fs, %.1f Hz, %d gaps, longest interval %.3f ms\n",
	       count, (last - first) / 1e9, (count - 1) * 1e9 / (last - first), gaps, worst / 1e6);
	if (view)
		printf("%d draws, %d missed refreshes, %d late draws, max on-time draw %d lines\n",
		       frames, missed, late, longest);
	else
		printf("Still drift %.2f deg\n",
		       2 * atan2(sqrt(dot(q.v, q.v)), fabs(q.w)) * 180 / M_PI);
	if (stopped || count < 2 || (count - 1) * NS < 950 * (last - first))
		return 1;
	if (view)
		return !frames || late || missed;
	if (last - first < duration * NS || dot(q.v, q.v) > 0.0003)
		return 1;
	file = fopen(ZERO, "w");
	if (!file)
		return 1;
	fprintf(file, "%.10f %.10f %.10f\n", bias.x, bias.y, bias.z);
	return fclose(file) != 0;
}

int main(int argc, char **argv)
{
	int ret;

	if (argc == 2 && !strcmp(argv[1], "--simulate"))
		return simulate();
	if (argc != 3 || (strcmp(argv[1], "--view") && strcmp(argv[1], "--still")))
		return 2;
	signal(SIGHUP, stop);
	signal(SIGINT, stop);
	signal(SIGTERM, stop);
	ret = run(!strcmp(argv[1], "--view"), argv[2]);
	if (screen)
		for (int i = 0; i < PIXELS; i++)
			screen[i] = BLACK;
	return ret;
}
