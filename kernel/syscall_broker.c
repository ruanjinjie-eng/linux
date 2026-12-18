// SPDX-License-Identifier: GPL-2.0
#include <linux/anon_inodes.h>
#include <linux/completion.h>
#include <linux/fcntl.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/poll.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/syscall_broker.h>
#include <linux/syscalls.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include <uapi/linux/syscall_broker.h>

#include <asm/processor.h>
#include <asm/syscall.h>

#define SYSCALL_BROKER_SPIN_NS		5000ULL

#if defined(CONFIG_ARM64)
#define SYSCALL_BROKER_ARCH_REGS	SYSCALL_BROKER_MAX_REGS
#elif defined(CONFIG_X86_64)
#define SYSCALL_BROKER_ARCH_REGS	21
#else
#define SYSCALL_BROKER_ARCH_REGS	0
#endif

struct syscall_broker_addfd_req {
	struct completion	done;
	struct file		*file;
	u32			flags;
	u32			newfd;
	u32			newfd_flags;
	s64			ret;
};

struct syscall_broker_slot {
	wait_queue_head_t		wait;
	struct syscall_broker_regs	regs;
	struct syscall_broker_addfd_req	*addfd;
	u64				id;
	s64				result;
	bool				addfd_busy;
	bool				active;
	bool				replied;
	bool				run_syscall;
	bool				regs_changed;
};

struct syscall_broker {
	struct page		*page;
	spinlock_t		lock;
	wait_queue_head_t	sup_wq;
	wait_queue_head_t	free_wq;
	unsigned int		nr_slots;
	unsigned int		nr_active;
	unsigned int		nr_pending;
	int			sup_cpu;
	int			task_cpu;
	u64			next_id;
	u64			evt_seq;
	struct syscall_broker_slot slots[];
};

static size_t broker_event_offset(unsigned int idx)
{
	return offsetof(struct syscall_broker_ring, events) +
		idx * sizeof(struct syscall_broker_event);
}

static void broker_write_event(struct syscall_broker *b, unsigned int idx,
			       const struct syscall_broker_event *ev)
{
	memcpy_to_page(b->page, broker_event_offset(idx), (const char *)ev,
		       sizeof(*ev));
}

static void broker_set_state(struct syscall_broker *b, unsigned int idx, u32 state)
{
	memcpy_to_page(b->page,
		       broker_event_offset(idx) +
			       offsetof(struct syscall_broker_event, state),
		       (const char *)&state, sizeof(state));
}

static bool broker_has_free(struct syscall_broker *b)
{
	return READ_ONCE(b->nr_active) < b->nr_slots;
}

static void broker_spin_replied(struct syscall_broker_slot *slot)
{
	u64 end = ktime_get_mono_fast_ns() + SYSCALL_BROKER_SPIN_NS;

	while (!READ_ONCE(slot->replied) && !signal_pending(current)) {
		if (ktime_get_mono_fast_ns() >= end)
			break;
		cpu_relax();
	}
}

static void broker_spin_pending(struct syscall_broker *b)
{
	u64 end = ktime_get_mono_fast_ns() + SYSCALL_BROKER_SPIN_NS;

	while (!READ_ONCE(b->nr_pending) && !signal_pending(current)) {
		if (ktime_get_mono_fast_ns() >= end)
			break;
		cpu_relax();
	}
}

static void broker_fill_event(struct syscall_broker_event *ev,
			      struct pt_regs *regs, u64 id)
{
	unsigned long args[6];
	int i;

	memset(ev, 0, sizeof(*ev));
	ev->id = id;
	ev->nr = syscall_get_nr(current, regs);
	syscall_get_arguments(current, regs, args);
	for (i = 0; i < ARRAY_SIZE(args); i++)
		ev->args[i] = args[i];
	ev->ip = instruction_pointer(regs);
	ev->sp = user_stack_pointer(regs);
	ev->pid = task_tgid_vnr(current);
	ev->tid = task_pid_vnr(current);
	ev->arch = syscall_get_arch(current);
	ev->state = SYSCALL_BROKER_FREE;
}

