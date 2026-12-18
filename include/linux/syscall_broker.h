/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_SYSCALL_BROKER_H
#define _LINUX_SYSCALL_BROKER_H

#include <linux/types.h>
#include <linux/compiler_types.h>

struct file;
struct pt_regs;

bool syscall_broker_is_file(struct file *file);
long syscall_broker_dispatch(struct pt_regs *regs, int fd, bool *run_syscall);

#endif /* _LINUX_SYSCALL_BROKER_H */
