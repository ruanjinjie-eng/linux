// SPDX-License-Identifier: GPL-2.0
/*
 * Test the arm64 native syscall entry x0 preset behaviour.
 *
 * On arm64, x0 is both the first syscall argument and the syscall return
 * value.  The argument is preserved in pt_regs::orig_x0, and since the
 * orig_x0 rework (5a87e8c7f370 + 88b839ce497c) nothing on the native
 * syscall entry path reads x0 as an argument, which allows the kernel to
 * preset x0 to -ENOSYS on syscall entry, as the generic entry code
 * expects from architecture entry paths.
 *
 * Native (AArch64) behaviour tested here:
 *
 *  - At a syscall-enter stop, x0 reads -ENOSYS; the real first argument
 *    is only visible via PTRACE_GET_SYSCALL_INFO.
 *  - A tracer which rewrites the syscall number to -1 without
 *    initialising x0 gets -ENOSYS as the return value (used to be the
 *    value the tracee passed in x0).
 *  - A tracer which sets x0 explicitly still wins over the preset.
 *  - A user-issued syscall(-1) still fails with -ENOSYS, traced or not.
 *  - PTRACE_SYSEMU entry stops also observe the -ENOSYS preset.
 *  - Tracer argument modification is still propagated to seccomp via
 *    orig_x0 (regression test for 88b839ce497c).
 *
 * Compat (AArch32) behaviour tested here (all unchanged by the preset):
 *
 *  - At a syscall-enter stop, r0 still reads the first argument.
 *  - A user-issued syscall(-1) under ptrace still gets the -ENOSYS
 *    fallback.
 *  - A tracer rewriting the number to -1 without touching r0 still
 *    leaves the tracee's argument in r0 (the historic quirk).
 *
 * The compat variant of this program is compiled for AArch32 and only
 * runs the compat block.
 */
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <asm/unistd.h>
#include <linux/elf.h>
#include <linux/filter.h>
#include <linux/ptrace.h>
#include <linux/seccomp.h>

#include "kselftest.h"

/* glibc headers may not define these for all ABIs */
#ifndef PTRACE_SYSEMU
#define PTRACE_SYSEMU 31
#endif
#ifndef PTRACE_SET_SYSCALL
#define PTRACE_SET_SYSCALL 23
#endif


/*
 * The user_pt_regs layout exposed by PTRACE_GETREGSET(NT_PRSTATUS) for
 * tracees running on an arm64 kernel, including when the tracer itself
 * is an AArch32 binary.  Declared locally so that the AArch32 build
 * does not depend on arm64 uapi headers.
 */
struct arm64_pt_regs {
	uint64_t regs[31];
	uint64_t sp;
	uint64_t pc;
	uint64_t pstate;
};

#define PIPE_RD 0
#define PIPE_WR 1

struct child_report {
	long ret;		/* libc-visible return value of the syscall */
	long err;		/* errno as seen by the child */
};

struct child_args {
	long syscall_nr;	/* -1 for syscall(-1, ...) */
	long arg0;		/* first argument to pass */
	bool use_sysemu;
	bool use_seccomp;
};

static void child_body(const struct child_args *args, int report_fd)
{
	struct child_report rep;
	long ret;

	if (args->use_seccomp) {
		/*
		 * Seccomp filter: allow write to fd 2, kill the task for
		 * write to any other fd, allow everything else.
		 */
		struct sock_filter filter[] = {
			BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
				 offsetof(struct seccomp_data, nr)),
			BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_write, 0, 4),
			BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
				 offsetof(struct seccomp_data, args[0])),
			BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 2, 0, 1),
			BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
			BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL),
			BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
		};
		struct sock_fprog prog = {
			.len = (unsigned short)ARRAY_SIZE(filter),
			.filter = filter,
		};

		if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0)
			_exit(100);
		if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) < 0)
			_exit(101);
	}

	errno = 0;
	if (args->syscall_nr == -1)
		ret = syscall(-1, args->arg0, 0, 0, 0, 0, 0);
	else
		ret = syscall(args->syscall_nr, args->arg0, "A", 1, 0, 0, 0);

	rep.ret = ret;
	rep.err = errno;
	if (write(report_fd, &rep, sizeof(rep)) != sizeof(rep))
		_exit(102);
	_exit(0);
}

