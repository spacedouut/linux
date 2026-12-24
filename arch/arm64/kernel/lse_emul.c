// SPDX-License-Identifier: GPL-2.0-only
/*
 * Emulate AArch64 userspace LSE atomics and LDAPR on Armv8.0.
 * Derived from Nicolas Riera's Quest1-SteamOS kernel/lse_emul.c
 * (56affaac41bd994e49b6fcfe2ac7040d9fc2b5c0).
 * Copyright (c) 2026 Quest1-SteamOS contributors
 */
#include <linux/moduleparam.h>
#include <linux/percpu.h>
#include <linux/uaccess.h>

#include <asm/asm-extable.h>
#include <asm/insn.h>
#include <asm/traps.h>

static DEFINE_PER_CPU(unsigned long, lse_count);

static int count_get(char *buf, const struct kernel_param *kp)
{
	unsigned long total = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		total += READ_ONCE(per_cpu(lse_count, cpu));
	return sysfs_emit(buf, "%lu\n", total);
}

static const struct kernel_param_ops count_ops = {
	.get = count_get,
};
module_param_cb(count, &count_ops, NULL, 0444);

/*
 * Give all variants acquire/release ordering. On exclusive store failure,
 * return to the instruction with its registers intact to retry in userspace.
 */
#define LSE_CMPXCHG(suffix, width, type)				\
do {									\
	asm volatile(							\
	"1:	ldaxr" suffix " %" width "[val], %[mem]\n"		\
	"	cmp	%[val], %[old]\n"				\
	"	b.ne	3f\n"						\
	"2:	stlxr" suffix " %w[ret], %" width "[new], %[mem]\n"	\
	"	b	4f\n"						\
	"3:	clrex\n"						\
	"4:\n"								\
	_ASM_EXTABLE_UACCESS_ERR(1b, 4b, %w[ret])			\
	_ASM_EXTABLE_UACCESS_ERR(2b, 4b, %w[ret])			\
	: [ret] "+&r" (ret), [val] "=&r" (val),				\
	  [mem] "+Q" (*(type __user *)ptr)				\
	: [old] "r" (old), [new] "r" (new)				\
	: "memory", "cc");						\
} while (0)

static int user_cmpxchg(void __user *ptr, unsigned int size, u64 old,
			u64 new, u64 *result)
{
	int ret = 0;
	u64 val;

	uaccess_enable_privileged();
	switch (size) {
	case 0:
		LSE_CMPXCHG("b", "w", u8);
		break;
	case 1:
		LSE_CMPXCHG("h", "w", u16);
		break;
	case 2:
		LSE_CMPXCHG("", "w", u32);
		break;
	default:
		LSE_CMPXCHG("", "x", u64);
	}
	uaccess_disable_privileged();
	if (!ret)
		*result = val;
	return ret;
}

/*
 * LDAXP alone need not return a consistent pair on Armv8.0. Validate it
 * with STLXP even on mismatch, storing the observed pair back unchanged.
 */
static int user_cmpxchg_pair(void __user *ptr, u64 old, u64 old_hi,
			     u64 new, u64 new_hi, u64 *result, u64 *result_hi)
{
	u64 lo, hi, store_lo, store_hi;
	int ret;

	uaccess_enable_privileged();
	asm volatile(
	"1:	ldaxp	%[lo], %[hi], %[mem]\n"
	"	cmp	%[lo], %[old]\n"
	"	ccmp	%[hi], %[old_hi], #0, eq\n"
	"	csel	%[sl], %[new], %[lo], eq\n"
	"	csel	%[sh], %[new_hi], %[hi], eq\n"
	"2:	stlxp	%w[ret], %[sl], %[sh], %[mem]\n"
	"3:\n"
	_ASM_EXTABLE_UACCESS_ERR(1b, 3b, %w[ret])
	_ASM_EXTABLE_UACCESS_ERR(2b, 3b, %w[ret])
	: [ret] "=&r" (ret), [lo] "=&r" (lo), [hi] "=&r" (hi),
	  [sl] "=&r" (store_lo), [sh] "=&r" (store_hi),
	  [mem] "+Q" (*(u128 __user *)ptr)
	: [old] "r" (old), [old_hi] "r" (old_hi),
	  [new] "r" (new), [new_hi] "r" (new_hi)
	: "memory", "cc");
	uaccess_disable_privileged();
	if (!ret) {
		*result = lo;
		*result_hi = hi;
	}
	return ret;
}

