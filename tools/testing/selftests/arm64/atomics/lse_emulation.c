// SPDX-License-Identifier: GPL-2.0-only

#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kselftest.h"

#define CHECK_EQ(name, got, want) do { \
	uint64_t got_ = (uint64_t)(got); \
	uint64_t want_ = (uint64_t)(want); \
	ksft_test_result(got_ == want_, "%s: got %#llx, want %#llx\n", \
			 name, (unsigned long long)got_, (unsigned long long)want_); \
} while (0)

#define CHECK_TWO(name, got1, want1, got2, want2) do { \
	uint64_t got1_ = (uint64_t)(got1); \
	uint64_t want1_ = (uint64_t)(want1); \
	uint64_t got2_ = (uint64_t)(got2); \
	uint64_t want2_ = (uint64_t)(want2); \
	ksft_test_result(got1_ == want1_ && got2_ == want2_, \
			 "%s: old=%#llx (want %#llx), mem=%#llx (want %#llx)\n", \
			 name, (unsigned long long)got1_, (unsigned long long)want1_, \
			 (unsigned long long)got2_, (unsigned long long)want2_); \
} while (0)

static void test_swap_alias(void)
{
	uint32_t mem = 0x76543210;
	register uint32_t value asm("w1") = 0x89abcdef;
	register uintptr_t address asm("x0") = (uintptr_t)&mem;

	/* Keep the real SWPA w1,w1,[x0] input/output alias under test. */
	asm volatile("swpa %w[value], %w[value], [%[address]]"
		     : [value] "+r"(value)
		     : [address] "r"(address)
		     : "memory");

	CHECK_TWO("SWPA w1,w1,[x0] alias", value, 0x76543210, mem, 0x89abcdef);
}

static void test_rmw_ops(void)
{
	uint64_t mem64 = 40, old64;
	uint32_t mem32 = 0xff, old32;
	uint16_t mem16 = 0x1234, old16;
	uint8_t mem8 = 0x10, old8;
	uint32_t arg32 = 0x0f;
	uint16_t arg16 = 0xffff;
	uint8_t arg8 = 0x01;
	uint64_t arg64 = 2;

	asm volatile("ldadd %[arg], %[old], [%[p]]"
		     : [old] "=&r"(old64)
		     : [arg] "r"(arg64), [p] "r"(&mem64)
		     : "memory");
	CHECK_TWO("LDADD x", old64, 40, mem64, 42);

	asm volatile("ldclral %w[arg], %w[old], [%[p]]"
		     : [old] "=&r"(old32)
		     : [arg] "r"(arg32), [p] "r"(&mem32)
		     : "memory");
	CHECK_TWO("LDCLR w", old32, 0xff, mem32, 0xf0);

	asm volatile("ldeorh %w[arg], %w[old], [%[p]]"
		     : [old] "=&r"(old16)
		     : [arg] "r"(arg16), [p] "r"(&mem16)
		     : "memory");
	CHECK_TWO("LDEOR h", old16, 0x1234, mem16, 0xedcb);

	asm volatile("ldsetb %w[arg], %w[old], [%[p]]"
		     : [old] "=&r"(old8)
		     : [arg] "r"(arg8), [p] "r"(&mem8)
		     : "memory");
	CHECK_TWO("LDSET b", old8, 0x10, mem8, 0x11);

	mem32 = UINT32_MAX - 4;
	arg32 = 3;
	asm volatile("ldumax %w[arg], %w[old], [%[p]]"
		     : [old] "=&r"(old32)
		     : [arg] "r"(arg32), [p] "r"(&mem32)
		     : "memory");
	CHECK_TWO("LDUMAX w", old32, UINT32_MAX - 4, mem32, UINT32_MAX - 4);

	mem64 = 5;
	arg64 = 3;
	asm volatile("stadd %[arg], [%[p]]"
		     :
		     : [arg] "r"(arg64), [p] "r"(&mem64)
		     : "memory");
	CHECK_EQ("STADD x", mem64, 8);
}

static void test_signed_narrow(void)
{
	uint8_t mem8 = 0x80;
	uint16_t mem16 = 0x7fff;
	uint32_t arg = 1, old;

	asm volatile("ldsmaxb %w[arg], %w[old], [%[p]]"
		     : [old] "=&r"(old)
		     : [arg] "r"(arg), [p] "r"(&mem8)
		     : "memory");
	CHECK_EQ("LDSMAXB -128, 1", mem8, 1);

	arg = UINT16_MAX;
	asm volatile("ldsminh %w[arg], %w[old], [%[p]]"
		     : [old] "=&r"(old)
		     : [arg] "r"(arg), [p] "r"(&mem16)
		     : "memory");
	CHECK_EQ("LDSMINH 32767, -1", mem16, UINT16_MAX);
	(void)old;
}

