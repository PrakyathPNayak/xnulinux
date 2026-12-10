// SPDX-License-Identifier: APSL-2.0
/*
 * x86_64 runtime test of world_x86_64.S: xnu_world_call's normal return, xnu_world_upcall resuming the caller (hook
 * returns 0), and the abort exit (hook returns nonzero, .Lworld_abort). The "XNU world" here is a C function in this
 * module. Each check is one line in the kernel log, "ok" or "FAIL"; loading the module is the test. Meant for a
 * throwaway virtual machine: a bug in the switch corrupts the stack of the task that loads it. See run-vm.sh.
 */
#include <linux/module.h>
#ifndef LINUX64_CPU_SLOTS
#define LINUX64_CPU_SLOTS 256	/* world_x86_64.S indexes 256 slots (LINUX64_CPU_SLOT) */
#endif
#include "../../world.h"

struct xnu_world xnu_W;
struct xnu_world *xnu_worlds[LINUX64_CPU_SLOTS];

static int bad;
static void out(const char *s)
{
	unsigned long n = 0;

	while (s[n])
		n++;
	fki_log(s, n);
}
static void hex(char *p, unsigned long v)
{
	for (int i = 15; i >= 0; i--)
		*p++ = "0123456789abcdef"[(v >> (i * 4)) & 15];
	*p = 0;
}
static void check(int ok, const char *what, unsigned long v)
{
	char b[160] = "x86world: ", h[17];
	int n = 10;

	for (const char *s = ok ? "ok: " : "FAIL: "; *s;)
		b[n++] = *s++;
	for (const char *s = what; *s && n < 120;)
		b[n++] = *s++;
	b[n++] = ' ';
	hex(h, v);
	for (const char *s = h; *s;)
		b[n++] = *s++;
	b[n] = 0;
	out(b);
	bad |= !ok;
}

static unsigned long flags(void)
{
	unsigned long f;

	asm volatile("pushfq; popq %0" : "=r"(f));
	return f;
}
#define IF_ON(f) (!!((f) & 0x200))

/* the upcall as XNU calls it: stage, a1, a2 in registers, the result in rax */
extern unsigned long xnu_world_upcall3(unsigned long, unsigned long, unsigned long) __asm__("xnu_world_upcall");

static unsigned long hook_mode;		/* what xnu_hook returns */
static unsigned long hook_stage, hook_a1, hook_a2, hook_calls;

long xnu_hook(unsigned long stage, unsigned long a1, unsigned long a2)
{
	hook_stage = stage;
	hook_a1 = a1;
	hook_a2 = a2;
	hook_calls++;
	return (long)hook_mode;
}

static unsigned long fn_arg, fn_if, fn_reached_after_upcall, fn_upcall_ret;
static int fn_upcalls;		/* whether fn calls back into Linux */

static int world_fn(void *arg)
{
	fn_arg = (unsigned long)arg;
	fn_if = flags();
	if (fn_upcalls) {
		fn_upcall_ret = xnu_world_upcall3(7, 0x11, 0x22);
		fn_reached_after_upcall = 1;
	}
	return 0;
}

/* run one world call with callee-saved registers loaded with known values, and check they come back */
static noinline long call_checked(unsigned long arg, int *regs_ok)
{
	long r;
	register unsigned long rb asm("rbx") = 0xb0b0b0b0b0b0b0b0UL;
	register unsigned long r12 asm("r12") = 0x1212121212121212UL;
	register unsigned long r13 asm("r13") = 0x1313131313131313UL;
	register unsigned long r14 asm("r14") = 0x1414141414141414UL;
	register unsigned long r15 asm("r15") = 0x1515151515151515UL;

	asm volatile("" : "+r"(rb), "+r"(r12), "+r"(r13), "+r"(r14), "+r"(r15));
	r = xnu_world_call((unsigned long)world_fn, arg);
	asm volatile("" : "+r"(rb), "+r"(r12), "+r"(r13), "+r"(r14), "+r"(r15));
	*regs_ok = rb == 0xb0b0b0b0b0b0b0b0UL && r12 == 0x1212121212121212UL && r13 == 0x1313131313131313UL &&
		   r14 == 0x1414141414141414UL && r15 == 0x1515151515151515UL;
	return r;
}

static int __init x86world_init(void)
{
	static struct xnu_world w;
	int regs_ok;
	long r;

	for (int i = 0; i < LINUX64_CPU_SLOTS; i++)
		xnu_worlds[i] = &w;

	check(IF_ON(flags()), "interrupts on before the call, flags", flags());

	/* 1: fn returns */
	fn_upcalls = 0;
	r = call_checked(0xa5a5, &regs_ok);
	check(r == 0, "xnu_world_call returns 0 when fn returns, rax", (unsigned long)r);
	check(fn_arg == 0xa5a5, "fn got its argument", fn_arg);
	check(!IF_ON(fn_if), "interrupts off inside fn, flags", fn_if);
	check(IF_ON(flags()), "interrupts back on after, flags", flags());
	check(regs_ok, "rbx, r12-r15 preserved across the call", 0);

	/* 2: upcall, hook resumes */
	fn_upcalls = 1;
	hook_mode = 0;
	hook_calls = fn_reached_after_upcall = 0;
	r = call_checked(0x5a5a, &regs_ok);
	check(r == 0, "call returns 0 after a resumed upcall, rax", (unsigned long)r);
	check(hook_calls == 1 && hook_stage == 7 && hook_a1 == 0x11 && hook_a2 == 0x22, "hook got stage, a1, a2", hook_stage);
	check(fn_reached_after_upcall && fn_upcall_ret == 0, "fn resumed after the upcall, ret", fn_upcall_ret);
	check(IF_ON(flags()) && regs_ok, "interrupts on and registers preserved", flags());

	/* 3: upcall, hook ends the run */
	hook_mode = 1;
	hook_calls = fn_reached_after_upcall = 0;
	r = call_checked(0x7777, &regs_ok);
	check(r == 1, "call returns 1 when the hook ends the run, rax", (unsigned long)r);
	check(hook_calls == 1, "hook ran once", hook_calls);
	check(!fn_reached_after_upcall, "fn did not resume after the abort", fn_reached_after_upcall);
	check(IF_ON(flags()) && regs_ok, "interrupts on and registers preserved after abort", flags());

	/* 4: the switch is reusable after an abort */
	fn_upcalls = 0;
	r = call_checked(0x1, &regs_ok);
	check(r == 0 && regs_ok, "a plain call after an abort, rax", (unsigned long)r);

	out(bad ? "x86world: FAILED" : "x86world: all ok");
	return 0;
}

static void __exit x86world_exit(void)
{
}

module_init(x86world_init);
module_exit(x86world_exit);
MODULE_LICENSE("Proprietary");