static pid_t spawn_traced_child(const struct child_args *args, int *report_fd)
{
	int fds[2];
	pid_t pid;

	if (pipe(fds))
		ksft_exit_fail_perror("pipe");

	pid = fork();
	if (pid < 0)
		ksft_exit_fail_perror("fork");

	if (pid == 0) {
		close(fds[PIPE_RD]);
		if (ptrace(PTRACE_TRACEME, 0, NULL, NULL))
			_exit(103);
		if (raise(SIGSTOP))
			_exit(104);
		child_body(args, fds[PIPE_WR]);
		/* unreachable */
	}

	close(fds[PIPE_WR]);
	*report_fd = fds[PIPE_RD];
	return pid;
}

static int get_regs(pid_t pid, struct arm64_pt_regs *regs)
{
	struct iovec iov = {
		.iov_base = regs,
		.iov_len = sizeof(*regs),
	};

	return ptrace(PTRACE_GETREGSET, pid, NT_PRSTATUS, &iov);
}

static int set_regs(pid_t pid, const struct arm64_pt_regs *regs)
{
	struct iovec iov = {
		.iov_base = (void *)regs,
		.iov_len = sizeof(*regs),
	};

	return ptrace(PTRACE_SETREGSET, pid, NT_PRSTATUS, &iov);
}

static int set_syscall_nr(pid_t pid, int nr)
{
	struct iovec iov = {
		.iov_base = &nr,
		.iov_len = sizeof(nr),
	};

	return ptrace(PTRACE_SETREGSET, pid, NT_ARM_SYSTEM_CALL, &iov);
}

static void get_syscall_info(pid_t pid, struct ptrace_syscall_info *info)
{
	if (ptrace(PTRACE_GET_SYSCALL_INFO, pid, sizeof(*info), info) < 0)
		ksft_exit_fail_perror("PTRACE_GET_SYSCALL_INFO");
}

static void wait_for_stop(pid_t pid)
{
	int status;

	if (waitpid(pid, &status, 0) != pid)
		ksft_exit_fail_perror("waitpid");
	if (!WIFSTOPPED(status))
		ksft_exit_fail_msg("child %d not stopped: %#x\n", pid, status);
}

/*
 * Wait for the syscall-enter stop of the target syscall.  Also skips
 * the SIGSTOP group-stop and the syscalls of the libc machinery before
 * it (raise() issues a tgkill).
 */
static void wait_target_entry(pid_t pid, long target_nr, long resume_req,
			      struct arm64_pt_regs *regs,
			      struct ptrace_syscall_info *info)
{
	for (;;) {
		wait_for_stop(pid);
		get_syscall_info(pid, info);
		if (info->op == PTRACE_SYSCALL_INFO_ENTRY &&
		    (long)info->entry.nr == target_nr) {
			if (get_regs(pid, regs))
				ksft_exit_fail_perror("PTRACE_GETREGSET");
			return;
		}
		if (ptrace(resume_req, pid, 0, 0))
			ksft_exit_fail_perror("ptrace resume");
	}
}

/*
 * Collect the initial SIGSTOP delivery-stop and resume the child,
 * delivering the SIGSTOP so that it reaches its group-stop, which
 * wait_target_entry() then skips.
 */