static void test_wrap(void)
{
	uint64_t mem = UINT64_MAX, old, one = 1;

	asm volatile("ldadd %[arg], %[old], [%[p]]"
		     : [old] "=&r"(old)
		     : [arg] "r"(one), [p] "r"(&mem)
		     : "memory");
	CHECK_TWO("LDADD x wraps", old, UINT64_MAX, mem, 0);
}

#define TEST_CAS_NARROW(insn, label, type, initial, replacement, wrong, failed_replacement) do { \
	type mem = (initial); \
	uint32_t expected = (initial), desired = (replacement); \
	int pass; \
	asm volatile(insn " %w[expected], %w[desired], [%[p]]" \
		     : [expected] "+&r"(expected) \
		     : [desired] "r"(desired), [p] "r"(&mem) \
		     : "memory"); \
	pass = expected == (initial) && mem == (replacement); \
	expected = (wrong); \
	desired = (failed_replacement); \
	asm volatile(insn " %w[expected], %w[desired], [%[p]]" \
		     : [expected] "+&r"(expected) \
		     : [desired] "r"(desired), [p] "r"(&mem) \
		     : "memory"); \
	pass = pass && expected == (replacement) && mem == (replacement); \
	ksft_test_result(pass, "%s success and mismatch\n", label); \
} while (0)

static void test_cas(void)
{
	uint32_t mem32 = 0x12345678, expected32 = mem32, desired32 = 0x87654321;
	uint64_t mem64 = 0x0123456789abcdef, expected64 = mem64;
	uint64_t desired64 = 0xfedcba9876543210;
	int pass;

	TEST_CAS_NARROW("casb", "CASB", uint8_t, 0x5a, 0xa5, 0x11, 0x44);
	TEST_CAS_NARROW("cash", "CASH", uint16_t, 0x1357, 0x2468, 0x1111, 0x2222);

	asm volatile("cas %w[expected], %w[desired], [%[p]]"
		     : [expected] "+&r"(expected32)
		     : [desired] "r"(desired32), [p] "r"(&mem32)
		     : "memory");
	pass = expected32 == 0x12345678 && mem32 == 0x87654321;
	expected32 = 0x55;
	desired32 = 0x11111111;
	asm volatile("cas %w[expected], %w[desired], [%[p]]"
		     : [expected] "+&r"(expected32)
		     : [desired] "r"(desired32), [p] "r"(&mem32)
		     : "memory");
	ksft_test_result(pass && expected32 == 0x87654321 && mem32 == 0x87654321,
			 "CAS w success and mismatch\n");

	asm volatile("casal %[expected], %[desired], [%[p]]"
		     : [expected] "+&r"(expected64)
		     : [desired] "r"(desired64), [p] "r"(&mem64)
		     : "memory");
	pass = expected64 == 0x0123456789abcdef && mem64 == 0xfedcba9876543210;
	expected64 = 0;
	desired64 = 0x1111111111111111;
	asm volatile("casal %[expected], %[desired], [%[p]]"
		     : [expected] "+&r"(expected64)
		     : [desired] "r"(desired64), [p] "r"(&mem64)
		     : "memory");
	ksft_test_result(pass && expected64 == 0xfedcba9876543210 &&
			 mem64 == 0xfedcba9876543210,
			 "CASAL x success and mismatch\n");
}

static void test_casp(void)
{
	{
		__attribute__((aligned(8))) uint32_t pair[2] = { 1, 2 };
		register uint32_t c0 asm("w4") = 1, c1 asm("w5") = 2;
		register uint32_t n0 asm("w6") = 3, n1 asm("w7") = 4;
		register uintptr_t p asm("x0") = (uintptr_t)pair;

		asm volatile("casp %w[c0], %w[c1], %w[n0], %w[n1], [%[p]]"
			     : [c0] "+r"(c0), [c1] "+r"(c1)
			     : [n0] "r"(n0), [n1] "r"(n1), [p] "r"(p)
			     : "memory");
		CHECK_TWO("CASP w pair", ((uint64_t)c1 << 32) | c0,
			  (2ULL << 32) | 1, ((uint64_t)pair[1] << 32) | pair[0],
			  (4ULL << 32) | 3);
	}

	{
		__attribute__((aligned(16))) uint64_t pair[2] = { 0x10000000b, 22 };
		register uint64_t c0 asm("x4") = 0x10000000b, c1 asm("x5") = 22;
		register uint64_t n0 asm("x6") = 33, n1 asm("x7") = 44;
		register uintptr_t p asm("x0") = (uintptr_t)pair;

		asm volatile("caspal %[c0], %[c1], %[n0], %[n1], [%[p]]"
			     : [c0] "+r"(c0), [c1] "+r"(c1)
			     : [n0] "r"(n0), [n1] "r"(n1), [p] "r"(p)
			     : "memory");
		/* Save both outputs before calling the test harness. */
		ksft_test_result(c0 == 0x10000000b && c1 == 22 &&
				 pair[0] == 33 && pair[1] == 44, "CASPAL x pair\n");
		c0 = 33;
		c1 = 99;
		n0 = 55;
		n1 = 66;
		p = (uintptr_t)pair;
		asm volatile("caspal %[c0], %[c1], %[n0], %[n1], [%[p]]"
			     : [c0] "+r"(c0), [c1] "+r"(c1)
			     : [n0] "r"(n0), [n1] "r"(n1), [p] "r"(p)
			     : "memory");
		ksft_test_result(c0 == 33 && c1 == 44 && pair[0] == 33 && pair[1] == 44,
				 "CASPAL mismatch in high word\n");
	}
}

