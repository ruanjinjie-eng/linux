// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2020 Collabora Ltd.
 */
#include <linux/elf.h>
#include <linux/entry-common.h>
#include <linux/file.h>
#include <linux/futex.h>
#include <linux/limits.h>
#include <linux/prctl.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>
#include <linux/signal.h>
#include <linux/syscall_broker.h>
#include <linux/syscall_user_dispatch.h>
#include <linux/sysctl.h>
#include <linux/uaccess.h>

#include <uapi/linux/syscall_user_dispatch.h>

#include <asm/syscall.h>

static bool syscall_user_dispatch_allowed __read_mostly = true;

static void trigger_sigsys(struct pt_regs *regs)
{
	struct kernel_siginfo info;

	clear_siginfo(&info);
	info.si_signo = SIGSYS;
	info.si_code = SYS_USER_DISPATCH;
	info.si_call_addr = (void __user *)KSTK_EIP(current);
	info.si_errno = 0;
	info.si_arch = syscall_get_arch(current);
	info.si_syscall = syscall_get_nr(current, regs);

	force_sig_info(&info);
}

/*
 * Publish an intercepted syscall into the ring page and park until the
 * supervisor writes the result. The page has a single event slot, so one
 * page serves one task with at most one event in flight. A signal that
 * arrives while waiting acknowledges the abandoned event and aborts the
 * dispatch with -EINTR.
 */
static long sud_ring_dispatch(struct pt_regs *regs,
			      struct sud_ring __user *ring)
{
	struct sud_ring_event ev = {};
	unsigned long args[6];
	__s64 result;
	u32 evt_seq, rpl_seq;
	long ret;
	int i;

	if (get_user(evt_seq, &ring->evt_seq) ||
	    get_user(rpl_seq, &ring->rpl_seq))
		return -EFAULT;

	ev.scno = syscall_get_nr(current, regs);
	syscall_get_arguments(current, regs, args);
	for (i = 0; i < 6; i++)
		ev.args[i] = args[i];
	ev.ip = instruction_pointer(regs);

	if (copy_to_user(&ring->event, &ev, sizeof(ev)))
		return -EFAULT;

	/* Publish: event is visible before evt_seq is bumped. */
	smp_wmb();
	if (put_user(evt_seq + 1, &ring->evt_seq))
		return -EFAULT;
	futex_kernel_wake(&ring->evt_seq, 1);

	for (;;) {
		ret = futex_kernel_wait(&ring->rpl_seq, rpl_seq);
		if (ret == 0 || ret == -EWOULDBLOCK || ret == -ERESTARTSYS) {
			u32 cur;

			if (get_user(cur, &ring->rpl_seq))
				return -EFAULT;
			if (cur != rpl_seq)
				break;		/* supervisor replied */
			if (signal_pending(current)) {
				/*
				 * Acknowledge the abandoned event before the
				 * signal handler runs, so a fresh dispatch does
				 * not race with a reply that is never written.
				 */
				if (put_user(evt_seq + 1, &ring->rpl_seq))
					return -EFAULT;
				return -EINTR;
			}
			continue;		/* spurious or raced wakeup */
		}
		return ret;
	}

	/* Order the result read after the reply sequence read. */
	smp_rmb();
	if (get_user(result, &ring->event.result))
		return -EFAULT;
	return result;
}

bool syscall_user_dispatch(struct pt_regs *regs)
{
	struct syscall_user_dispatch *sd = &current->syscall_dispatch;
	char state;

	if (likely(instruction_pointer(regs) - sd->offset < sd->len))
		return false;

	if (unlikely(arch_syscall_is_vdso_sigreturn(regs)))
		return false;

	if (likely(sd->selector)) {
		if (unlikely(get_user(state, untagged_addr(sd->selector)))) {
			force_exit_sig(SIGSEGV);
			return true;
		}

		if (likely(state == SYSCALL_DISPATCH_FILTER_ALLOW))
			return false;

		if (state != SYSCALL_DISPATCH_FILTER_BLOCK) {
			force_exit_sig(SIGSYS);
			return true;
		}
	}

	sd->on_dispatch = true;
	syscall_rollback(current, regs);

	if (sd->broker) {
		bool run_syscall = false;
		long ret;

		ret = syscall_broker_dispatch(regs, sd->broker_fd, &run_syscall);
		if (run_syscall)
			return false;
		syscall_set_return_value(current, regs, 0, ret);
		return true;
	}

	if (sd->ring) {
		long ret = sud_ring_dispatch(regs, sd->ring);

		/*
		 * The syscall never ran; carry the supervisor's result (or
		 * the abort error) back to userspace in the return register.
		 * Pending signals are handled by the regular exit path.
		 */
		syscall_set_return_value(current, regs, 0, ret);
		return true;
	}

	trigger_sigsys(regs);

	return true;
}