static void resume_from_initial_stop(pid_t pid)
{
	int status;

	if (waitpid(pid, &status, 0) != pid)
		ksft_exit_fail_perror("waitpid");
	if (!WIFSTOPPED(status) || WSTOPSIG(status) != SIGSTOP)
		ksft_exit_fail_msg("expected initial SIGSTOP: %#x\n", status);

	/*
	 * TRACESYSGOOD is required for PTRACE_GET_SYSCALL_INFO to report
	 * the syscall stops as such (si_code SIGTRAP|0x80) instead of
	 * PTRACE_SYSCALL_INFO_NONE.
	 */
	if (ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACESYSGOOD))
		ksft_exit_fail_perror("PTRACE_SETOPTIONS");

	if (ptrace(PTRACE_SYSCALL, pid, 0, SIGSTOP))
		ksft_exit_fail_perror("PTRACE_SYSCALL");
}

static void read_child_report(int report_fd, struct child_report *rep)
{
	if (read(report_fd, rep, sizeof(*rep)) != sizeof(*rep))
		ksft_exit_fail_perror("read child report");
}

static void reap_child(pid_t pid, int report_fd)
{
	int status;

	close(report_fd);
	while (waitpid(pid, &status, 0) == pid && !WIFEXITED(status) &&
	       !WIFSIGNALED(status))
		;
}

/*
 * Drive a traced child to its first syscall-enter stop, let @entry_cb
 * rewrite registers, then resume.  Returns the x0 value observed at the
 * syscall-exit stop of the target syscall.  For SYSEMU runs there is no
 * syscall-exit stop, so -EAGAIN is returned and the child's own view of
 * the result is in @rep instead.
 */
static long run_traced_child(const struct child_args *args,
			     void (*entry_cb)(pid_t pid, void *ctx), void *ctx,
			     struct child_report *rep)
{
	pid_t pid;
	int report_fd;
	struct arm64_pt_regs regs;
	struct ptrace_syscall_info info;
	long x0 = -EAGAIN;
	bool sampled = false, exited = false;
	int status;

	pid = spawn_traced_child(args, &report_fd);

	/* initial SIGSTOP */
	resume_from_initial_stop(pid);

	/*
	 * For SYSEMU, the intermediate resumes use PTRACE_SYSEMU so that
	 * the EMU flag is set before the target syscall is entered and the
	 * syscall is skipped on resume.
	 */
	wait_target_entry(pid, args->syscall_nr,
			  args->use_sysemu ? PTRACE_SYSEMU : PTRACE_SYSCALL,
			  &regs, &info);

	if (entry_cb)
		entry_cb(pid, ctx);

	/*
	 * Always resume with PTRACE_SYSCALL: it clears the EMU flag so
	 * later syscalls of the child (the result report) run normally,
	 * while the target syscall is skipped because the EMU flag was
	 * observed at its entry.
	 */
	if (ptrace(PTRACE_SYSCALL, pid, 0, 0))
		ksft_exit_fail_perror("PTRACE_SYSCALL");

	/*
	 * The first stop below is the syscall-exit stop of the target
	 * syscall, unless the syscall was skipped (SYSEMU, number rewritten
	 * to -1) or the child was killed (seccomp).  Later stops come from
	 * the child reporting its result, which is also a syscall - do not
	 * sample those.
	 */
	while (!exited) {
		if (waitpid(pid, &status, 0) != pid)
			ksft_exit_fail_perror("waitpid");

		if (WIFEXITED(status) || WIFSIGNALED(status)) {
			exited = true;
		} else if (WIFSTOPPED(status)) {
			if (!sampled) {
				if (get_regs(pid, &regs))
					ksft_exit_fail_perror("PTRACE_GETREGSET");
				get_syscall_info(pid, &info);
				if (info.op == PTRACE_SYSCALL_INFO_EXIT)
					x0 = (long)regs.regs[0];
				sampled = true;
			}
			if (ptrace(args->use_sysemu ? PTRACE_CONT :
				   PTRACE_SYSCALL, pid, 0, 0))
				ksft_exit_fail_perror("PTRACE_SYSCALL");
		}
	}

