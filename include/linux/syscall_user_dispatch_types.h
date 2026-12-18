/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SYSCALL_USER_DISPATCH_TYPES_H
#define _SYSCALL_USER_DISPATCH_TYPES_H

#include <linux/types.h>

#include <uapi/linux/syscall_user_dispatch.h>

#ifdef CONFIG_SYSCALL_USER_DISPATCH

struct syscall_user_dispatch {
	char __user	*selector;
	unsigned long	offset;
	unsigned long	len;
	struct sud_ring __user *ring;	/* PR_SYS_DISPATCH_RING control page */
	int		broker_fd;	/* PR_SYS_DISPATCH_BROKER file descriptor */
	bool		broker;
	bool		on_dispatch;
};

#else

struct syscall_user_dispatch {};

#endif

#endif /* _SYSCALL_USER_DISPATCH_TYPES_H */