static void broker_save_regs(struct pt_regs *regs,
			     struct syscall_broker_regs *out, u64 id)
{
	memset(out, 0, sizeof(*out));
	out->id = id;
	out->arch = syscall_get_arch(current);
	out->nr = syscall_get_nr(current, regs);
#if defined(CONFIG_ARM64)
	if (out->arch == AUDIT_ARCH_AARCH64) {
		int i;

		for (i = 0; i < 31; i++)
			out->regs[i] = regs->regs[i];
		out->regs[31] = regs->sp;
		out->regs[32] = regs->pc;
		out->regs[33] = regs->pstate;
		out->nr_regs = SYSCALL_BROKER_ARCH_REGS;
	}
#elif defined(CONFIG_X86_64)
	if (out->arch == AUDIT_ARCH_X86_64) {
		out->regs[0] = regs->r15;
		out->regs[1] = regs->r14;
		out->regs[2] = regs->r13;
		out->regs[3] = regs->r12;
		out->regs[4] = regs->bp;
		out->regs[5] = regs->bx;
		out->regs[6] = regs->r11;
		out->regs[7] = regs->r10;
		out->regs[8] = regs->r9;
		out->regs[9] = regs->r8;
		out->regs[10] = regs->ax;
		out->regs[11] = regs->cx;
		out->regs[12] = regs->dx;
		out->regs[13] = regs->si;
		out->regs[14] = regs->di;
		out->regs[15] = regs->orig_ax;
		out->regs[16] = regs->ip;
		out->regs[17] = regs->csx;
		out->regs[18] = regs->flags;
		out->regs[19] = regs->sp;
		out->regs[20] = regs->ssx;
		out->nr_regs = SYSCALL_BROKER_ARCH_REGS;
	}
#endif
}

static int broker_apply_regs(struct pt_regs *regs,
			     const struct syscall_broker_regs *in)
{
	if (in->arch != syscall_get_arch(current) ||
	    in->nr_regs != SYSCALL_BROKER_ARCH_REGS || !in->nr_regs ||
	    (s64)(int)in->nr != in->nr)
		return -EOPNOTSUPP;

#if defined(CONFIG_ARM64)
	{
		int i;

		for (i = 0; i < 31; i++)
			regs->regs[i] = in->regs[i];
		regs->sp = in->regs[31];
		regs->pc = in->regs[32];
		regs->pstate = in->regs[33];
		regs->orig_x0 = regs->regs[0];
	}
#elif defined(CONFIG_X86_64)
	regs->r15 = in->regs[0];
	regs->r14 = in->regs[1];
	regs->r13 = in->regs[2];
	regs->r12 = in->regs[3];
	regs->bp = in->regs[4];
	regs->bx = in->regs[5];
	regs->r11 = in->regs[6];
	regs->r10 = in->regs[7];
	regs->r9 = in->regs[8];
	regs->r8 = in->regs[9];
	regs->ax = in->regs[10];
	regs->cx = in->regs[11];
	regs->dx = in->regs[12];
	regs->si = in->regs[13];
	regs->di = in->regs[14];
	regs->orig_ax = in->regs[15];
	regs->ip = in->regs[16];
	regs->csx = in->regs[17];
	regs->flags = in->regs[18];
	regs->sp = in->regs[19];
	regs->ssx = in->regs[20];
#endif
	syscall_set_nr(current, regs, (int)in->nr);
	if ((int)in->nr == -1)
		syscall_set_return_value(current, regs, -ENOSYS, 0);
	return 0;
}