	read_child_report(report_fd, rep);
	reap_child(pid, report_fd);
	return x0;
}

/*
 * Untraced variant: the child runs the syscall without a tracer and
 * reports the libc-visible result through the pipe.
 */
static void run_untraced_child(long syscall_nr, long arg0,
			       struct child_report *rep)
{
	int fds[2];
	pid_t pid;

	if (pipe(fds))
		ksft_exit_fail_perror("pipe");

	pid = fork();
	if (pid < 0)
		ksft_exit_fail_perror("fork");

	if (pid == 0) {
		long r;

		close(fds[PIPE_RD]);
		errno = 0;
		if (syscall_nr == -1)
			r = syscall(-1, arg0, 0, 0, 0, 0, 0);
		else
			r = syscall(syscall_nr, arg0, "A", 1, 0, 0, 0);
		rep->ret = r;
		rep->err = errno;
		if (write(fds[PIPE_WR], rep, sizeof(*rep)) != sizeof(*rep))
			_exit(105);
		_exit(0);
	}

	close(fds[PIPE_WR]);
	read_child_report(fds[PIPE_RD], rep);
	reap_child(pid, fds[PIPE_RD]);
}

static void cb_nothing(pid_t pid, void *ctx) { }

#ifdef __aarch64__
static void cb_rewrite_nr(pid_t pid, void *ctx)
{
	if (set_syscall_nr(pid, -1))
		ksft_exit_fail_perror("PTRACE_SETREGSET NT_ARM_SYSTEM_CALL");
}
#else
static void cb_rewrite_nr(pid_t pid, void *ctx)
{
	if (ptrace(PTRACE_SET_SYSCALL, pid, 0, (void *)-1L))
		ksft_exit_fail_perror("PTRACE_SET_SYSCALL");
}
#endif

struct cb_x0_ctx {
	bool set;
	long value;
};

static void cb_set_x0(pid_t pid, void *ctx)
{
	struct cb_x0_ctx *x = ctx;
	struct arm64_pt_regs regs;

	if (!x->set)
		return;

	if (get_regs(pid, &regs))
		ksft_exit_fail_perror("PTRACE_GETREGSET");
	regs.regs[0] = (uint64_t)x->value;
	if (set_regs(pid, &regs))
		ksft_exit_fail_perror("PTRACE_SETREGSET");
}

static void cb_rewrite_nr_and_x0(pid_t pid, void *ctx)
{
	cb_rewrite_nr(pid, ctx);
	cb_set_x0(pid, ctx);
}

#ifdef __aarch64__

/*
 * Native tests: x0 is preset to -ENOSYS on syscall entry.
 */

static void test_entry_x0_preset(void)
{
	struct child_args args = {
		.syscall_nr = __NR_write,
		.arg0 = 2,
	};
	struct ptrace_syscall_info info;
	struct arm64_pt_regs regs;
	struct child_report rep;
	pid_t pid;
	int report_fd;
	long x0, args0, x1, x2;

	ksft_print_msg("syscall-enter stop x0 (native)\n");

	pid = spawn_traced_child(&args, &report_fd);
	resume_from_initial_stop(pid);
	wait_target_entry(pid, args.syscall_nr, PTRACE_SYSCALL, &regs, &info);
	x0 = (long)regs.regs[0];
	x1 = (long)regs.regs[1];
	x2 = (long)regs.regs[2];
	args0 = (long)info.entry.args[0];

	if (ptrace(PTRACE_CONT, pid, 0, 0))
		ksft_exit_fail_perror("PTRACE_CONT");
	read_child_report(report_fd, &rep);
	reap_child(pid, report_fd);

	ksft_test_result(x0 == -ENOSYS && args0 == 2 && x1 != 0 && x2 == 1,
			 "entry x0 -ENOSYS, args[0] and other regs intact\n");
}

