// SPDX-License-Identifier: GPL-2.0-only
/*
 * x86_64 runtime smoke test for fki's backend: the calls a hosted kernel's loader makes before any foreign code runs.
 * Every check is one line in the kernel log, "ok" or "FAIL"; loading the module is the test, it frees what it took.
 * Not part of the module build: see run.sh and the Makefile in this directory.
 */
#include <linux/delay.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/vmalloc.h>
#include "fki.h"

static int bad;
#define CHECK(cond, fmt, ...) do {					\
	int ok_ = !!(cond);						\
	pr_info("x86probe: %s: " fmt "\n", ok_ ? "ok" : "FAIL", ##__VA_ARGS__);	\
	bad |= !ok_;							\
} while (0)

static struct fki_region reg;

static unsigned long flt_calls, flt_far, flt_error, flt_pc;

static int probe_fault(unsigned long far, unsigned long error_code, void *regs)
{
	flt_calls++;
	flt_far = far;
	flt_error = error_code;
	flt_pc = fki_regs_pc(regs);
	fki_regs_set_reg(regs, 0, 0x600d);	/* rax, the load's destination */
	fki_regs_set_pc(regs, flt_pc + 3);	/* go on after the load */
	return 0;				/* taken: the fault never reaches Linux's oops path */
}

/* The load probe_fault() resumes after; .byte keeps its encoding fixed: 48 8b 07 is mov (%rdi),%rax, three bytes. */
static noinline long x86probe_load(unsigned long addr)
{
	unsigned long v;

	asm volatile(".byte 0x48, 0x8b, 0x07" : "=a"(v) : "D"(addr) : "memory");
	return v;
}

static int __init probe_init(void)
{
	fki_u64 c0, c1, freq, sec, nsec;
	unsigned long caps;

	CHECK(fki_version() == FKI_VERSION, "version %d", fki_version());
	caps = fki_caps();
	CHECK(caps == 0, "caps %#lx (x86_64: no PAC, no execute-only)", caps);
	CHECK(fki_num_cpus() > 0, "num_cpus %d", fki_num_cpus());
	freq = fki_counter_frequency();
	CHECK(freq > 0, "counter frequency %llu Hz", freq);
	c0 = fki_counter();
	udelay(1000);
	c1 = fki_counter();
	CHECK(c1 > c0, "counter advances: %llu -> %llu", c0, c1);
	CHECK(div64_u64((c1 - c0) * 1000, freq) > 0, "about 1 ms elapsed by the counter");

	if (fki_region_alloc(PAGE_SIZE, &reg) == 0 && reg.va) {
		int ok = 1;

		CHECK(1, "region va %px pa %#llx", reg.va, reg.pa);
		*(volatile u64 *)reg.va = 0x1122334455667788ULL;
		ok = fki_phys_peek(reg.pa) == 0x1122334455667788ULL;
		CHECK(ok, "phys_peek reads back what was written");
		fki_region_free(&reg);
	} else {
		CHECK(0, "region alloc failed");
	}
	fki_realtime(&sec, &nsec);
	CHECK(sec > 1600000000ULL, "realtime %llu.%09llu", sec, nsec);
	{
		long ferr = fki_fault_register((unsigned long)x86probe_load,
					       (unsigned long)x86probe_load + 0x200, probe_fault);

		CHECK(ferr == 0, "fault hook registered on bad_area_nosemaphore: %ld", ferr);
		if (!ferr) {
			unsigned long v = x86probe_load(0xffffffff00000000UL);

			CHECK(flt_calls == 1 && flt_far == 0xffffffff00000000UL,
			      "a kernel-mode load from an unmapped kernel address: the handler ran %lu time(s), far %#lx, error %#lx, pc %#lx",
			      flt_calls, flt_far, flt_error, flt_pc);
			CHECK(v == 0x600d, "resumed after the load with the rax the handler wrote: %#lx", v);
			fki_fault_unregister();
		}
	}
	fki_icache_flush((unsigned long)probe_init, 64);
	CHECK(1, "icache flush returned");
	pr_info("x86probe: %s\n", bad ? "FAIL" : "pass");
	return 0;
}

static void __exit probe_exit(void)
{
}

module_init(probe_init);
module_exit(probe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("x86_64 runtime smoke test for fki's backend");