long syscall_broker_dispatch(struct pt_regs *regs, int fd, bool *run_syscall)
{
	struct syscall_broker_event ev;
	struct syscall_broker_slot *slot;
	struct syscall_broker *b;
	struct file *file;
	unsigned long flags;
	unsigned int idx;
	u64 id;
	s64 result;
	struct syscall_broker_regs saved_regs;
	long ret;
	bool regs_changed;

	*run_syscall = false;
	file = fget(fd);
	if (!file)
		return -EBADF;
	if (!syscall_broker_is_file(file)) {
		fput(file);
		return -EINVAL;
	}
	b = file->private_data;

	for (;;) {
		spin_lock_irqsave(&b->lock, flags);
		for (idx = 0; idx < b->nr_slots; idx++) {
			if (!b->slots[idx].active)
				break;
		}
		if (idx < b->nr_slots) {
			slot = &b->slots[idx];
			id = ++b->next_id;
			if (!id)
				id = ++b->next_id;
			slot->active = true;
			slot->replied = false;
			slot->run_syscall = false;
			slot->regs_changed = false;
			slot->addfd = NULL;
			slot->addfd_busy = false;
			slot->id = id;
			broker_save_regs(regs, &slot->regs, id);
			WRITE_ONCE(b->task_cpu, raw_smp_processor_id());
			b->nr_active++;
			b->nr_pending++;
			b->evt_seq++;
			broker_fill_event(&ev, regs, id);
			broker_write_event(b, idx, &ev);
			memcpy_to_page(b->page,
				       offsetof(struct syscall_broker_ring, evt_seq),
				       (const char *)&b->evt_seq,
				       sizeof(b->evt_seq));
			/* Publish only after every event field is visible. */
			smp_wmb();
			broker_set_state(b, idx, SYSCALL_BROKER_READY);
			spin_unlock_irqrestore(&b->lock, flags);
			break;
		}
		spin_unlock_irqrestore(&b->lock, flags);

		if (signal_pending(current)) {
			fput(file);
			return -EINTR;
		}
		ret = wait_event_interruptible(b->free_wq,
					       broker_has_free(b) ||
						       signal_pending(current));
		if (ret) {
			fput(file);
			return -EINTR;
		}
	}

	/* Make READY visible before waking the supervisor. */
	smp_wmb();
	wake_up_interruptible(&b->sup_wq);

	/*
	 * When the supervisor last ran on another CPU, a short spin can take
	 * its reply without a wait queue round trip. When both share a CPU,
	 * spin only delays the supervisor running, so go to sleep at once.
	 */
	if (READ_ONCE(b->sup_cpu) >= 0 &&
	    READ_ONCE(b->sup_cpu) != raw_smp_processor_id())
		broker_spin_replied(slot);

	for (;;) {
		if (!READ_ONCE(slot->replied) && !READ_ONCE(slot->addfd) &&
		    !signal_pending(current))
			wait_event_interruptible(slot->wait,
						 READ_ONCE(slot->replied) ||
						 READ_ONCE(slot->addfd) ||
						 signal_pending(current));
		spin_lock_irqsave(&b->lock, flags);
		if (slot->addfd) {
			struct syscall_broker_addfd_req *addfd = slot->addfd;
			struct file *addfd_file;
			u32 addfd_flags, addfd_newfd_flags;
			int newfd;
			long addfd_ret;
			bool setfd, send;

			slot->addfd = NULL;
			slot->addfd_busy = true;
			spin_unlock_irqrestore(&b->lock, flags);

			addfd_file = addfd->file;
			addfd_flags = addfd->flags;
			addfd_newfd_flags = addfd->newfd_flags;
			newfd = addfd->newfd;
			setfd = addfd_flags & SYSCALL_BROKER_ADDFD_FLAG_SETFD;
			send = addfd_flags & SYSCALL_BROKER_ADDFD_FLAG_SEND;
			if (setfd)
				addfd_ret = receive_fd_replace(newfd, addfd_file,
							       addfd_newfd_flags);
			else
				addfd_ret = receive_fd(addfd_file, NULL,
						       addfd_newfd_flags);
			spin_lock_irqsave(&b->lock, flags);
			slot->addfd_busy = false;
			if (send && addfd_ret >= 0) {
				slot->result = addfd_ret;
				slot->run_syscall = false;
				WRITE_ONCE(slot->replied, true);
				b->nr_pending--;
				broker_set_state(b, idx, SYSCALL_BROKER_FREE);
			}
			spin_unlock_irqrestore(&b->lock, flags);
			addfd->ret = addfd_ret;
			complete(&addfd->done);
			continue;
		}
		if (!slot->replied) {
			if (!signal_pending(current)) {
				spin_unlock_irqrestore(&b->lock, flags);
				continue;
			}
			/*
			 * Drop the event so the slot can be reused. A reply that
			 * checked the slot before us already set replied under the
			 * lock and is handled by the branch above.
			 */
			slot->active = false;
			slot->regs_changed = false;
			b->nr_active--;
			b->nr_pending--;
			broker_set_state(b, idx, SYSCALL_BROKER_FREE);
			spin_unlock_irqrestore(&b->lock, flags);
			wake_up_interruptible(&b->free_wq);
			ret = -EINTR;
			break;
		}
		result = slot->result;
		*run_syscall = slot->run_syscall;
		regs_changed = slot->regs_changed;
		if (regs_changed)
			saved_regs = slot->regs;
		slot->active = false;
		slot->replied = false;
		slot->run_syscall = false;
		slot->regs_changed = false;
		b->nr_active--;
		spin_unlock_irqrestore(&b->lock, flags);
		wake_up_interruptible(&b->free_wq);
		if (regs_changed) {
			ret = broker_apply_regs(regs, &saved_regs);
			if (ret) {
				*run_syscall = false;
				result = ret;
			}
		}
		ret = result;
		break;
	}

	fput(file);
	return ret;
}

