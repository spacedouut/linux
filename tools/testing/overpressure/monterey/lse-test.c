// SPDX-License-Identifier: GPL-2.0-only
/* Build with aarch64-linux-gnu-gcc -static -O2 -pthread -o lse-test lse-test.c */
#include <assert.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

asm(".arch armv8.3-a");

static uint64_t counter;
static sigjmp_buf resume;
static volatile sig_atomic_t fault_code;
static void *volatile fault_addr;

static void handler(int sig, siginfo_t *info, void *context)
{
	fault_code = info->si_code;
	fault_addr = info->si_addr;
	siglongjmp(resume, sig);
}

#define EXPECT_FAULT(signal, code, addr, insn) do {			\
	int sig = sigsetjmp(resume, 1);					\
	if (!sig)							\
		asm volatile(insn : : "r" (addr) : "x0", "memory");	\
	assert(sig == (signal) && fault_code == (code));			\
	assert(fault_addr == (void *)(addr));				\
} while (0)

static void faults(void)
{
	struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
	size_t len = sysconf(_SC_PAGESIZE);
	char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	assert(p != MAP_FAILED);
	assert(!sigaction(SIGBUS, &sa, NULL));
	assert(!sigaction(SIGSEGV, &sa, NULL));
	assert(!sigaction(SIGILL, &sa, NULL));
	EXPECT_FAULT(SIGBUS, BUS_ADRALN, p + 15, "ldadd xzr, x0, [%0]");
	assert(!mprotect(p, len, PROT_READ));
	EXPECT_FAULT(SIGSEGV, SEGV_ACCERR, p, "swp xzr, x0, [%0]");
	assert(!munmap(p, len));
	EXPECT_FAULT(SIGSEGV, SEGV_MAPERR, p, "ldapr x0, [%0]");
	/* LDAPR with the acquire bit cleared is unallocated on Kryo. */
	switch (sigsetjmp(resume, 1)) {
	case 0:
		asm volatile(".inst 0xf83fc000" : : : "x0", "memory");
		assert(0);
	case SIGILL:
		assert(fault_code == ILL_ILLOPC);
		break;
	default:
		assert(0);
	}
}

static void *adder(void *unused)
{
	for (int i = 0; i < 10000; i++)
		asm volatile("ldaddal %0, xzr, [%1]"
			     : : "r" (1UL), "r" (&counter) : "memory");
	return NULL;
}

#define RMW(op, initial, arg, expected) do {				\
	uint64_t m = (initial), old;					\
	asm volatile(op " %1, %0, [%2]" : "=r" (old)			\
		     : "r" ((uint64_t)(arg)), "r" (&m) : "memory");	\
	assert(old == (uint64_t)(initial) && m == (uint64_t)(expected));	\
} while (0)

static void pair_test(void)
{
	_Alignas(16) uint64_t m[2] = { 1, 2 };
	register uint64_t a asm("x4") = 1, b asm("x5") = 2;
	register uint64_t c asm("x6") = 3, d asm("x7") = 4;

	asm volatile("caspal x4, x5, x6, x7, [%4]"
		     : "+r" (a), "+r" (b) : "r" (c), "r" (d), "r" (m) : "memory");
	assert(a == 1 && b == 2 && m[0] == 3 && m[1] == 4);
	asm volatile("casp x4, x5, x6, x7, [%4]"
		     : "+r" (a), "+r" (b) : "r" (c), "r" (d), "r" (m) : "memory");
	assert(a == 3 && b == 4 && m[0] == 3 && m[1] == 4);
	b = 0;
	asm volatile("casp w4, w5, w6, w7, [%4]"
		     : "+r" (a), "+r" (b) : "r" (c), "r" (d), "r" (m) : "memory");
	assert(a == 3 && !b && m[0] == (4UL << 32 | 3));
}

enum { N = 8192 };
struct state {
	unsigned int start;
	unsigned long count;
	unsigned int seen[2 * N];
};

static void increment(struct state *s, int trapped)
{
	unsigned long one = 1, v;

	for (int i = 0; i < N; i++) {
		if (trapped)
			asm volatile("ldaddal %x1, %x0, [%2]"
				     : "=&r"(v) : "r"(one), "r"(&s->count) : "memory");
		else
			v = __atomic_fetch_add(&s->count, 1, __ATOMIC_SEQ_CST);
		if (v >= 2 * N || __atomic_exchange_n(&s->seen[v], 1, __ATOMIC_RELAXED))
			_exit(21);
	}
}

static int shared_test(void)
{
	struct state *s;
	unsigned long final;
	int ret = 0;
	pid_t pid;

	s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	assert(s != MAP_FAILED);
	pid = fork();
	assert(pid >= 0);
	if (!pid) {
		while (!__atomic_load_n(&s->start, __ATOMIC_ACQUIRE))
			;
		increment(s, 1);
		_exit(0);
	}
	__atomic_store_n(&s->start, 1, __ATOMIC_RELEASE);
	increment(s, 0);
	if (waitpid(pid, &ret, 0) != pid || !WIFEXITED(ret) || WEXITSTATUS(ret)) {
		fprintf(stderr, "worker status %#x\n", ret);
		return 3;
	}
	asm volatile("ldapr %x0, [%1]"
		     : "=r"(final) : "r"(&s->count) : "memory");
	if (final != 2 * N)
		return 4;
	for (int i = 0; i < 2 * N; i++)
		if (s->seen[i] != 1)
			return 5;
	return munmap(s, sizeof(*s));
}

int main(void)
{
	pthread_t threads[4];
	uint64_t m = 0xff, old = 0xff;
	uintptr_t tagged = (uintptr_t)&m | (0x5aUL << 56);

	RMW("ldadd", 40, 2, 42);
	RMW("ldclral", 15, 3, 12);
	RMW("ldeor", 9, 3, 10);
	RMW("ldset", 8, 2, 10);
	RMW("ldsmax", -1, 1, 1);
	RMW("ldsmin", -1, 1, -1);
	RMW("ldumax", -1, 1, -1);
	RMW("ldumin", -1, 1, 1);
	RMW("swpal", 7, 2, 2);
	asm volatile("casalb %w0, %w1, [%2]" : "+r" (old)
		     : "r" (5), "r" (tagged) : "memory");
	assert(old == 0xff && m == 5);
	asm volatile("casal %0, xzr, [%1]" : "+r" (old) : "r" (&m) : "memory");
	assert(old == 5 && m == 5);
	asm volatile("staddh %w0, [%1]" : : "r" (2), "r" (&m) : "memory");
	asm volatile("ldapr %w0, [%1]" : "=r" (old) : "r" (&m) : "memory");
	assert(old == 7 && m == 7);
	pair_test();
	for (int i = 0; i < 4; i++)
		assert(!pthread_create(&threads[i], NULL, adder, NULL));
	for (int i = 0; i < 4; i++)
		assert(!pthread_join(threads[i], NULL));
	assert(counter == 40000);
	assert(!shared_test());
	faults();
	puts("PASS LSE and LDAPR");
	return 0;
}
