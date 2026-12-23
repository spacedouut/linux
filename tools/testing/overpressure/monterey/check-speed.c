// SPDX-License-Identifier: GPL-2.0-only
/* Measure active CPU cycles without changing clock or voltage settings. */
#include <nolibc.h>
#include <linux/perf_event.h>

struct sample {
	uint64_t cycles;
	uint64_t running_ns;
};

static uint64_t now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts)) {
		perror("clock_gettime");
		exit(1);
	}
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void snapshot(int fd, struct sample *data)
{
	ssize_t n = read(fd, data, sizeof(*data));

	if (n != sizeof(*data)) {
		if (n < 0)
			perror("read CPU cycles");
		else
			puts("CPU cycle counter unavailable");
		exit(1);
	}
}

/* Four independent integer sequences, with a known result after 65536 steps. */
static int exercise(void)
{
	uint32_t a = 1, b = 2, c = 3, d = 4;
	int i;

	/* Prevent the compiler from folding the entire block into a constant. */
	asm volatile ("" : "+r" (a), "+r" (b), "+r" (c), "+r" (d));
	for (i = 0; i < 65536; i++) {
		a = a * 1664525U + 1013904223U;
		b = b * 22695477U + 1;
		c = c * 1103515245U + 12345;
		d = d * 214013U + 2531011;
	}
	return a == 0x38690001 && b == 0xc19f0002 &&
	       c == 0xc01f0003 && d == 0x5b590004;
}

/* Bound the load even if the supervising shell dies or the console hangs. */
static int run_load(int cpu, int fd, int seconds, int timed)
{
	uint64_t begin = now_ns(), deadline = begin;
	struct sample start, end;
	pid_t parent = getppid();
	int sec;

	if (parent == 1)
		return 1;

	snapshot(fd, &start);
	for (sec = 1; sec <= seconds; sec++) {
		unsigned int blocks = 0;

		deadline += 1000000000ULL;
		while (now_ns() < deadline) {
			if (getppid() != parent)
				return 1;
			if (!exercise()) {
				fprintf(stderr, "CPU%d arithmetic mismatch\n", cpu);
				return 1;
			}
			blocks++;
		}
		snapshot(fd, &end);
		if (!blocks || end.cycles <= start.cycles ||
		    end.running_ns <= start.running_ns)
			return 1;
		printf("LOAD %d %d %llu %llu %u\n", cpu, sec,
		       end.cycles - start.cycles, end.running_ns - start.running_ns, blocks);
		start = end;
	}
	if (timed)
		printf("CPU_TIME %d %llu %llu\n", cpu, begin, now_ns());
	return 0;
}

static int measure(int cpu, int seconds, int timed)
{
	struct perf_event_attr attr = {
		.type = PERF_TYPE_HARDWARE,
		.size = sizeof(attr),
		.config = PERF_COUNT_HW_CPU_CYCLES,
		.read_format = PERF_FORMAT_TOTAL_TIME_RUNNING,
		.pinned = 1,
	};
	unsigned long mask = 1UL << cpu;
	struct sample start, end;
	uint64_t deadline, cycles, ns;
	int fd;

	if (syscall(__NR_sched_setaffinity, 0, sizeof(mask), &mask) < 0) {
		perror("pin to CPU");
		return 1;
	}

	/* Count this task only. Time spent descheduled must not lower the rate. */
	fd = syscall(__NR_perf_event_open, &attr, 0, cpu, -1, 0);
	if (fd < 0) {
		perror("open CPU cycle counter");
		return 1;
	}

	if (seconds) {
		int ret = run_load(cpu, fd, seconds, timed);

		close(fd);
		return ret;
	}

	snapshot(fd, &start);
	deadline = now_ns() + 20000000;
	while (now_ns() < deadline)
		;
	snapshot(fd, &end);
	close(fd);

	if (end.cycles <= start.cycles || end.running_ns <= start.running_ns) {
		printf("CPU%d counter did not advance\n", cpu);
		return 1;
	}
	cycles = end.cycles - start.cycles;
	ns = end.running_ns - start.running_ns;
	printf("CPU%d: %llu MHz (%llu cycles in %llu ns)\n", cpu,
	       (cycles * 1000 + ns / 2) / ns, cycles, ns);
	return 0;
}

int main(int argc, char **argv)
{
	unsigned long allowed = 0;
	int cpu;

	if (argc == 4 && (!strcmp(argv[1], "--load") || !strcmp(argv[1], "--timed-load")) &&
	    argv[2][0] >= '0' && argv[2][0] <= '7' && !argv[2][1]) {
		char *end;
		long seconds = strtol(argv[3], &end, 10);

		if (!*end && seconds >= 1 && seconds <= 245)
			return measure(argv[2][0] - '0', seconds,
				       !strcmp(argv[1], "--timed-load"));
	}
	if (argc != 1) {
		fprintf(stderr, "Usage: check-speed [--load|--timed-load CPU seconds]\n");
		return 1;
	}

	if (syscall(__NR_sched_getaffinity, 0, sizeof(allowed), &allowed) < 0) {
		perror("get CPU list");
		return 1;
	}
	for (cpu = 0; cpu < 8; cpu++)
		if ((allowed & (1UL << cpu)) && measure(cpu, 0, 0))
			return 1;
	return 0;
}