static void test_tracer_skip_with_x0(void)
{
	struct child_args args = {
		.syscall_nr = __NR_write,
		.arg0 = 2,
	};
	struct cb_x0_ctx x = { .set = true, .value = -42 };
	struct child_report rep;
	long x0;

	x0 = run_traced_child(&args, cb_rewrite_nr_and_x0, &x, &rep);
	ksft_test_result(x0 == -42,
			 "tracer skip with x0 keeps tracer value\n");
}

static void test_tracer_skip_without_x0(void)
{
	struct child_args args = {
		.syscall_nr = __NR_write,
		.arg0 = 2,
	};
	struct child_report rep;
	long x0;

	x0 = run_traced_child(&args, cb_rewrite_nr, NULL, &rep);
	ksft_test_result(x0 == -ENOSYS,
			 "tracer skip without x0 returns -ENOSYS\n");
}

static void test_user_minus1_traced(void)
{
	struct child_args args = {
		.syscall_nr = -1,
		.arg0 = 2,
	};
	struct child_report rep;
	long x0;

	x0 = run_traced_child(&args, cb_nothing, NULL, &rep);
	ksft_test_result(x0 == -ENOSYS,
			 "user syscall(-1) traced returns -ENOSYS\n");
}

static void test_user_minus1_tracer_sets_x0(void)
{
	struct child_args args = {
		.syscall_nr = -1,
		.arg0 = 2,
	};
	struct cb_x0_ctx x = { .set = true, .value = -99 };
	struct child_report rep;
	long x0;

	x0 = run_traced_child(&args, cb_set_x0, &x, &rep);
	ksft_test_result(x0 == -99,
			 "user syscall(-1) with tracer x0 keeps tracer value\n");
}

static void test_sysemu_x0(void)
{
	struct child_args args = {
		.syscall_nr = __NR_write,
		.arg0 = 2,
		.use_sysemu = true,
	};
	struct child_report rep;

	run_traced_child(&args, cb_nothing, NULL, &rep);
	/*
	 * The skipped syscall returns the raw x0 to libc, which maps it
	 * to errno.
	 */
	ksft_test_result(rep.ret == -1 && rep.err == ENOSYS,
			 "SYSEMU skipped syscall returns -ENOSYS\n");
}

static void test_normal_exit_retval(void)
{
	struct child_args args = {
		.syscall_nr = __NR_write,
		.arg0 = 2,
	};
	struct child_report rep;
	long x0;

	x0 = run_traced_child(&args, cb_nothing, NULL, &rep);
	ksft_test_result(x0 == 1 && rep.ret == 1,
			 "traced write exit retval intact\n");
}

static void test_user_minus1_untraced(void)
{
	struct child_report rep;

	run_untraced_child(-1, 2, &rep);
	ksft_test_result(rep.ret == -1 && rep.err == ENOSYS,
			 "untraced syscall(-1) returns -ENOSYS\n");
}

/*
 * Regression test for 88b839ce497c: a tracer modifying x0 at the
 * syscall-enter stop must be seen by seccomp via orig_x0.  The child is
 * killed with SIGSYS by the filter when the re-sync works (the tracer
 * changes fd 2 to 1, which the filter kills) and survives writing to
 * stderr when it does not.
 */
