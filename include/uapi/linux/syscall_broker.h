/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_SYSCALL_BROKER_H
#define _UAPI_LINUX_SYSCALL_BROKER_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define SYSCALL_BROKER_MAX_SLOTS	32
#define SYSCALL_BROKER_VERSION		1

#define SYSCALL_BROKER_FREE	0
#define SYSCALL_BROKER_READY	1

/*
 * One syscall intercepted by a task. The kernel writes all fields before
 * storing SYSCALL_BROKER_READY in @state; the supervisor replies with @id
 * through SYSCALL_BROKER_IOC_REPLY.
 */
struct syscall_broker_event {
	__u64	id;
	__u64	nr;
	__u64	args[6];
	__u64	ip;
	__u64	sp;
	__u32	pid;
	__u32	tid;
	__u32	arch;
	__u32	state;
};

/*
 * Shared page mapped from the broker file descriptor. A slot is reused only
 * after the dispatched task has consumed its reply.
 */
struct syscall_broker_ring {
	__u32	version;
	__u32	nr_slots;
	__u64	evt_seq;
	__u32	reserved[2];
	struct syscall_broker_event events[];
};

struct syscall_broker_reply {
	__u64	id;
	__s64	result;
	__u32	flags;
	__u32	reserved;
};

/*
 * Reply flags: let the kernel run the intercepted syscall normally and
 * ignore @result.
 */
#define SYSCALL_BROKER_REPLY_CONTINUE	0x1

#define SYSCALL_BROKER_IOC_REPLY \
	_IOW('B', 0x01, struct syscall_broker_reply)
/*
 * Same as SYSCALL_BROKER_IOC_REPLY, then wait until another event is pending
 * or a signal arrives. Returns 0 when an event is pending, -EINTR when the
 * wait is interrupted; the reply itself has already been applied in both
 * cases. Reply errors are returned without waiting.
 */
#define SYSCALL_BROKER_IOC_REPLY_WAIT \
	_IOW('B', 0x02, struct syscall_broker_reply)

#define SYSCALL_BROKER_MAX_REGS	34

/*
 * Register snapshot of an active event, in struct pt_regs order for @arch:
 * arm64: regs[0..30] are x0..x30, regs[31] sp, regs[32] pc, regs[33] pstate.
 * x86_64: regs[0..20] are the 21 struct pt_regs fields from r15 to ss.
 * @nr is the syscall number and overrides the arch's syscall number register
 * when written through SYSCALL_BROKER_IOC_SET_REGS.
 */
struct syscall_broker_regs {
	__u64	id;
	__u32	nr_regs;
	__u32	arch;
	__s64	nr;
	__u64	regs[SYSCALL_BROKER_MAX_REGS];
};

#define SYSCALL_BROKER_IOC_GET_REGS \
	_IOWR('B', 0x03, struct syscall_broker_regs)
#define SYSCALL_BROKER_IOC_SET_REGS \
	_IOW('B', 0x04, struct syscall_broker_regs)

/*
 * Install a descriptor from the supervisor into the tracee's file table.
 * @srcfd refers to the supervisor's descriptor; @newfd_flags may only be
 * O_CLOEXEC. With SETFD the descriptor replaces @newfd in the tracee,
 * otherwise the lowest free descriptor is used. With SEND a successful
 * install also completes the event with the new descriptor as its result.
 */
struct syscall_broker_addfd {
	__u64	id;
	__u32	flags;
	__u32	srcfd;
	__u32	newfd;
	__u32	newfd_flags;
};

#define SYSCALL_BROKER_ADDFD_FLAG_SETFD	0x1
#define SYSCALL_BROKER_ADDFD_FLAG_SEND	0x2
#define SYSCALL_BROKER_IOC_ADDFD \
	_IOW('B', 0x05, struct syscall_broker_addfd)

#endif /* _UAPI_LINUX_SYSCALL_BROKER_H */