static int user_load(void __user *ptr, unsigned int size, u64 *val)
{
	switch (size) {
	case 0:
		return __get_user(*val, (u8 __user *)ptr);
	case 1:
		return __get_user(*val, (u16 __user *)ptr);
	case 2:
		return __get_user(*val, (u32 __user *)ptr);
	default:
		return __get_user(*val, (u64 __user *)ptr);
	}
}

static u64 atomic_result(unsigned int op, u64 old, u64 v, unsigned int sign)
{
	switch (op) {
	case 0: /* LDADD */
		return old + v;
	case 1: /* LDCLR */
		return old & ~v;
	case 2: /* LDEOR */
		return old ^ v;
	case 3: /* LDSET */
		return old | v;
	case 4: /* LDSMAX */
		return sign_extend64(old, sign) > sign_extend64(v, sign) ? old : v;
	case 5: /* LDSMIN */
		return sign_extend64(old, sign) < sign_extend64(v, sign) ? old : v;
	case 6: /* LDUMAX */
		return max(old, v);
	case 7: /* LDUMIN */
		return min(old, v);
	default: /* SWP */
		return v;
	}
}

static u64 read_wpair(struct pt_regs *regs, unsigned int r)
{
	return (u32)pt_regs_read_reg(regs, r) | pt_regs_read_reg(regs, r + 1) << 32;
}

bool try_emulate_lse(struct pt_regs *regs, u32 insn)
{
	unsigned int size = insn >> 30, op = (insn >> 12) & 15;
	unsigned int rs = (insn >> 16) & 31, rn = (insn >> 5) & 31, rt = insn & 31;
	unsigned int bytes = 1U << size, sign = bytes * 8 - 1;
	unsigned long addr = rn == 31 ? regs->sp : regs->regs[rn];
	u64 mask = GENMASK_ULL(sign, 0);
	u64 src = pt_regs_read_reg(regs, rs) & mask;
	u64 val, hi, old, new;
	void __user *ptr;
	int ret;
	enum { RMW, LDAPR, CAS, CASP } kind;

	if ((insn & 0x3ffffc00) == 0x38bfc000) {
		kind = LDAPR;
	} else if ((insn & 0x3f200c00) == 0x38200000 && op <= 8) {
		kind = RMW;
	} else if ((insn & 0x3fa07c00) == 0x08a07c00) {
		kind = CAS;
	} else if ((insn & 0xbfa07c00) == 0x08207c00 && !((rs | rt) & 1)) {
		kind = CASP;
		bytes = 8U << size;
	} else {
		return false;
	}

	if (!access_ok((void __user *)untagged_addr(addr), bytes))
		goto fault;
	if (!IS_ALIGNED(addr, bytes)) {
		arm64_force_sig_fault(SIGBUS, BUS_ADRALN, addr, "unaligned atomic access");
		return true;
	}

	ptr = uaccess_mask_ptr((void __user *)addr);
	switch (kind) {
	case LDAPR:
		ret = user_load(ptr, size, &val);
		/* Order later accesses after the emulated acquire load. */
		smp_mb();
		break;
	case RMW:
		if (user_load(ptr, size, &old))
			goto fault;
		new = atomic_result(op, old, src, sign);
		ret = user_cmpxchg(ptr, size, old, new, &val);
		if (!ret && val != old)
			return true;
		break;
	case CAS:
		ret = user_cmpxchg(ptr, size, src, pt_regs_read_reg(regs, rt), &val);
		break;
	case CASP:
		if (size) {
			ret = user_cmpxchg_pair(ptr, pt_regs_read_reg(regs, rs),
						pt_regs_read_reg(regs, rs + 1),
						pt_regs_read_reg(regs, rt),
						pt_regs_read_reg(regs, rt + 1), &val, &hi);
		} else {
			ret = user_cmpxchg(ptr, 3, read_wpair(regs, rs),
					   read_wpair(regs, rt), &val);
			if (!ret) {
				hi = val >> 32;
				val = (u32)val;
			}
		}
		break;
	}
	if (ret < 0)
		goto fault;
	if (ret)
		return true;

	pt_regs_write_reg(regs, kind == RMW || kind == LDAPR ? rt : rs, val);
	if (kind == CASP)
		pt_regs_write_reg(regs, rs + 1, hi);
	this_cpu_inc(lse_count);
	arm64_skip_faulting_instruction(regs, AARCH64_INSN_SIZE);
	return true;

fault:
	arm64_notify_segfault(addr);
	return true;
}
