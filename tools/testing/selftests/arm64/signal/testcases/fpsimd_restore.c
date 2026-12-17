// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that the FPSIMD registers restored by sigreturn hold the values
 * saved when the signal was delivered, not the values left by the handler.
 */

#include <signal.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include "test_signals_utils.h"
#include "testcases.h"

struct fpsimd_regs {
	uint64_t v[32][2];
} __aligned(16);

static struct fpsimd_regs saved;
static struct fpsimd_regs handler;
static struct fpsimd_regs restored;
static volatile sig_atomic_t handler_ran;
static pid_t target_pid;
static pid_t target_tid;

#define Q_CLOBBERS \
	"v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", \
	"v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", \
	"v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", \
	"v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31"

static void load_q(uint64_t (*buf)[2])
{
	asm volatile(
		"ldp q0, q1, [%0, #0]\n\t"
		"ldp q2, q3, [%0, #32]\n\t"
		"ldp q4, q5, [%0, #64]\n\t"
		"ldp q6, q7, [%0, #96]\n\t"
		"ldp q8, q9, [%0, #128]\n\t"
		"ldp q10, q11, [%0, #160]\n\t"
		"ldp q12, q13, [%0, #192]\n\t"
		"ldp q14, q15, [%0, #224]\n\t"
		"ldp q16, q17, [%0, #256]\n\t"
		"ldp q18, q19, [%0, #288]\n\t"
		"ldp q20, q21, [%0, #320]\n\t"
		"ldp q22, q23, [%0, #352]\n\t"
		"ldp q24, q25, [%0, #384]\n\t"
		"ldp q26, q27, [%0, #416]\n\t"
		"ldp q28, q29, [%0, #448]\n\t"
		"ldp q30, q31, [%0, #480]\n\t"
		: : "r"(buf) : Q_CLOBBERS, "memory");
}

static void fill_q(uint64_t (*buf)[2], uint64_t seed)
{
	int i;

	for (i = 0; i < 64; i++)
		buf[i / 2][i % 2] = seed + i;
}

static bool fpsimd_restore_init(struct tdescr *td)
{
	target_pid = getpid();
	target_tid = syscall(__NR_gettid);
	fill_q(saved.v, 0x1111000000000000ULL);
	fill_q(handler.v, 0xeeee000000000000ULL);
	return true;
}

static int fpsimd_restore_trigger(struct tdescr *td)
{
	register unsigned long x0 asm("x0") = target_pid;
	register unsigned long x1 asm("x1") = target_tid;
	register unsigned long x2 asm("x2") = SIGUSR1;
	register unsigned long x8 asm("x8") = __NR_tgkill;

	asm volatile(
		"ldp q0, q1, [%4, #0]\n\t"
		"ldp q2, q3, [%4, #32]\n\t"
		"ldp q4, q5, [%4, #64]\n\t"
		"ldp q6, q7, [%4, #96]\n\t"
		"ldp q8, q9, [%4, #128]\n\t"
		"ldp q10, q11, [%4, #160]\n\t"
		"ldp q12, q13, [%4, #192]\n\t"
		"ldp q14, q15, [%4, #224]\n\t"
		"ldp q16, q17, [%4, #256]\n\t"
		"ldp q18, q19, [%4, #288]\n\t"
		"ldp q20, q21, [%4, #320]\n\t"
		"ldp q22, q23, [%4, #352]\n\t"
		"ldp q24, q25, [%4, #384]\n\t"
		"ldp q26, q27, [%4, #416]\n\t"
		"ldp q28, q29, [%4, #448]\n\t"
		"ldp q30, q31, [%4, #480]\n\t"
		"svc #0\n\t"
		"stp q0, q1, [%5, #0]\n\t"
		"stp q2, q3, [%5, #32]\n\t"
		"stp q4, q5, [%5, #64]\n\t"
		"stp q6, q7, [%5, #96]\n\t"
		"stp q8, q9, [%5, #128]\n\t"
		"stp q10, q11, [%5, #160]\n\t"
		"stp q12, q13, [%5, #192]\n\t"
		"stp q14, q15, [%5, #224]\n\t"
		"stp q16, q17, [%5, #256]\n\t"
		"stp q18, q19, [%5, #288]\n\t"
		"stp q20, q21, [%5, #320]\n\t"
		"stp q22, q23, [%5, #352]\n\t"
		"stp q24, q25, [%5, #384]\n\t"
		"stp q26, q27, [%5, #416]\n\t"
		"stp q28, q29, [%5, #448]\n\t"
		"stp q30, q31, [%5, #480]\n\t"
		: "+r"(x0)
		: "r"(x1), "r"(x2), "r"(x8),
		  "r"(saved.v), "r"(restored.v)
		: Q_CLOBBERS, "memory");

	return 0;
}

static int fpsimd_restore_run(struct tdescr *td, siginfo_t *si, ucontext_t *uc)
{
	handler_ran = 1;
	load_q(handler.v);
	return 0;
}

static void fpsimd_restore_check(struct tdescr *td)
{
	int i;

	if (!handler_ran) {
		fprintf(stderr, "signal handler did not run\n");
		return;
	}

	for (i = 0; i < 64; i++) {
		if (restored.v[i / 2][i % 2] != saved.v[i / 2][i % 2]) {
			fprintf(stderr,
				"q%d.%d is %llx, expected %llx\n",
				i / 2, i % 2,
				(unsigned long long)restored.v[i / 2][i % 2],
				(unsigned long long)saved.v[i / 2][i % 2]);
			return;
		}
	}

	td->pass = 1;
}

struct tdescr tde = {
	.name = "FPSIMD restore",
	.descr = "Validate that FPSIMD registers are restored from the sigframe",
	.timeout = 3,
	.sig_trig = SIGUSR1,
	.init = fpsimd_restore_init,
	.trigger = fpsimd_restore_trigger,
	.run = fpsimd_restore_run,
	.check_result = fpsimd_restore_check,
};
