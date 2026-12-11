// SPDX-License-Identifier: GPL-2.0-only
/*
 * Foreign kernel interface: native x86_64 (ring 0) backend.
 *
 * Experimental x86_64 sibling of fki_arm64.c. It implements the same FKI v5 surface so that fki.ko builds and links on
 * x86_64 Linux, with the pieces that have no x86 analogue (PAC keys, the TTBR1 high window, the EL0-host primitives)
 * reduced to no-ops or -EOPNOTSUPP. The hosted-XNU side of the port is not here: xnu.ko's world switch is arm64
 * assembly and XNU's LINUX64 machine layer is arm64-only, so this backend alone does not boot a foreign kernel. What
 * it does give is the whole host interface running, so an x86_64 LINUX64 machine layer has a real FKI to call.
 *
 * Differences from arm64 that this file encodes:
 * - No pointer authentication: fki_enter()/fki_leave() only mask interrupts and preemption; the PAC key arguments are
 *   ignored (saved keys are zeroed). fki_caps() advertises no PAC, no execute-only mappings.
 * - No TTBR0/TTBR1 split: x86_64 has a single page-table root, so a hosted kernel shares the whole address space. The
 *   top foreign window (fki_window_l1/fki_window_set) is the PUD page under the top-level entry of the unused range at
 *   0xffffff8000000000, where a kernel linked at its x86_64 address finds room.
 * - No generic timer: the counter is the TSC (frequency from tsc_khz), falling back to ktime if TSC data is missing.
 * - FP/SIMD: Linux's kernel FPU section (kernel_fpu_begin/end) stands in for kernel_neon_begin/end, so Linux's
 *   lazy FPU state is saved out of the way before the foreign kernel uses the registers directly.
 * - Faults: the arm64 backend hooks __do_kernel_fault through a kprobe and fakes its return. The x86_64 equivalents
 *   (exc_page_fault, do_kern_addr_fault, do_user_addr_fault, vmalloc_fault, spurious_kernel_fault) are
 *   NOKPROBE_SYMBOL and refuse register_kprobe() with -EINVAL, but bad_area_nosemaphore(), the last stop of every
 *   kernel-space fault before kernelmode_fixup_or_oops()/oops, is probe-able and carries the fault's (regs,
 *   error_code, address). When the hosted kernel's handler takes the fault, the probe returns from
 *   bad_area_nosemaphore before it oopses by pointing ip at the kernel's return thunk: ftrace-based kprobes apply
 *   only the changed ip on the way out, not sp. die() is probed best-effort as on arm64, but it cannot resume a
 *   fault: the x86 oops path has already decided to die by the time die() runs.
 * - fki_regs_*() accessors expose the x86_64 pt_regs; fki_regs_lr() is a debug-only accessor here (x86 has no link
 *   register) and reports the stack pointer.
 */
#include "fki.h"
#include "fki_internal.h"
#include "fki_x86_user.h"
#include <linux/delay.h>
#include <linux/efi.h>
#include <linux/gfp.h>
#include <linux/ioport.h>
#include <linux/irqflags.h>
#include <linux/kprobes.h>
#include <linux/memremap.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/smp.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <asm/desc.h>
#include <asm/fpu/api.h>
#include <asm/io.h>
#include <asm/msr.h>
#include <asm/page.h>
#include <asm/pgtable.h>
#include <asm/processor-flags.h>
#include <asm/tlbflush.h>
#include <asm/ptrace.h>

/* ---- capability and CPU identity ---- */

unsigned long fki_caps(void)
{
	/* No PAC, no execute-only user mappings on x86_64. */
	return 0;
}
EXPORT_SYMBOL(fki_caps);

int fki_cpu_id(void)
{
	return raw_smp_processor_id();
}
EXPORT_SYMBOL(fki_cpu_id);

/* ---- symbol resolution (stock kernels do not export what FKI needs) ---- */

typedef int (*set_memory_fn)(unsigned long addr, int numpages);
typedef struct page *(*alloc_contig_fn)(unsigned long nr_pages, gfp_t gfp, int nid, nodemask_t *nodemask);
typedef void (*free_contig_fn)(unsigned long pfn, unsigned long nr_pages);
static alloc_contig_fn p_alloc_contig;
static free_contig_fn p_free_contig;
struct cma;
static struct cma **p_cma_area;	/* the default CMA area (cma= on the command line), if any */
static struct page *(*p_cma_alloc)(struct cma *, unsigned long, unsigned int, bool);	/* not exported on every kernel */
static bool (*p_cma_release)(struct cma *, const struct page *, unsigned long);
static set_memory_fn p_set_memory_x, p_set_memory_nx;
static unsigned long p_stext, p_end;
static int (*p_efi_mem_type)(unsigned long);	/* the firmware's memory map: is the carve-out RAM at all */
static unsigned int *p_tsc_khz;			/* TSC ticks per millisecond */
static bool fki_tsc_ok;
static const gate_desc *p_idt_table;

