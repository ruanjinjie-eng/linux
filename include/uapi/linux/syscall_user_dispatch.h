/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_SYSCALL_USER_DISPATCH_H
#define _UAPI_SYSCALL_USER_DISPATCH_H

/*
 * PR_SYS_DISPATCH_RING control page.
 *
 * The page is mapped shared (MAP_SHARED) by the dispatched task and its
 * supervisor. The task publishes each intercepted syscall into the single
 * event slot, bumps evt_seq and sleeps on rpl_seq. The supervisor wakes
 * on evt_seq, emulates the syscall, stores the return value in
 * event.result, bumps rpl_seq and wakes the task, which resumes with the
 * result in the syscall return register.
 *
 * The single event slot ties the page to exactly one dispatched task with
 * at most one event in flight.
 */
struct sud_ring_event {
	__u64	scno;		/* syscall number */
	__u64	args[6];	/* syscall arguments */
	__u64	ip;		/* userspace pc after the syscall instruction */
	__s64	result;		/* supervisor's return value, -errno on error */
};

struct sud_ring {
	__u32			evt_seq;	/* bumped after event is published */
	__u32			rpl_seq;	/* bumped after result is written */
	struct sud_ring_event	event;
};

#endif /* _UAPI_SYSCALL_USER_DISPATCH_H */
