# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2021 ARM Limited

CFLAGS += $(KHDR_INCLUDES) -I$(top_srcdir)/tools/include

TEST_GEN_PROGS := hwcap ptrace syscall-abi tpidr2 seccomp_ptrace_x0_bypass seccomp_ret_trace_x0_bypass syscall_x0_preset

# The compat (AArch32) variant of syscall_x0_preset checks that the
# historic compat behaviour is preserved; only build it when a compat
# toolchain is available.
CROSS_COMPILE_COMPAT ?= arm-linux-gnueabihf-
ifneq ($(shell command -v $(CROSS_COMPILE_COMPAT)gcc 2>/dev/null),)
TEST_GEN_PROGS += syscall_x0_preset_compat
endif

include ../../lib.mk

$(OUTPUT)/syscall-abi: syscall-abi.c syscall-abi-asm.S

$(OUTPUT)/syscall_x0_preset_compat: syscall_x0_preset.c
	$(CROSS_COMPILE_COMPAT)gcc $(CFLAGS) -static -o $@ $<

# Build with nolibc since TPIDR2 is intended to be actively managed by
# libc and we're trying to test the functionality that it depends on here.
$(OUTPUT)/tpidr2: tpidr2.c
	$(CC) -fno-asynchronous-unwind-tables -fno-ident -s -Os -nostdlib \
		-static -include ../../../../include/nolibc/nolibc.h \
		-I../.. -ffreestanding -Wall $^ -o $@ -lgcc