static int fki_resolve(void)
{
	static unsigned long (*lookup)(const char *);
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };

	if (p_set_memory_x)
		return 0;
	if (!lookup) {
		if (register_kprobe(&kp))
			return -ENOENT;
		lookup = (void *)kp.addr;
		unregister_kprobe(&kp);
	}
	p_set_memory_x = (set_memory_fn)lookup("set_memory_x");
	p_alloc_contig = (alloc_contig_fn)lookup("alloc_contig_pages_noprof");
	if (!p_alloc_contig)
		p_alloc_contig = (alloc_contig_fn)lookup("alloc_contig_pages");
	p_free_contig = (free_contig_fn)lookup("free_contig_range");
	p_cma_area = (struct cma **)lookup("dma_contiguous_default_area");
	p_cma_alloc = (void *)lookup("cma_alloc");
	p_cma_release = (void *)lookup("cma_release");
	p_set_memory_nx = (set_memory_fn)lookup("set_memory_nx");
	p_stext = lookup("_stext");
	p_end = lookup("_end");
	p_efi_mem_type = (void *)lookup("efi_mem_type");
	p_tsc_khz = (unsigned int *)lookup("tsc_khz");
	fki_tsc_ok = p_tsc_khz && *p_tsc_khz;
	p_idt_table = (const gate_desc *)lookup("idt_table");
	return p_set_memory_x && p_set_memory_nx ? 0 : -ENOENT;
}

int fki_region_alloc(unsigned long size, struct fki_region *r)
{
	unsigned long n = PAGE_ALIGN(size) >> PAGE_SHIFT;
	void *va;
	int err;

	/* vmap() memory is never executable on current kernels; vmalloc + set_memory_x is (out-of-tree form). */
	err = fki_resolve();
	if (err)
		return err;
	va = vzalloc(n << PAGE_SHIFT);
	if (!va)
		return -ENOMEM;
	err = p_set_memory_x((unsigned long)va, n);
	if (err) {
		vfree(va);
		return err;
	}
	r->va = va;
	r->pa = PFN_PHYS(page_to_pfn(vmalloc_to_page(va)));
	r->size = n << PAGE_SHIFT;
	r->handle = NULL;
	return 0;
}
EXPORT_SYMBOL(fki_region_alloc);

void fki_region_free(struct fki_region *r)
{
	p_set_memory_nx((unsigned long)r->va, r->size >> PAGE_SHIFT);
	vfree(r->va);
}
EXPORT_SYMBOL(fki_region_free);

/* ---- FP/SIMD, world entry ---- */

void fki_fpsimd_forget(void)
{
	/* save Linux's live FPU state out of the registers and release them: the foreign kernel uses the registers raw */
	if (irq_fpu_usable()) {
		kernel_fpu_begin();
		kernel_fpu_end();
	}
	/* else: inside a kernel FPU section already, nothing to forget */
}

unsigned long fki_enter(const struct fki_pac_keys *foreign, struct fki_pac_keys *saved)
{
	unsigned long flags;

	(void)foreign;		/* no PAC on x86_64 */
	fki_fpsimd_forget();
	preempt_disable();
	local_irq_save(flags);
	if (saved)
		memset(saved, 0, sizeof(*saved));
	return flags;
}
EXPORT_SYMBOL(fki_enter);

void fki_leave(unsigned long cookie, const struct fki_pac_keys *saved)
{
	(void)saved;
	local_irq_restore(cookie);
	preempt_enable();
}
EXPORT_SYMBOL(fki_leave);

int fki_pac_swap(const struct fki_pac_keys *load, struct fki_pac_keys *save)
{
	(void)load;
	if (save)
		memset(save, 0, sizeof(*save));
	return 0;
}
EXPORT_SYMBOL(fki_pac_swap);

fki_u64 fki_counter_frequency(void)
{
	if (fki_tsc_ok)
		return (fki_u64)*p_tsc_khz * 1000;
	return 1000000000ULL;	/* ktime fallback: nanoseconds */
}
EXPORT_SYMBOL(fki_counter_frequency);

fki_u64 fki_counter(void)
{
	if (fki_tsc_ok)
		return rdtsc_ordered();
	return ktime_get_ns();
}
EXPORT_SYMBOL(fki_counter);

/* ---- foreign kernel faults ---- */

static unsigned long fki_fault_lo, fki_fault_hi;
static int (*fki_fault_handler)(unsigned long far, unsigned long esr, void *regs);

/*
 * When the pre_handler takes a fault, "handled" means returning from the probed function before it oopses: point ip at
 * the kernel's return thunk, which pops the probed function's return address and goes there, exactly as its own return
 * would, with the RETHUNK build's call-depth accounting intact. A regs->ip/regs->sp fixup cannot be done in the
 * pre_handler itself: on an ftrace-based kprobe (the fentry nop at the function entry) the kprobe return path applies
 * only the changed ip, not sp.
 */
extern void __x86_return_thunk(void);

static void fki_skip_function(struct pt_regs *kregs)
{
	instruction_pointer_set(kregs, (unsigned long)__x86_return_thunk);
}

static int fki_fault_pre(struct kprobe *p, struct pt_regs *kregs)
{
	/* bad_area_nosemaphore(regs, error_code, address) in SysV order */
	struct pt_regs *regs = (struct pt_regs *)kregs->di;
	unsigned long error_code = kregs->si;
	unsigned long address = kregs->dx;
	int (*h)(unsigned long, unsigned long, void *) = READ_ONCE(fki_fault_handler);

	(void)p;
	if (!h || !regs || user_mode(regs))
		return 0;
	if ((address < fki_fault_lo || address >= fki_fault_hi) &&
	    (instruction_pointer(regs) < fki_fault_lo || instruction_pointer(regs) >= fki_fault_hi))
		return 0;
	if (h(address, error_code, regs))
		return 0;
	fki_skip_function(kregs);
	return 1;
}
NOKPROBE_SYMBOL(fki_fault_pre);