static __poll_t syscall_broker_poll(struct file *file, poll_table *wait)
{
	struct syscall_broker *b = file->private_data;

	poll_wait(file, &b->sup_wq, wait);
	if (READ_ONCE(b->nr_pending))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static long broker_do_reply(struct syscall_broker *b,
			    const struct syscall_broker_reply *rpl)
{
	struct syscall_broker_slot *slot = NULL;
	unsigned long flags;
	unsigned int idx;
	long ret = -ENOENT;

	spin_lock_irqsave(&b->lock, flags);
	for (idx = 0; idx < b->nr_slots; idx++) {
		struct syscall_broker_slot *candidate = &b->slots[idx];

		if (!candidate->active || candidate->replied ||
		    candidate->id != rpl->id)
			continue;
		if (candidate->addfd || candidate->addfd_busy) {
			ret = -EBUSY;
			break;
		}
		slot = candidate;
		slot->result = rpl->result;
		slot->run_syscall = rpl->flags & SYSCALL_BROKER_REPLY_CONTINUE;
		WRITE_ONCE(slot->replied, true);
		WRITE_ONCE(b->sup_cpu, raw_smp_processor_id());
		b->nr_pending--;
		broker_set_state(b, idx, SYSCALL_BROKER_FREE);
		ret = 0;
		break;
	}
	spin_unlock_irqrestore(&b->lock, flags);

	if (ret)
		return ret;
	wake_up_interruptible(&slot->wait);
	return 0;
}

static long broker_get_regs(struct syscall_broker *b, void __user *arg)
{
	struct syscall_broker_regs regs;
	struct syscall_broker_slot *slot;
	unsigned long flags;
	unsigned int idx;
	bool found = false;

	if (copy_from_user(&regs, arg, sizeof(regs)))
		return -EFAULT;

	spin_lock_irqsave(&b->lock, flags);
	for (idx = 0; idx < b->nr_slots; idx++) {
		slot = &b->slots[idx];
		if (slot->active && !slot->replied && slot->id == regs.id) {
			regs = slot->regs;
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&b->lock, flags);

	if (!found)
		return -ENOENT;
	if (copy_to_user(arg, &regs, sizeof(regs)))
		return -EFAULT;
	return 0;
}

static long broker_set_regs(struct syscall_broker *b, void __user *arg)
{
	struct syscall_broker_regs regs;
	struct syscall_broker_slot *slot;
	unsigned long flags;
	unsigned int idx;
	long ret = -ENOENT;

	if (copy_from_user(&regs, arg, sizeof(regs)))
		return -EFAULT;
	if ((s64)(int)regs.nr != regs.nr)
		return -EINVAL;

	spin_lock_irqsave(&b->lock, flags);
	for (idx = 0; idx < b->nr_slots; idx++) {
		slot = &b->slots[idx];
		if (!slot->active || slot->replied || slot->id != regs.id)
			continue;
		if (!slot->regs.nr_regs || regs.arch != slot->regs.arch ||
		    regs.nr_regs != slot->regs.nr_regs) {
			ret = -EOPNOTSUPP;
			break;
		}
		slot->regs.nr = regs.nr;
		memcpy(slot->regs.regs, regs.regs, sizeof(regs.regs));
		slot->regs_changed = true;
		ret = 0;
		break;
	}
	spin_unlock_irqrestore(&b->lock, flags);
	return ret;
}

static long broker_addfd(struct syscall_broker *b, void __user *arg)
{
	struct syscall_broker_addfd addfd;
	struct syscall_broker_addfd_req req;
	struct syscall_broker_slot *slot;
	unsigned long flags;
	unsigned int idx;
	long ret;

	if (copy_from_user(&addfd, arg, sizeof(addfd)))
		return -EFAULT;
	if (addfd.flags & ~(SYSCALL_BROKER_ADDFD_FLAG_SETFD |
			    SYSCALL_BROKER_ADDFD_FLAG_SEND))
		return -EINVAL;
	if (addfd.newfd_flags & ~O_CLOEXEC)
		return -EINVAL;
	if (addfd.newfd && !(addfd.flags & SYSCALL_BROKER_ADDFD_FLAG_SETFD))
		return -EINVAL;
	if (addfd.srcfd > INT_MAX)
		return -EBADF;

	memset(&req, 0, sizeof(req));
	req.file = fget_raw(addfd.srcfd);
	if (!req.file)
		return -EBADF;
	req.flags = addfd.flags;
	req.newfd = addfd.newfd;
	req.newfd_flags = addfd.newfd_flags;
	init_completion(&req.done);

	ret = -ENOENT;
	spin_lock_irqsave(&b->lock, flags);
	for (idx = 0; idx < b->nr_slots; idx++) {
		slot = &b->slots[idx];
		if (!slot->active || slot->replied || slot->id != addfd.id)
			continue;
		if (slot->addfd || slot->addfd_busy) {
			ret = -EBUSY;
			break;
		}
		slot->addfd = &req;
		spin_unlock_irqrestore(&b->lock, flags);
		wake_up_interruptible(&slot->wait);

		ret = wait_for_completion_interruptible(&req.done);
		if (ret) {
			spin_lock_irqsave(&b->lock, flags);
			if (slot->addfd == &req) {
				slot->addfd = NULL;
				spin_unlock_irqrestore(&b->lock, flags);
				ret = -EINTR;
				goto out;
			}
			spin_unlock_irqrestore(&b->lock, flags);
			/*
			 * The tracee took the request, so wait for it to finish
			 * before the stack frame goes away.
			 */
			wait_for_completion(&req.done);
		}
		ret = req.ret;
		goto out;
	}
	spin_unlock_irqrestore(&b->lock, flags);

out:
	fput(req.file);
	return ret;
}

static long syscall_broker_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	struct syscall_broker_reply rpl;
	struct syscall_broker *b = file->private_data;
	long ret;

	if (cmd == SYSCALL_BROKER_IOC_GET_REGS)
		return broker_get_regs(b, (void __user *)arg);
	if (cmd == SYSCALL_BROKER_IOC_SET_REGS)
		return broker_set_regs(b, (void __user *)arg);
	if (cmd == SYSCALL_BROKER_IOC_ADDFD)
		return broker_addfd(b, (void __user *)arg);
	if (cmd != SYSCALL_BROKER_IOC_REPLY &&
	    cmd != SYSCALL_BROKER_IOC_REPLY_WAIT)
		return -ENOTTY;
	if (copy_from_user(&rpl, (void __user *)arg, sizeof(rpl)))
		return -EFAULT;
	if ((rpl.flags & ~SYSCALL_BROKER_REPLY_CONTINUE) || rpl.reserved)
		return -EINVAL;

	ret = broker_do_reply(b, &rpl);
	if (ret || cmd == SYSCALL_BROKER_IOC_REPLY)
		return ret;

	if (READ_ONCE(b->nr_pending))
		return 0;
	if (signal_pending(current))
		return -EINTR;
	if (READ_ONCE(b->task_cpu) >= 0 &&
	    READ_ONCE(b->task_cpu) != raw_smp_processor_id()) {
		broker_spin_pending(b);
		if (READ_ONCE(b->nr_pending))
			return 0;
		if (signal_pending(current))
			return -EINTR;
	}
	wait_event_interruptible(b->sup_wq,
				 READ_ONCE(b->nr_pending) ||
					 signal_pending(current));
	return READ_ONCE(b->nr_pending) ? 0 : -EINTR;
}

static vm_fault_t syscall_broker_vmfault(struct vm_fault *vmf)
{
	struct syscall_broker *b = vmf->vma->vm_private_data;

	get_page(b->page);
	vmf->page = b->page;
	return 0;
}

static const struct vm_operations_struct syscall_broker_vm_ops = {
	.fault = syscall_broker_vmfault,
};

static int syscall_broker_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (vma->vm_pgoff || vma->vm_end - vma->vm_start != PAGE_SIZE)
		return -EINVAL;
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;

	vma->vm_ops = &syscall_broker_vm_ops;
	vma->vm_private_data = file->private_data;
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
	return 0;
}