static int task_set_syscall_user_dispatch(struct task_struct *task, unsigned long mode,
					  unsigned long offset, unsigned long len,
					  char __user *selector)
{
	struct sud_ring __user *ring = NULL;
	int broker_fd = -1;
	bool broker = false;

	switch (mode) {
	case PR_SYS_DISPATCH_OFF:
		if (offset || len || selector)
			return -EINVAL;
		break;
	case PR_SYS_DISPATCH_EXCLUSIVE_ON:
	case PR_SYS_DISPATCH_RING:
	case PR_SYS_DISPATCH_BROKER:
		/*
		 * Validate the direct dispatcher region just for basic
		 * sanity against overflow and a 0-sized dispatcher
		 * region.  If the user is able to submit a syscall from
		 * an address, that address is obviously valid.
		 */
		if (offset && offset + len <= offset)
			return -EINVAL;
		break;
	case PR_SYS_DISPATCH_INCLUSIVE_ON:
		if (len == 0 || offset + len <= offset)
			return -EINVAL;
		/*
		 * Invert the range, the check in syscall_user_dispatch()
		 * supports wrap-around.
		 */
		offset = offset + len;
		len = -len;
		break;
	default:
		return -EINVAL;
	}

	/* Arming can be denied at runtime via sysctl, disarming is allowed */
	if (mode != PR_SYS_DISPATCH_OFF && !syscall_user_dispatch_allowed)
		return -EPERM;

	/*
	 * access_ok() will clear memory tags for tagged addresses
	 * if current has memory tagging enabled.
	 *
	 * To enable a tracer to set a tracees selector the
	 * selector address must be untagged for access_ok(),
	 * otherwise an untagged tracer will always fail to set a
	 * tagged tracees selector.
	 */
	if (mode != PR_SYS_DISPATCH_OFF && mode != PR_SYS_DISPATCH_BROKER &&
	    selector && !access_ok(untagged_addr(selector), sizeof(*selector)))
		return -EFAULT;

	if (mode == PR_SYS_DISPATCH_RING) {
		u32 seq;

		/* Without FUTEX the dispatch cannot wake or park. */
		if (!IS_ENABLED(CONFIG_FUTEX))
			return -EINVAL;
		ring = (struct sud_ring __user *)selector;
		if (!access_ok(untagged_addr(ring), sizeof(*ring)))
			return -EFAULT;
		/* The ring page must stay mapped and writable. */
		if (get_user(seq, &ring->evt_seq) ||
		    put_user(seq, &ring->evt_seq))
			return -EFAULT;
	} else if (mode == PR_SYS_DISPATCH_BROKER) {
		struct file *file;
		long fd = (long)(unsigned long)selector;

		if (fd < 0 || fd > INT_MAX)
			return -EBADF;
		file = fget_task(task, fd);
		if (!file)
			return -EBADF;
		if (!syscall_broker_is_file(file)) {
			fput(file);
			return -EINVAL;
		}
		fput(file);
		broker_fd = fd;
		broker = true;
	}

	task->syscall_dispatch.selector =
		(mode == PR_SYS_DISPATCH_RING || mode == PR_SYS_DISPATCH_BROKER) ?
			NULL : selector;
	task->syscall_dispatch.offset = offset;
	task->syscall_dispatch.len = len;
	task->syscall_dispatch.ring = ring;
	task->syscall_dispatch.broker_fd = broker_fd;
	task->syscall_dispatch.broker = broker;
	task->syscall_dispatch.on_dispatch = false;

	if (mode != PR_SYS_DISPATCH_OFF)
		set_task_syscall_work(task, SYSCALL_USER_DISPATCH);
	else
		clear_task_syscall_work(task, SYSCALL_USER_DISPATCH);

	return 0;
}

int set_syscall_user_dispatch(unsigned long mode, unsigned long offset,
			      unsigned long len, char __user *selector)
{
	return task_set_syscall_user_dispatch(current, mode, offset, len, selector);
}

int syscall_user_dispatch_get_config(struct task_struct *task, unsigned long size,
				     void __user *data)
{
	struct syscall_user_dispatch *sd = &task->syscall_dispatch;
	struct ptrace_sud_config cfg;

	if (size != sizeof(cfg))
		return -EINVAL;

	if (test_task_syscall_work(task, SYSCALL_USER_DISPATCH))
		cfg.mode = sd->broker ? PR_SYS_DISPATCH_BROKER :
					PR_SYS_DISPATCH_ON;
	else
		cfg.mode = PR_SYS_DISPATCH_OFF;

	cfg.offset = sd->offset;
	cfg.len = sd->len;
	cfg.selector = sd->broker ? (__u64)sd->broker_fd :
				    (__u64)(uintptr_t)sd->selector;

	if (copy_to_user(data, &cfg, sizeof(cfg)))
		return -EFAULT;

	return 0;
}

int syscall_user_dispatch_set_config(struct task_struct *task, unsigned long size,
				     void __user *data)
{
	struct ptrace_sud_config cfg;

	if (size != sizeof(cfg))
		return -EINVAL;

	if (copy_from_user(&cfg, data, sizeof(cfg)))
		return -EFAULT;

	return task_set_syscall_user_dispatch(task, cfg.mode, cfg.offset, cfg.len,
					      (char __user *)(uintptr_t)cfg.selector);
}

#ifdef CONFIG_SYSCTL
static const struct ctl_table syscall_user_dispatch_sysctls[] = {
	{
		.procname	= "syscall_user_dispatch",
		.data		= &syscall_user_dispatch_allowed,
		.maxlen		= sizeof(syscall_user_dispatch_allowed),
		.mode		= 0644,
		.proc_handler	= proc_dobool,
	},
};

static int __init syscall_user_dispatch_sysctl_init(void)
{
	register_sysctl_init("kernel", syscall_user_dispatch_sysctls);
	return 0;
}
late_initcall(syscall_user_dispatch_sysctl_init);
#endif /* CONFIG_SYSCTL */