unsigned long fki_regs_pc(void *regs) { return instruction_pointer((struct pt_regs *)regs); }
EXPORT_SYMBOL(fki_regs_pc);
/* debug use only (a fault log): x86_64 has no link register, the return address is at the stack top */
unsigned long fki_regs_lr(void *regs) { return ((struct pt_regs *)regs)->sp; }
EXPORT_SYMBOL(fki_regs_lr);
unsigned long fki_regs_pstate(void *regs) { return ((struct pt_regs *)regs)->flags; }
EXPORT_SYMBOL(fki_regs_pstate);
void fki_regs_set_pc(void *regs, unsigned long pc) { instruction_pointer_set((struct pt_regs *)regs, pc); }
EXPORT_SYMBOL(fki_regs_set_pc);
/* n follows xnu's x86_thread_state64_t order: rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp, r8..r15 */
static unsigned long *fki_x86_reg(struct pt_regs *regs, unsigned int n)
{
	switch (n) {
	case 0: return &regs->ax;
	case 1: return &regs->bx;
	case 2: return &regs->cx;
	case 3: return &regs->dx;
	case 4: return &regs->di;
	case 5: return &regs->si;
	case 6: return &regs->bp;
	case 7: return &regs->sp;
	case 8: return &regs->r8;
	case 9: return &regs->r9;
	case 10: return &regs->r10;
	case 11: return &regs->r11;
	case 12: return &regs->r12;
	case 13: return &regs->r13;
	case 14: return &regs->r14;
	case 15: return &regs->r15;
	default: return NULL;
	}
}
void fki_regs_set_reg(void *regs, unsigned int n, unsigned long v)
{
	unsigned long *r = fki_x86_reg((struct pt_regs *)regs, n);

	if (r)
		*r = v;
}
EXPORT_SYMBOL(fki_regs_set_reg);
unsigned long fki_regs_reg(void *regs, unsigned int n)
{
	unsigned long *r = fki_x86_reg((struct pt_regs *)regs, n);

	return r ? *r : 0;
}
EXPORT_SYMBOL(fki_regs_reg);

static struct kprobe fki_fault_kp = { .symbol_name = "bad_area_nosemaphore", .pre_handler = fki_fault_pre };
static int fki_fault_registered;

static int fki_die_pre(struct kprobe *p, struct pt_regs *kregs)
{
	/* die(str, regs, err) */
	struct pt_regs *regs = (struct pt_regs *)kregs->si;
	unsigned long err = kregs->dx;
	int (*h)(unsigned long, unsigned long, void *) = READ_ONCE(fki_fault_handler);

	(void)p;
	if (!h || !regs || user_mode(regs))
		return 0;
	if (instruction_pointer(regs) < fki_fault_lo || instruction_pointer(regs) >= fki_fault_hi)
		return 0;
	if (h(0, err, regs))
		return 0;
	fki_skip_function(kregs);
	return 1;
}
NOKPROBE_SYMBOL(fki_die_pre);
static struct kprobe fki_die_kp = { .symbol_name = "die", .pre_handler = fki_die_pre };
static int fki_die_registered;

int fki_fault_register(unsigned long lo, unsigned long hi, int (*handler)(unsigned long far, unsigned long esr, void *regs))
{
	int err;

	if (fki_fault_registered)
		return -EBUSY;
	fki_fault_lo = lo;
	fki_fault_hi = hi;
	WRITE_ONCE(fki_fault_handler, handler);
	err = register_kprobe(&fki_fault_kp);
	if (err) {
		WRITE_ONCE(fki_fault_handler, NULL);
		if (err == -EINVAL)
			pr_warn("fki: no kernel-fault hook: bad_area_nosemaphore is not probe-able on this kernel; a hosted kernel's faults need an IDT hook or the in-tree FKI patch\n");
		return err;
	}
	fki_fault_registered = 1;
	fki_die_registered = register_kprobe(&fki_die_kp) == 0;	/* best effort */
	if (!fki_die_registered)
		pr_warn("fki: no die() probe: foreign non-abort exceptions oops\n");
	return 0;
}
EXPORT_SYMBOL(fki_fault_register);

void fki_fault_unregister(void)
{
	if (!fki_fault_registered)
		return;
	unregister_kprobe(&fki_fault_kp);
	if (fki_die_registered) {
		unregister_kprobe(&fki_die_kp);
		fki_die_registered = 0;
		memset(&fki_die_kp, 0, sizeof(fki_die_kp));
		fki_die_kp.symbol_name = "die";
		fki_die_kp.pre_handler = fki_die_pre;
	}
	WRITE_ONCE(fki_fault_handler, NULL);
	fki_fault_registered = 0;
	memset(&fki_fault_kp, 0, sizeof(fki_fault_kp));
	fki_fault_kp.symbol_name = "bad_area_nosemaphore";
	fki_fault_kp.pre_handler = fki_fault_pre;
}
EXPORT_SYMBOL(fki_fault_unregister);

fki_u64 fki_phys_peek(fki_u64 pa)
{
	if (!pfn_valid(PHYS_PFN(pa)))
		return ~0ULL;
	return READ_ONCE(*(u64 *)phys_to_virt(pa & ~7ULL));
}
EXPORT_SYMBOL(fki_phys_peek);

/* ---- contiguous memory and the (absent) top foreign window ---- */

