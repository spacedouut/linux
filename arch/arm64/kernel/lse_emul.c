// SPDX-License-Identifier: GPL-2.0-only
/*
 * AArch64 EL0 LSE and LDAPR for Kryo 280. Adapted from Quest1-SteamOS
 * kernel/lse_emul.c. Use acquire/release even for relaxed operations.
 */
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/percpu.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>

#include <asm/cpufeature.h>
#include <asm/insn.h>
#include <asm/traps.h>

static DEFINE_PER_CPU(unsigned long, lse_count);

static int count_get(char *buf, const struct kernel_param *kp)
{
	unsigned long sum = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		sum += READ_ONCE(per_cpu(lse_count, cpu));
	return sysfs_emit(buf, "%lu\n", sum);
}

static const struct kernel_param_ops count_ops = {
	.get = count_get,
};
module_param_cb(count, &count_ops, NULL, 0444);

/*
 * Validate even a failed compare with a store of the observed value.
 * CAS requires write permission and a lone LDAXP can return a torn pair.
 * On exclusive failure return a positive status and retry from EL0.
 */
#define DEFINE_EXCHANGE(bits, suffix, width)				\
static int exchange##bits(void __user *p, u64 expect, u64 new, u64 *old) \
{									\
	u64 val, data;							\
	int ret;							\
									\
	asm volatile(							\
	"1:	ldaxr" suffix " %" width "[val], %[mem]\n"		\
	"	cmp	%[val], %[expect]\n"				\
	"	csel	%[data], %[new], %[val], eq\n"			\
	"2:	stlxr" suffix " %w[ret], %" width "[data], %[mem]\n"	\
	"3:\n"								\
	_ASM_EXTABLE_UACCESS_ERR(1b, 3b, %w[ret])			\
	_ASM_EXTABLE_UACCESS_ERR(2b, 3b, %w[ret])			\
	: [ret] "=&r" (ret), [val] "=&r" (val), [data] "=&r" (data),	\
	  [mem] "+Q" (*(u##bits __user *)p)				\
	: [expect] "r" (expect), [new] "r" (new)				\
	: "cc", "memory");						\
	*old = val;							\
	return ret;							\
}

DEFINE_EXCHANGE(8, "b", "w")
DEFINE_EXCHANGE(16, "h", "w")
DEFINE_EXCHANGE(32, "", "w")
DEFINE_EXCHANGE(64, "", "x")

static int exchange_pair(void __user *p, u64 expect, u64 expect_hi,
			 u64 new, u64 new_hi, u64 *old, u64 *old_hi)
{
	u64 lo, hi, a, b;
	int ret;

	asm volatile(
	"1:	ldaxp	%[lo], %[hi], %[mem]\n"
	"	cmp	%[lo], %[expect]\n"
	"	ccmp	%[hi], %[expect_hi], #0, eq\n"
	"	csel	%[a], %[new], %[lo], eq\n"
	"	csel	%[b], %[new_hi], %[hi], eq\n"
	"2:	stlxp	%w[ret], %[a], %[b], %[mem]\n"
	"3:\n"
	_ASM_EXTABLE_UACCESS_ERR(1b, 3b, %w[ret])
	_ASM_EXTABLE_UACCESS_ERR(2b, 3b, %w[ret])
	: [ret] "=&r" (ret), [lo] "=&r" (lo), [hi] "=&r" (hi),
	  [a] "=&r" (a), [b] "=&r" (b), [mem] "+Q" (*(u128 __user *)p)
	: [expect] "r" (expect), [expect_hi] "r" (expect_hi),
	  [new] "r" (new), [new_hi] "r" (new_hi)
	: "cc", "memory");
	*old = lo;
	*old_hi = hi;
	return ret;
}

static int load_acquire(void __user *p, int bytes, u64 *val)
{
	int ret;

	switch (bytes) {
	case 1:
		ret = get_user(*val, (u8 __user *)p);
		break;
	case 2:
		ret = get_user(*val, (u16 __user *)p);
		break;
	case 4:
		ret = get_user(*val, (u32 __user *)p);
		break;
	default:
		ret = get_user(*val, (u64 __user *)p);
	}
	/* Complete the aligned load before subsequent EL0 memory accesses. */
	smp_mb();
	return ret;
}

static u64 result(unsigned int op, u64 old, u64 v, int bytes)
{
	int sign = bytes * 8 - 1;

	switch (op) {
	case 0: return old + v;
	case 1: return old & ~v;
	case 2: return old ^ v;
	case 3: return old | v;
	case 4: return max(sign_extend64(old, sign), sign_extend64(v, sign));
	case 5: return min(sign_extend64(old, sign), sign_extend64(v, sign));
	case 6: return max(old, v);
	case 7: return min(old, v);
	default: return v; /* SWP */
	}
}

static int exchange(void __user *p, int bytes, u64 expect, u64 new, u64 *old)
{
	int ret;

	uaccess_enable_privileged();
	switch (bytes) {
	case 1:
		ret = exchange8(p, expect, new, old);
		break;
	case 2:
		ret = exchange16(p, expect, new, old);
		break;
	case 4:
		ret = exchange32(p, expect, new, old);
		break;
	default:
		ret = exchange64(p, expect, new, old);
	}
	uaccess_disable_privileged();
	return ret;
}

bool try_emulate_lse(struct pt_regs *regs, u32 insn)
{
	unsigned int rs = (insn >> 16) & 31, rn = (insn >> 5) & 31, rt = insn & 31;
	unsigned int op = (insn >> 12) & 15;
	unsigned long addr = rn == 31 ? regs->sp : regs->regs[rn];
	bool ldapr = (insn & 0x3ffffc00) == 0x38bfc000;
	bool cas = (insn & 0x3fa07c00) == 0x08a07c00;
	bool pair = (insn & 0xbfa07c00) == 0x08207c00;
	int bytes = 1 << (insn >> 30);
	void __user *p = (void __user *)untagged_addr(addr);
	u64 s = pt_regs_read_reg(regs, rs), t = pt_regs_read_reg(regs, rt);
	u64 old, hi, mask, guess;
	int code, ret;

	if (system_supports_mte())
		return false;
	if (ldapr) {
		if (cpu_have_named_feature(LRCPC))
			return false;
	} else {
		if (cpu_have_named_feature(ATOMICS))
			return false;
		if (pair) {
			if ((rs | rt) & 1)
				return false;
			bytes *= 8;
		} else if (!cas && ((insn & 0x3f200c00) != 0x38200000 || op > 8)) {
			return false;
		}
	}

	if (!access_ok(p, bytes))
		goto fault;
	if (!IS_ALIGNED(addr, bytes)) {
		force_signal_inject(SIGBUS, BUS_ADRALN, addr, 0);
		return true;
	}
	p = uaccess_mask_ptr(p);
	if (ldapr) {
		ret = load_acquire(p, bytes, &old);
	} else if (pair) {
		u64 sh = pt_regs_read_reg(regs, rs + 1);
		u64 th = pt_regs_read_reg(regs, rt + 1);

		if (bytes == 16) {
			uaccess_enable_privileged();
			ret = exchange_pair(p, s, sh, t, th, &old, &hi);
			uaccess_disable_privileged();
		} else {
			ret = exchange(p, 8, (u32)s | (sh << 32),
				       (u32)t | (th << 32), &old);
			hi = old >> 32;
			old = (u32)old;
		}
	} else {
		mask = GENMASK_ULL(bytes * 8 - 1, 0);
		s &= mask;
		if (cas) {
			ret = exchange(p, bytes, s, t, &old);
		} else {
			if (load_acquire(p, bytes, &guess))
				goto fault;
			ret = exchange(p, bytes, guess, result(op, guess, s, bytes), &old);
			if (!ret && old != guess)
				return true;
		}
	}
	if (ret < 0)
		goto fault;
	if (ret)
		return true;

	pt_regs_write_reg(regs, cas || pair ? rs : rt, old);
	if (pair)
		pt_regs_write_reg(regs, rs + 1, hi);
	this_cpu_inc(lse_count);
	arm64_skip_faulting_instruction(regs, AARCH64_INSN_SIZE);
	return true;

fault:
	mmap_read_lock(current->mm);
	code = vma_lookup(current->mm, untagged_addr(addr)) ? SEGV_ACCERR : SEGV_MAPERR;
	mmap_read_unlock(current->mm);
	force_signal_inject(SIGSEGV, code, addr, 0);
	return true;
}
