/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef FKI_X86_USER_H
#define FKI_X86_USER_H

#define TRAMP_RAX          0
#define TRAMP_RBX          8
#define TRAMP_RCX          16
#define TRAMP_RDX          24
#define TRAMP_RDI          32
#define TRAMP_RSI          40
#define TRAMP_RBP          48
#define TRAMP_RSP          56
#define TRAMP_R8           64
#define TRAMP_R9           72
#define TRAMP_R10          80
#define TRAMP_R11          88
#define TRAMP_R12          96
#define TRAMP_R13          104
#define TRAMP_R14          112
#define TRAMP_R15          120
#define TRAMP_RIP          128
#define TRAMP_RFLAGS       136
#define TRAMP_FS_BASE      144
#define TRAMP_GS_BASE      152

#define TRAMP_USER_CR3     160
#define TRAMP_HOST_CR3     168
#define TRAMP_HOST_SP0     176
#define TRAMP_HOST_SP2     184
#define TRAMP_HOST_GS      192
#define TRAMP_HOST_KGS     200
#define TRAMP_HOST_FS      208
#define TRAMP_HOST_STAR    216
#define TRAMP_HOST_LSTAR   224
#define TRAMP_HOST_SFMASK  232
#define TRAMP_USER_STAR    240
#define TRAMP_USER_LSTAR   248
#define TRAMP_USER_SFMASK  256
#define TRAMP_HOST_IDT_LIM 264
#define TRAMP_USER_IDT_LIM 280
#define TRAMP_STOP_KIND    296
#define TRAMP_STOP_TRAP    300
#define TRAMP_STOP_ERR     304
#define TRAMP_STOP_CR2     312
#define TRAMP_IDT_TABLE_VA 320
#define TRAMP_CTX_SIZE     328

/* Offsets within struct tss_struct (x86_hw_tss) verified by BUILD_BUG_ON in fki_x86_64.c. */
#define TRAMP_TSS_SP0      4
#define TRAMP_TSS_SP2      20

#ifndef __ASSEMBLY__
#include <linux/linkage.h>
#include <linux/types.h>
#include "fki.h"

struct fki_x86_tramp_idt {
	u16 limit;
	u64 base;
	u8 pad[6];
} __packed;

struct fki_x86_tramp_ctx {
	struct fki_x86_user_regs regs;
	u64 user_cr3;
	u64 host_cr3;
	u64 host_sp0;
	u64 host_sp2;
	u64 host_gs;
	u64 host_kgs;
	u64 host_fs;
	u64 host_star;
	u64 host_lstar;
	u64 host_sfmask;
	u64 user_star;
	u64 user_lstar;
	u64 user_sfmask;
	struct fki_x86_tramp_idt host_idt;
	struct fki_x86_tramp_idt user_idt;
	int stop_kind;
	unsigned int stop_trap;
	u64 stop_err;
	u64 stop_cr2;
	u64 idt_table_va;
};

asmlinkage void fki_x86_user_enter_asm(struct fki_x86_tramp_ctx *ctx);
asmlinkage void fki_user_syscall(void);
extern char fki_user_idt_stubs[];
#endif

#endif