static unsigned long carve_base, carve_mb, reserve_mb;
module_param(carve_base, ulong, 0444);
module_param(carve_mb, ulong, 0444);
module_param(reserve_mb, ulong, 0444);
static struct page *resv_pg;
static unsigned long resv_cnt;
static bool resv_used, carve_used;

static void fki_reserve(void)
{
	unsigned long cnt = ALIGN(reserve_mb << 20, SZ_2M) >> PAGE_SHIFT;

	if (carve_mb)
		pr_info("fki: %lu MiB at %#lx for the foreign kernel's DRAM (outside the host's memory)\n", carve_mb, carve_base);
	if (!reserve_mb || fki_resolve() || !p_cma_area || !*p_cma_area || !p_cma_alloc)
		return;
	resv_pg = p_cma_alloc(*p_cma_area, cnt, get_order(SZ_2M), true);
	if (resv_pg)
		resv_cnt = cnt;
	pr_info("fki: %lu MiB for the foreign kernel's DRAM %s\n", reserve_mb, resv_pg ? "reserved" : "NOT reserved (CMA)");
}

static int fki_carve_check(unsigned long base, unsigned long len)
{
	unsigned long end = base + len;

	if (end < base) {
		pr_err("fki: carve-out [%#lx, %#lx) overflows physical address space\n", base, end);
		return -EINVAL;
	}
	/* (-ENOTSUPP: there is no firmware map to ask. An address the map does not have is no memory at all.) */
	if (p_efi_mem_type && p_efi_mem_type(base) != -ENOTSUPP) {
		unsigned long a;

		for (a = base; a < end; a += SZ_2M) {
			int t = p_efi_mem_type(a);

			if (t != EFI_LOADER_CODE && t != EFI_LOADER_DATA && t != EFI_BOOT_SERVICES_CODE &&
			    t != EFI_BOOT_SERVICES_DATA && t != EFI_CONVENTIONAL_MEMORY) {
				pr_err("fki: carve-out [%#lx, %#lx) is not all RAM (EFI type %d at %#lx); refusing to map (check carve_base, carve_mb and the machine's memory size)\n",
				       base, end, t, a);
				return -EINVAL;
			}
		}
	}
	if (p_stext && p_end) {
		/* x86 keeps the kernel image physical range in e820; derive it from the symbol addresses */
		unsigned long k_start = __pa_symbol(p_stext);
		unsigned long k_end = __pa_symbol(p_end);

		if (base < k_end && k_start < end) {
			pr_err("fki: carve-out [%#lx, %#lx) overlaps Linux kernel image [%#lx, %#lx); refusing to map (boot with nokaslr or adjust carve_base)\n",
			       base, end, k_start, k_end);
			return -EBUSY;
		}
	}
	if (region_intersects(base, len, IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE) != REGION_DISJOINT) {
		pr_err("fki: carve-out [%#lx, %#lx) overlaps IORESOURCE_SYSTEM_RAM; refusing to map (check mem= and carve_base)\n",
		       base, end);
		return -EBUSY;
	}
	if (region_intersects(base, len, IORESOURCE_MEM, IORES_DESC_NONE) != REGION_DISJOINT) {
		pr_err("fki: carve-out [%#lx, %#lx) overlaps busy/reserved IORESOURCE_MEM; refusing to map (check /proc/iomem and carve_base)\n",
		       base, end);
		return -EBUSY;
	}
	return 0;
}

/* The carve-out with struct pages, kept until fki goes: a driver may still hold pages of an earlier run. */
static struct dev_pagemap carve_pgmap;
static void *carve_va;
static DEFINE_SPINLOCK(carve_lock);
static unsigned long carve_live;	/* bytes of it a foreign kernel has now */

/* The foreign kernel's page at pa, with a reference; NULL for an address outside the carve-out it has now. */
struct page *fki_foreign_page(unsigned long pa)
{
	struct page *pg = NULL;

	spin_lock(&carve_lock);
	if (!(pa & ~PAGE_MASK) && pa >= carve_base && pa - carve_base < carve_live) {
		pg = pfn_to_page(PHYS_PFN(pa));
		get_page(pg);
	}
	spin_unlock(&carve_lock);
	return pg;
}

/* Whether the host holds the foreign kernel's page at pa (a mapping, a file, a driver's pin); -EFAULT as above. */
int fki_foreign_held(unsigned long pa)
{
	int held = -EFAULT;

	spin_lock(&carve_lock);
	if (!(pa & ~PAGE_MASK) && pa >= carve_base && pa - carve_base < carve_live)
		held = page_count(pfn_to_page(PHYS_PFN(pa))) > 1;
	spin_unlock(&carve_lock);
	return held;
}

static bool fki_carve_held(void)
{
	unsigned long pfn;

	for (pfn = PHYS_PFN(carve_pgmap.range.start); pfn <= PHYS_PFN(carve_pgmap.range.end); pfn++)
		if (page_count(pfn_to_page(pfn)) > 1)
			return true;
	return false;
}

static void *fki_carve_map(void)
{
	void *va;

	if (carve_va)
		return carve_va;
	if (fki_carve_check(carve_base, carve_mb << 20))
		return NULL;
	carve_pgmap.type = MEMORY_DEVICE_GENERIC;
	carve_pgmap.range.start = carve_base;
	carve_pgmap.range.end = carve_base + ALIGN_DOWN(carve_mb << 20, SZ_2M) - 1;
	carve_pgmap.nr_range = 1;
	va = memremap_pages(&carve_pgmap, numa_node_id());
	if (IS_ERR(va)) {
		pr_warn("fki: no pages for the carve-out at %#lx (%ld)\n", carve_base, PTR_ERR(va));
		return NULL;
	}
	carve_va = va;
	return va;
}