static int syscall_broker_release(struct inode *inode, struct file *file)
{
	struct syscall_broker *b = file->private_data;

	put_page(b->page);
	kfree(b);
	return 0;
}

static const struct file_operations syscall_broker_fops = {
	.owner		= THIS_MODULE,
	.mmap		= syscall_broker_mmap,
	.poll		= syscall_broker_poll,
	.unlocked_ioctl	= syscall_broker_ioctl,
	.compat_ioctl	= syscall_broker_ioctl,
	.release	= syscall_broker_release,
	.llseek		= noop_llseek,
};

bool syscall_broker_is_file(struct file *file)
{
	return file->f_op == &syscall_broker_fops;
}

SYSCALL_DEFINE2(syscall_broker_create, unsigned int, nr_slots, unsigned int, flags)
{
	struct syscall_broker_ring hdr = {
		.version = SYSCALL_BROKER_VERSION,
	};
	struct syscall_broker *b;
	int fd, i;

	if (flags || !nr_slots || nr_slots > SYSCALL_BROKER_MAX_SLOTS ||
	    offsetof(struct syscall_broker_ring, events) +
		    nr_slots * sizeof(struct syscall_broker_event) > PAGE_SIZE)
		return -EINVAL;

	b = kzalloc(struct_size(b, slots, nr_slots), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!b->page) {
		kfree(b);
		return -ENOMEM;
	}

	spin_lock_init(&b->lock);
	init_waitqueue_head(&b->sup_wq);
	init_waitqueue_head(&b->free_wq);
	b->nr_slots = nr_slots;
	b->sup_cpu = -1;
	b->task_cpu = -1;
	hdr.nr_slots = nr_slots;
	for (i = 0; i < nr_slots; i++)
		init_waitqueue_head(&b->slots[i].wait);
	memcpy_to_page(b->page, 0, (const char *)&hdr, sizeof(hdr));

	fd = anon_inode_getfd("syscall-broker", &syscall_broker_fops, b,
			      O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		put_page(b->page);
		kfree(b);
	}
	return fd;
}
