# SPDX-License-Identifier: GPL-2.0-only
obj-m += fki.o
fki-y := fki_common.o fki_hostcall.o fki_chan.o
fki-$(CONFIG_ARM64) += fki_arm64.o
fki-$(CONFIG_X86_64) += fki_x86_64.o fki_x86_user.o