static int
fki_contig_alloc_do(unsigned long size, fki_u64 limit, struct fki_region *r)
{
	unsigned long n = 1;
	struct page *pg;
	int err = fki_resolve();

	if (err)
		return err;
	if (carve_mb && !carve_used && ALIGN(size, SZ_2M) <= carve_mb << 20 && !(carve_base & (SZ_2M - 1)) &&
	    (!limit || (fki_u64)carve_base + ALIGN(size, SZ_2M) <= limit)) {
		unsigned long clen = ALIGN(size, SZ_2M);
		void *va;

		err = fki_carve_check(carve_base, clen);
		if (err)
			return err;
		va = fki_carve_map();
		if (va) {
			carve_used = true;
			r->va = va;
			r->size = clen;
			memset(r->va, 0, r->size);
			r->pa = carve_base;
			r->handle = (void *)4UL;	/* bit 2: the carve-out */
			spin_lock(&carve_lock);
			carve_live = min(clen, (unsigned long)range_len(&carve_pgmap.range));
			spin_unlock(&carve_lock);
			return 0;
		}
		pr_warn("fki: carve-out at %#lx not mappable\n", carve_base);
	}
	if (resv_pg && !resv_used && ALIGN(size, SZ_2M) >> PAGE_SHIFT <= resv_cnt &&
	    (!limit || (fki_u64)PFN_PHYS(page_to_pfn(resv_pg)) + ALIGN(size, SZ_2M) <= limit)) {
		resv_used = true;
		r->va = page_address(resv_pg);
		r->size = ALIGN(size, SZ_2M);
		memset(r->va, 0, r->size);
		r->pa = PFN_PHYS(page_to_pfn(resv_pg));
		r->handle = (void *)((unsigned long)resv_pg | 2);	/* bit 1: the reservation, kept when freed */
		return 0;
	}
	if (size >= (64UL << 20) && p_cma_area && *p_cma_area && p_cma_alloc && p_cma_release) {
		unsigned long cnt = ALIGN(size, SZ_2M) >> PAGE_SHIFT;
		pg = p_cma_alloc(*p_cma_area, cnt, get_order(SZ_2M), true);
		if (pg && limit && (fki_u64)PFN_PHYS(page_to_pfn(pg)) + (cnt << PAGE_SHIFT) > limit) {
			p_cma_release(*p_cma_area, pg, cnt);	/* not where it is allowed to be */
			pg = NULL;
		}
		if (pg) {
			r->va = page_address(pg);
			memset(r->va, 0, cnt << PAGE_SHIFT);
			r->pa = PFN_PHYS(page_to_pfn(pg));
			r->size = cnt << PAGE_SHIFT;
			r->handle = (void *)((unsigned long)pg | 1);
			return 0;
		}
	}
	if (!p_alloc_contig)
		return -ENOENT;
	while ((n << PAGE_SHIFT) < size)
		n <<= 1;
	pg = p_alloc_contig(n, GFP_KERNEL | __GFP_NOWARN, numa_node_id(), NULL);
	if (!pg)
		return -ENOMEM;
	if (limit && (fki_u64)PFN_PHYS(page_to_pfn(pg)) + (n << PAGE_SHIFT) > limit) {
		if (p_free_contig)
			p_free_contig(page_to_pfn(pg), n);
		return -ERANGE;
	}
	r->va = page_address(pg);
	memset(r->va, 0, n << PAGE_SHIFT);
	r->pa = PFN_PHYS(page_to_pfn(pg));
	r->size = n << PAGE_SHIFT;
	r->handle = pg;
	return 0;
}

int fki_contig_alloc(unsigned long size, struct fki_region *r)
{
	return fki_contig_alloc_do(size, 0, r);
}
EXPORT_SYMBOL(fki_contig_alloc);

int fki_contig_alloc_max(unsigned long size, fki_u64 limit, struct fki_region *r)
{
	return fki_contig_alloc_do(size, limit, r);
}
EXPORT_SYMBOL(fki_contig_alloc_max);

void fki_contig_free(struct fki_region *r)
{
	if ((unsigned long)r->handle == 4) {
		spin_lock(&carve_lock);
		carve_live = 0;
		spin_unlock(&carve_lock);
		carve_used = false;
		return;
	}
	if ((unsigned long)r->handle & 2) {
		resv_used = false;	/* back to the reservation, for the next run */
		return;
	}
	if ((unsigned long)r->handle & 1) {
		p_cma_release(*p_cma_area, (struct page *)((unsigned long)r->handle & ~1UL), r->size >> PAGE_SHIFT);
		return;
	}
	if (p_free_contig)
		p_free_contig(page_to_pfn((struct page *)r->handle), r->size >> PAGE_SHIFT);
}
EXPORT_SYMBOL(fki_contig_free);

/*
 * The top foreign window: Linux's kernel page tables leave the top of the address space (with 4-level paging, from
 * 0xffffff8000000000 to just below the kernel image: Documentation/x86/x86_64/mm.rst's unused hole) empty, and every
 * address space shares the kernel's page-table pages below the top-level entry. The window is the PUD page that entry
 * points to (the P4D's, with 5-level paging): a foreign kernel linked in that range owns the entries Linux leaves empty.
 */
