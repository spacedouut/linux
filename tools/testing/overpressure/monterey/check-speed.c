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

static int measure(int cpu)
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

int main(void)
{
	unsigned long allowed = 0;
	int cpu;

	if (syscall(__NR_sched_getaffinity, 0, sizeof(allowed), &allowed) < 0) {
		perror("get CPU list");
		return 1;
	}
	for (cpu = 0; cpu < 8; cpu++)
		if ((allowed & (1UL << cpu)) && measure(cpu))
			return 1;
	return 0;
}
