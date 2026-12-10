// SPDX-License-Identifier: GPL-2.0-only
/*
 * x86_64 runtime smoke test for fki's backend: the calls a hosted kernel's loader makes before any foreign code runs,
 * plus the Ring 3 user trampoline. Every check is one line in the kernel log, "ok" or "FAIL"; loading the module is
 * the test, it frees what it took. Not part of the module build: see run.sh and the Makefile in this directory.
 */
#include <linux/delay.h>
#include <linux/gfp.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/vmalloc.h>
#include <asm/pgtable.h>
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

static void probe_user_mode(void)
{
	u64 *pml4, *pdpt, *pd, *pt;
	u8 *code;
	u64 pml4_pa;
	struct fki_x86_user_regs uregs;
	struct fki_x86_user_stop ustop;
	unsigned long cookie;
	int err;
	/* VA 0x400000 = PML4[0], PDPT[0], PD[2], PT[0]; 0x402000 = PT[2] (unmapped) */
	static const u8 stub[] = {
		/* 0x00: mov $42, %rdi; mov $0x2000004, %rax; syscall */
		0x48, 0xc7, 0xc7, 0x2a, 0x00, 0x00, 0x00,
		0x48, 0xc7, 0xc0, 0x04, 0x00, 0x00, 0x02,
		0x0f, 0x05,
		/* 0x10: mov %gs:0, %rax; mov 0x402000, %rbx */
		0x65, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00,
		0x48, 0x8b, 0x1c, 0x25, 0x00, 0x20, 0x40, 0x00,
	};

	pml4 = (u64 *)get_zeroed_page(GFP_KERNEL);
	pdpt = (u64 *)get_zeroed_page(GFP_KERNEL);
	pd = (u64 *)get_zeroed_page(GFP_KERNEL);
	pt = (u64 *)get_zeroed_page(GFP_KERNEL);
	code = (u8 *)get_zeroed_page(GFP_KERNEL);
	if (!pml4 || !pdpt || !pd || !pt || !code) {
		CHECK(0, "user_mode page allocation failed");
		goto out;
	}

	memcpy(code, stub, sizeof(stub));
	code[0x40] = 0xcc;	/* int3 */
	*(u64 *)(code + 0x100) = 0xdeadbeefcafebabeULL;

	pt[0] = __pa(code) | _PAGE_PRESENT | _PAGE_RW | _PAGE_USER;
	pd[2] = __pa(pt) | _PAGE_PRESENT | _PAGE_RW | _PAGE_USER;
	pdpt[0] = __pa(pd) | _PAGE_PRESENT | _PAGE_RW | _PAGE_USER;
	pml4[0] = __pa(pdpt) | _PAGE_PRESENT | _PAGE_RW | _PAGE_USER;
	pml4_pa = __pa(pml4);

	err = fki_x86_user_pml4_sync((fki_u64 *)pml4);
	CHECK(err == 0 && pml4[511] != 0, "user_pml4_sync populated upper half: err=%d slot511=%#llx", err, pml4[511]);

	memset(&uregs, 0, sizeof(uregs));
	uregs.rip = 0x400000;
	uregs.rsp = 0x400f00;
	uregs.rflags = 0x202;
	uregs.gs_base = 0x400100;

	cookie = fki_enter(NULL, NULL);
	err = fki_x86_user_run(pml4_pa, &uregs, &ustop);
	fki_leave(cookie, NULL);
	CHECK(err == 0 && ustop.kind == FKI_STOP_SYSCALL &&
	      uregs.rax == 0x2000004 && uregs.rdi == 42 && uregs.rip == 0x400010,
	      "user SYSCALL stop: err=%d kind=%d rax=%#llx rdi=%llu rip=%#llx",
	      err, ustop.kind, uregs.rax, uregs.rdi, uregs.rip);

	cookie = fki_enter(NULL, NULL);
	err = fki_x86_user_run(pml4_pa, &uregs, &ustop);
	fki_leave(cookie, NULL);
	CHECK(err == 0 && ustop.kind == FKI_STOP_PAGEFAULT &&
	      ustop.trapno == 14 && ustop.cr2 == 0x402000 && uregs.rax == 0xdeadbeefcafebabeULL,
	      "user GS + #PF stop: err=%d kind=%d trap=%u cr2=%#llx rax=%#llx",
	      err, ustop.kind, ustop.trapno, ustop.cr2, uregs.rax);

	uregs.rip = 0x400040;
	cookie = fki_enter(NULL, NULL);
	err = fki_x86_user_run(pml4_pa, &uregs, &ustop);
	fki_leave(cookie, NULL);
	CHECK(err == 0 && ustop.kind == FKI_STOP_EXCEPTION && ustop.trapno == 3,
	      "user #BP stop: err=%d kind=%d trap=%u rip=%#llx",
	      err, ustop.kind, ustop.trapno, uregs.rip);

out:
	free_page((unsigned long)code);
	free_page((unsigned long)pt);
	free_page((unsigned long)pd);
	free_page((unsigned long)pdpt);
	free_page((unsigned long)pml4);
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
	probe_user_mode();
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