int fki_window_l1(unsigned long va, unsigned long long **l1_va, fki_u64 *l1_pa)
{
	/* the page table this CPU runs on: its upper half is the kernel's, the same pages in every address space (init_mm
	 * is not exported to modules); in kernel mode, with page-table isolation too, CR3 holds the kernel's top level */
	pgd_t *pgd = (pgd_t *)__va(read_cr3_pa()) + pgd_index(va);
	p4d_t *p4d;
	pud_t *pud;

	if (pgd_none(*pgd) || pgd_bad(*pgd)) {
		pr_err("fki: no kernel page table for %#lx\n", va);
		return -ENOENT;
	}
	p4d = p4d_offset(pgd, va);
	if (p4d_none(*p4d) || p4d_leaf(*p4d)) {
		pr_err("fki: no PUD page for %#lx\n", va);
		return -ENOENT;
	}
	pud = (pud_t *)p4d_pgtable(*p4d);
	*l1_va = (unsigned long long *)pud;
	*l1_pa = __pa(pud);
	return 0;
}
EXPORT_SYMBOL(fki_window_l1);

static void fki_flush_this_cpu(void *unused)
{
	__flush_tlb_all();
}

/* The slot is an entry of the table fki_window_l1() returned. A new entry in an empty slot needs no flush on x86, a
 * removed one does, and the cost of a flush on every CPU is small next to the page-table change itself. */
void fki_window_set(unsigned long long *slot, fki_u64 desc)
{
	WRITE_ONCE(*slot, desc);
	/*
	 * From a context with interrupts off (the foreign kernel's own, calling back into its host) a cross-CPU flush would
	 * wait on CPUs that may wait on this one; the foreign kernel is then the only user of its range, on this CPU.
	 */
	if (irqs_disabled())
		__flush_tlb_all();
	else
		on_each_cpu(fki_flush_this_cpu, NULL, 1);
}
EXPORT_SYMBOL(fki_window_set);

/* ---- running Linux from the foreign world ---- */

/*
 * The foreign kernel runs on the Linux task stack (the x86 world switch, like arm64's, would keep it there), so the
 * callback runs in place; only the caller's interrupt mask has to come back.
 */
void fki_arch_linux_runs(void (*fn)(void *), void *arg)
{
	unsigned long flags;

	local_irq_save(flags);
	fn(arg);
	local_irq_restore(flags);
}

int fki_cpu_mpidr(int cpu, fki_u64 *mpidr)
{
	/* x86 has no MPIDR: report the Linux CPU number (an x86 LINUX64 layer would use APIC IDs via a new call) */
	cpu = fki_cpu_map(cpu);
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return -EINVAL;
	*mpidr = (fki_u64)cpu;
	return 0;
}
EXPORT_SYMBOL(fki_cpu_mpidr);

/* ---- FKI EL0-host primitives (unsupported on native ring-0 x86_64) ---- */

int fki_kmem_alloc(unsigned long size, unsigned long high_va, fki_u64 pa_base, struct fki_region *r) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_kmem_alloc);
int fki_kmem_alias(struct fki_region *r, unsigned long va, unsigned long size) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_kmem_alias);
void fki_kmem_free(struct fki_region *r) {}
EXPORT_SYMBOL(fki_kmem_free);
int fki_high_map(unsigned long va, fki_u64 xpa, unsigned long size, int prot) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_high_map);
void fki_high_unmap(unsigned long va, unsigned long size) {}
EXPORT_SYMBOL(fki_high_unmap);
void fki_high_flush(void) {}
EXPORT_SYMBOL(fki_high_flush);
int fki_high_txn_begin(unsigned long va, unsigned long size, void **handle_out)
{
	if (handle_out)
		*handle_out = NULL;
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(fki_high_txn_begin);
void fki_high_txn_restore(void *txn) {}
EXPORT_SYMBOL(fki_high_txn_restore);
void fki_high_txn_end(void *txn) {}
EXPORT_SYMBOL(fki_high_txn_end);
int fki_high_read_u64x2(unsigned long va, fki_u64 *out0, fki_u64 *out1)
{
	fki_u64 pair[2];

	if (!out0 || !out1 || (va & 7UL))
		return -EFAULT;
	if (copy_from_kernel_nofault(pair, (const void *)va, sizeof(pair)) != 0)
		return -EFAULT;
	*out0 = pair[0];
	*out1 = pair[1];
	return 0;
}
EXPORT_SYMBOL(fki_high_read_u64x2);
void fki_icache_flush(unsigned long va, unsigned long size)
{
	/* x86 caches are coherent: no instruction cache maintenance exists */
	(void)va;
	(void)size;
}
EXPORT_SYMBOL(fki_icache_flush);

void *fki_as_create(void) { return NULL; }
EXPORT_SYMBOL(fki_as_create);
void fki_as_destroy(void *as) {}
EXPORT_SYMBOL(fki_as_destroy);
int fki_as_map(void *as, unsigned long va, fki_u64 xpa, unsigned long size, int prot) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_as_map);
void fki_as_unmap(void *as, unsigned long va, unsigned long size) {}
EXPORT_SYMBOL(fki_as_unmap);
void fki_as_flush(void *as) {}
EXPORT_SYMBOL(fki_as_flush);