static void test_ldapr(void)
{
	uint64_t mem64 = 0x0123456789abcdef, old64;
	uint32_t mem32 = 0x89abcdef, old32;

	asm volatile("ldapr %w[old], [%[p]]"
		     : [old] "=r"(old32)
		     : [p] "r"(&mem32)
		     : "memory");
	CHECK_EQ("LDAPR w", old32, mem32);

	asm volatile("ldapr %[old], [%[p]]"
		     : [old] "=r"(old64)
		     : [p] "r"(&mem64)
		     : "memory");
	CHECK_EQ("LDAPR x", old64, mem64);
}

static void test_fault(int sig, const char *name)
{
	pid_t child = fork();
	int status;

	if (!child) {
		uint64_t data[4] __attribute__((aligned(16))) = {};
		void *p = (char *)data + 15;

		if (sig == SIGILL) {
			/* A permanently undefined instruction must still trap. */
			asm volatile("udf #0");
		} else {
			if (sig == SIGSEGV) {
				p = mmap(NULL, getpagesize(), PROT_READ,
					 MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
				if (p == MAP_FAILED)
					_exit(1);
			}
			asm volatile("stadd %x[value], [%[p]]"
				     : : [value] "r"(1UL), [p] "r"(p) : "memory");
		}
		_exit(1);
	}
	ksft_test_result(child > 0 && waitpid(child, &status, 0) == child &&
			 WIFSIGNALED(status) && WTERMSIG(status) == sig, "%s\n", name);
}

#define THREADS 4
#define ITERATIONS 2000

static volatile uint64_t counter;

static void *increment(void *unused)
{
	uint64_t one = 1;
	int i;

	(void)unused;

	for (i = 0; i < ITERATIONS; i++) {
		uint64_t old;

		asm volatile("ldaddal %[arg], %[old], [%[p]]"
			     : [old] "=&r"(old)
			     : [arg] "r"(one), [p] "r"(&counter)
			     : "memory");
		(void)old;
	}

	return NULL;
}

static void test_contention(void)
{
	pthread_t threads[THREADS];
	int created = 0, joined = 0, i;

	counter = 0;
	for (i = 0; i < THREADS; i++) {
		if (pthread_create(&threads[i], NULL, increment, NULL))
			break;
		created++;
	}

	for (i = 0; i < created; i++) {
		if (pthread_join(threads[i], NULL))
			break;
		joined++;
	}

	ksft_test_result(created == THREADS && joined == THREADS &&
			 counter == THREADS * ITERATIONS,
			 "contended LDADDAL (%d threads x %d) got %llu\n",
			 THREADS, ITERATIONS, (unsigned long long)counter);
}

int main(void)
{
	unsigned long caps = getauxval(AT_HWCAP);
	unsigned long required = HWCAP_ATOMICS | HWCAP_LRCPC;

	ksft_print_header();
	if ((caps & required) != required &&
	    access("/sys/module/lse_emul/parameters/count", F_OK))
		ksft_exit_skip("CPU lacks LSE or LDAPR and emulation is unavailable\n");
	ksft_set_plan(23);

	test_swap_alias();
	test_rmw_ops();
	test_signed_narrow();
	test_wrap();
	test_cas();
	test_casp();
	test_ldapr();
	test_fault(SIGBUS, "Misaligned atomic across a 16-byte boundary");
	test_fault(SIGSEGV, "Atomic write to a read-only page");
	test_fault(SIGILL, "Unrelated undefined instruction");
	test_contention();

	ksft_finished();
}