static void test_tracer_arg_mod_seccomp(void)
{
	struct child_args args = {
		.syscall_nr = __NR_write,
		.arg0 = 2,
		.use_seccomp = true,
	};
	struct cb_x0_ctx x = { .set = true, .value = 1 };
	pid_t pid;
	int report_fd, status;

	pid = spawn_traced_child(&args, &report_fd);
	resume_from_initial_stop(pid);
	{
		struct arm64_pt_regs regs;
		struct ptrace_syscall_info info;

		wait_target_entry(pid, args.syscall_nr, PTRACE_SYSCALL, &regs, &info);
	}
	cb_set_x0(pid, &x);
	if (ptrace(PTRACE_SYSCALL, pid, 0, 0))
		ksft_exit_fail_perror("PTRACE_SYSCALL");

	while (waitpid(pid, &status, 0) == pid) {
		if (WIFSIGNALED(status)) {
			ksft_test_result(WTERMSIG(status) == SIGSYS,
					 "seccomp sees tracer-modified x0\n");
			close(report_fd);
			return;
		}
		if (WIFEXITED(status))
			break;
		if (WIFSTOPPED(status)) {
			if (ptrace(PTRACE_SYSCALL, pid, 0, 0))
				ksft_exit_fail_perror("PTRACE_SYSCALL");
		}
	}

	/* the child survived the filter: the kill did not fire */
	ksft_test_result(false, "seccomp sees tracer-modified x0\n");
	close(report_fd);
}

int main(void)
{
	ksft_print_header();

	ksft_set_plan(9);

	test_entry_x0_preset();
	test_tracer_skip_with_x0();
	test_tracer_skip_without_x0();
	test_user_minus1_traced();
	test_user_minus1_tracer_sets_x0();
	test_sysemu_x0();
	test_normal_exit_retval();
	test_user_minus1_untraced();
	test_tracer_arg_mod_seccomp();

	ksft_finished();
}

#else /* __aarch64__ */

/*
 * Compat (AArch32) tests: no preset, the historic behaviour is kept.
 */

static void test_compat_entry_r0_is_arg(void)
{
	struct child_args args = {
		.syscall_nr = __NR_write,
		.arg0 = 2,
	};
	struct ptrace_syscall_info info;
	struct arm64_pt_regs regs;
	struct child_report rep;
	pid_t pid;
	int report_fd;
	long r0, args0;

	ksft_print_msg("syscall-enter stop r0 (compat)\n");

	pid = spawn_traced_child(&args, &report_fd);
	resume_from_initial_stop(pid);
	wait_target_entry(pid, args.syscall_nr, PTRACE_SYSCALL, &regs, &info);
	r0 = (long)(uint32_t)regs.regs[0];
	args0 = (long)info.entry.args[0];

	if (ptrace(PTRACE_CONT, pid, 0, 0))
		ksft_exit_fail_perror("PTRACE_CONT");
	read_child_report(report_fd, &rep);
	reap_child(pid, report_fd);

	ksft_test_result(r0 == 2 && args0 == 2,
			 "compat entry r0 keeps argument\n");
}

static void test_compat_user_minus1_traced(void)
{
	struct child_args args = {
		.syscall_nr = -1,
		.arg0 = 2,
	};
	struct child_report rep;
	long x0;

	x0 = run_traced_child(&args, cb_nothing, NULL, &rep);
	ksft_test_result(x0 == -ENOSYS,
			 "compat user syscall(-1) traced returns -ENOSYS\n");
}

static void test_compat_tracer_skip_without_x0(void)
{
	struct child_args args = {
		.syscall_nr = __NR_write,
		.arg0 = 2,
	};
	struct child_report rep;
	long x0;

	x0 = run_traced_child(&args, cb_rewrite_nr, NULL, &rep);
	ksft_test_result((uint32_t)x0 == 2,
			 "compat tracer skip without x0 keeps argument\n");
}

static void test_compat_normal_exit_retval(void)
{
	struct child_args args = {
		.syscall_nr = __NR_write,
		.arg0 = 2,
	};
	struct child_report rep;
	long x0;

	x0 = run_traced_child(&args, cb_nothing, NULL, &rep);
	ksft_test_result(x0 == 1 && rep.ret == 1,
			 "compat traced write exit retval intact\n");
}

int main(void)
{
	ksft_print_header();

	ksft_set_plan(4);

	test_compat_entry_r0_is_arg();
	test_compat_user_minus1_traced();
	test_compat_tracer_skip_without_x0();
	test_compat_normal_exit_retval();

	ksft_finished();
}

#endif /* __aarch64__ */