void *fki_utcb_create(void *as) { return NULL; }
EXPORT_SYMBOL(fki_utcb_create);
void fki_utcb_destroy(void *utcb) {}
EXPORT_SYMBOL(fki_utcb_destroy);
int fki_utcb_set_as(void *utcb, void *as) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_set_as);
int fki_utcb_set_pac(void *utcb, const struct fki_pac_keys *keys) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_set_pac);
int fki_utcb_run(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_run);
int fki_utcb_resume(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop) { return -ENOSYS; }
EXPORT_SYMBOL(fki_utcb_resume);
int fki_utcb_sync_regs(void *utcb, struct fki_utcb_regs *regs) { return -ENOSYS; }
EXPORT_SYMBOL(fki_utcb_sync_regs);
int fki_utcb_fpu_read(void *utcb, void *buf, unsigned long len) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_fpu_read);
int fki_utcb_fpu_write(void *utcb, const void *buf, unsigned long len) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_fpu_write);

/* ---- native Ring-0 x86_64 user execution ---- */

static gate_desc fki_user_idt[256] __aligned(PAGE_SIZE);
static bool fki_user_idt_ready;

static int fki_user_idt_init(void)
{
	unsigned int v;

	if (fki_user_idt_ready)
		return 0;
	if (!p_idt_table && fki_resolve())
		return -ENOENT;
	if (!p_idt_table)
		return -ENOENT;
	for (v = 0; v < 256; v++) {
		if (v == 2 || v == 8 || v == 18) {
			/* NMI, #DF, #MC stay on Linux's IST handlers directly */
			fki_user_idt[v] = p_idt_table[v];
		} else {
			unsigned long stub = (unsigned long)(fki_user_idt_stubs + v * 16);
			unsigned int dpl = (v == 3 || v == 4 || v == 0x80) ? 3 : 0;

			pack_gate(&fki_user_idt[v], GATE_INTERRUPT, stub, dpl, 0, __KERNEL_CS);
		}
	}
	smp_wmb();
	fki_user_idt_ready = true;
	return 0;
}

static bool fki_x86_canonical(fki_u64 addr)
{
	int shift = 64 - boot_cpu_data.x86_virt_bits;

	return (((s64)addr << shift) >> shift) == (s64)addr;
}

int fki_x86_user_pml4_sync(fki_u64 *pml4)
{
	pgd_t *k_pml4;
	int i;

	if (!pml4 || ((unsigned long)pml4 & ~PAGE_MASK))
		return -EINVAL;
	k_pml4 = (pgd_t *)__va(read_cr3_pa());
	for (i = 256; i < 512; i++)
		WRITE_ONCE(pml4[i], (fki_u64)pgd_val(k_pml4[i]));
	return 0;
}
EXPORT_SYMBOL(fki_x86_user_pml4_sync);

#define FKI_CR4_UMIP (1UL << 11)	/* CR4.UMIP, User-Mode Instruction Prevention; the headers do not ship it */

/* Written raw: Linux's cr4_pinned_bits puts a pinned bit back on native_write_cr4(). */
static inline void fki_write_cr4_raw(unsigned long v)
{
	asm volatile("movq %0, %%cr4" : : "r"(v) : "memory");
}

