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

/* An amber center and a sparse horizon. Draw at infinity in both eyes. */
static void mark(struct rotation q, struct vec world, int radius, uint32_t color)
{
	struct vec p = eye(q, world);
	int x, y, i, j;

	if (p.z > -0.2)
		return;
	x = WIDTH / 2 - lround(730 * p.x / p.z);
	y = HEIGHT / 2 + lround(730 * p.y / p.z);
	if (x < radius || x >= WIDTH - radius || y < radius || y >= HEIGHT - radius)
		return;
	for (j = -radius; j <= radius; j++) {
		int off = (y + j) * WIDTH * 2 + x;

		for (i = -radius; i <= radius; i++) {
			if (i*i + j*j > radius*radius)
				continue;
			screen[off + i] = color;
			screen[off + i + WIDTH] = color;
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

	screen = calloc(PIXELS, sizeof(*screen));
	if (!screen)
		return 1;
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
	struct vec sum = {}, bias = {}, up = {}, peak = {};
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
		screen = boot_display();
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
			update(&q, add(g, scale(bias, -1)), a, up, dt / 1e9);
			peak.x = fmax(peak.x, fabs(q.v.x));
			peak.y = fmax(peak.y, fabs(q.v.y));
			peak.z = fmax(peak.z, fabs(q.v.z));
		}
		if (view && last - first >= NS && last >= next) {
			if (!matches(wear, "1\n", 2))
				break;
			if (frames)
				draw(drawn, 1);
			draw(q, 0);
			drawn = q;
			frames++;
			next = last + NS / 75;
		}
		if (last - first >= duration * NS)
			break;
	}
	printf("%d samples in %.3fs, %.1f Hz, %d gaps, longest interval %.3f ms\n",
	       count, (last - first) / 1e9, (count - 1) * 1e9 / (last - first), gaps, worst / 1e6);
	printf("%d draws, peak rotation components %.3f %.3f %.3f, final angle %.2f deg\n",
	       frames, peak.x, peak.y, peak.z, 2 * atan2(sqrt(dot(q.v, q.v)), fabs(q.w)) * 180 / M_PI);
	if (stopped || count < 2 || (count - 1) * NS < 950 * (last - first))
		return 1;
	if (view)
		return !frames;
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