int fki_x86_user_run(fki_u64 cr3, struct fki_x86_user_regs *regs, struct fki_x86_user_stop *stop)
{
	struct fki_x86_tramp_ctx ctx;
	int err;

	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.rax) != TRAMP_RAX);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.rbx) != TRAMP_RBX);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.rcx) != TRAMP_RCX);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.rdx) != TRAMP_RDX);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.rdi) != TRAMP_RDI);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.rsi) != TRAMP_RSI);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.rbp) != TRAMP_RBP);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.rsp) != TRAMP_RSP);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.r8) != TRAMP_R8);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.r9) != TRAMP_R9);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.r10) != TRAMP_R10);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.r11) != TRAMP_R11);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.r12) != TRAMP_R12);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.r13) != TRAMP_R13);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.r14) != TRAMP_R14);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.r15) != TRAMP_R15);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.rip) != TRAMP_RIP);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.rflags) != TRAMP_RFLAGS);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.fs_base) != TRAMP_FS_BASE);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, regs.gs_base) != TRAMP_GS_BASE);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, user_cr3) != TRAMP_USER_CR3);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, host_cr3) != TRAMP_HOST_CR3);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, host_sp0) != TRAMP_HOST_SP0);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, host_sp2) != TRAMP_HOST_SP2);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, host_gs) != TRAMP_HOST_GS);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, host_kgs) != TRAMP_HOST_KGS);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, host_fs) != TRAMP_HOST_FS);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, host_star) != TRAMP_HOST_STAR);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, host_lstar) != TRAMP_HOST_LSTAR);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, host_sfmask) != TRAMP_HOST_SFMASK);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, user_star) != TRAMP_USER_STAR);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, user_lstar) != TRAMP_USER_LSTAR);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, user_sfmask) != TRAMP_USER_SFMASK);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, host_idt.limit) != TRAMP_HOST_IDT_LIM);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, user_idt.limit) != TRAMP_USER_IDT_LIM);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, stop_kind) != TRAMP_STOP_KIND);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, stop_trap) != TRAMP_STOP_TRAP);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, stop_err) != TRAMP_STOP_ERR);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, stop_cr2) != TRAMP_STOP_CR2);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_ctx, idt_table_va) != TRAMP_IDT_TABLE_VA);
	BUILD_BUG_ON(sizeof(struct fki_x86_tramp_ctx) != TRAMP_CTX_SIZE);
	BUILD_BUG_ON(offsetof(struct tss_struct, x86_tss.sp0) != TRAMP_TSS_SP0);
	BUILD_BUG_ON(offsetof(struct tss_struct, x86_tss.sp2) != TRAMP_TSS_SP2);
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_idt, limit) != offsetof(struct desc_ptr, size));
	BUILD_BUG_ON(offsetof(struct fki_x86_tramp_idt, base) != offsetof(struct desc_ptr, address));

	if (!irqs_disabled())
		return -EPERM;
	if (!regs || !stop || !cr3 || (cr3 & ~PAGE_MASK) || !pfn_valid(PHYS_PFN(cr3)))
		return -EINVAL;
	if (!fki_x86_canonical(regs->rip) || !fki_x86_canonical(regs->fs_base) || !fki_x86_canonical(regs->gs_base))
		return -EINVAL;

	err = fki_user_idt_init();
	if (err)
		return err;

	err = fki_x86_user_pml4_sync((fki_u64 *)phys_to_virt(cr3 & PAGE_MASK));
	if (err)
		return err;

	unsigned long host_cr4;

	memset(&ctx, 0, sizeof(ctx));
	ctx.regs = *regs;
	ctx.regs.rflags = (regs->rflags & (X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF |
					   X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_TF |
					   X86_EFLAGS_DF | X86_EFLAGS_OF | X86_EFLAGS_RF |
					   X86_EFLAGS_AC | X86_EFLAGS_ID)) |
			  X86_EFLAGS_FIXED | X86_EFLAGS_IF;
	ctx.user_cr3 = cr3 & PAGE_MASK;
	ctx.host_cr3 = __read_cr3();
	ctx.host_sp0 = this_cpu_read(cpu_tss_rw.x86_tss.sp0);
	ctx.host_sp2 = this_cpu_read(cpu_tss_rw.x86_tss.sp2);
	rdmsrl(MSR_GS_BASE, ctx.host_gs);
	rdmsrl(MSR_KERNEL_GS_BASE, ctx.host_kgs);
	rdmsrl(MSR_FS_BASE, ctx.host_fs);
	rdmsrl(MSR_STAR, ctx.host_star);
	rdmsrl(MSR_LSTAR, ctx.host_lstar);
	rdmsrl(MSR_SYSCALL_MASK, ctx.host_sfmask);
	ctx.user_star = ((u64)__USER32_CS << 48) | ((u64)__KERNEL_CS << 32);
	ctx.user_lstar = (u64)(unsigned long)fki_user_syscall;
	ctx.user_sfmask = X86_EFLAGS_TF | X86_EFLAGS_DF | X86_EFLAGS_IF |
			  X86_EFLAGS_IOPL | X86_EFLAGS_AC | X86_EFLAGS_NT;
	store_idt((struct desc_ptr *)&ctx.host_idt);
	/*
	 * Darwin's userland finds its CPU with SIDT: XNU sets each CPU's IDT limit to 0x1000 + cpu number and libsystem's
	 * _os_cpu_number() masks it with 0xfff (libdispatch indexes its continuation heap with it, so a limit of 0xfff names
	 * CPU 4095 and faults). Vectors stop at 255, so the larger limit changes nothing for the hardware.
	 */
	ctx.user_idt.limit = 0x1000 + raw_smp_processor_id();
	ctx.user_idt.base = (u64)(unsigned long)fki_user_idt;
	ctx.idt_table_va = (u64)(unsigned long)p_idt_table;

	/*
	 * macOS runs with UMIP clear, and its libSystem depends on it: malloc's __malloc_cpu_number reads the IDT base with
	 * SIDT to find the CPU, and at CPL 3 that instruction takes #GP when UMIP is set, which Linux sets. The foreign
	 * system gets the machine state its userland expects, and Linux's CR4 goes back exactly as it was -- pin, UMIP and
	 * all -- when the run stops.
	 */
	host_cr4 = native_read_cr4();
	fki_write_cr4_raw(host_cr4 & ~FKI_CR4_UMIP);

	fki_x86_user_enter_asm(&ctx);

	fki_write_cr4_raw(host_cr4);

	*regs = ctx.regs;
	stop->kind = ctx.stop_kind;
	stop->trapno = ctx.stop_trap;
	stop->error_code = ctx.stop_err;
	stop->cr2 = ctx.stop_cr2;
	return 0;
}
EXPORT_SYMBOL(fki_x86_user_run);

/* ---- arch init / exit ---- */

int fki_arch_init(void)
{
	if (fki_resolve())
		pr_warn("fki: some symbols are not resolvable; contiguous allocation may be limited\n");
	if (fki_user_idt_init())
		pr_warn("fki: idt_table is not resolvable; native user execution disabled\n");
	pr_info("fki: x86_64 backend (no PAC; counter on the %s)\n", fki_tsc_ok ? "TSC" : "kernel clock");
	fki_reserve();
	return 0;
}

void fki_arch_exit(void)
{
	if (resv_pg && !resv_used)
		p_cma_release(*p_cma_area, resv_pg, resv_cnt);
	if (carve_va) {
		unsigned int n = 0;

		while (fki_carve_held()) {	/* a driver's pin outlives the file that gave it the page */
			if (n++ % 100 == 0)
				pr_warn("fki: the host still holds pages of the carve-out; waiting for them\n");
			msleep(100);
		}
		memunmap_pages(&carve_pgmap);
	}
}
