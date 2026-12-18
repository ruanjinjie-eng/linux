// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test the seccomp user notification shared ring: setup ioctl, read-only
 * mmap, event publication, reply through the notification ioctls, ring-full
 * fallback to RECV, ADDFD completion, and BPF policy dispatch.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

#include "kselftest_harness.h"

#ifndef SYS_seccomp
#define SYS_seccomp __NR_seccomp
#endif

#ifndef BPF_STMT
#define BPF_STMT(code, k) \
	{ (unsigned short)(code), 0, 0, k }
#define BPF_JUMP(code, k, jt, jf) \
	{ (unsigned short)(code), jt, jf, k }
#endif

#ifndef SECCOMP_IOCTL_NOTIF_RECV
#define SECCOMP_IOCTL_NOTIF_RECV \
	_IOWR('!', 0, struct seccomp_notif)
#define SECCOMP_IOCTL_NOTIF_SEND \
	_IOWR('!', 1, struct seccomp_notif_resp)
#define SECCOMP_IOCTL_NOTIF_ID_VALID	_IOW('!', 2, __u64)
#define SECCOMP_IOCTL_NOTIF_ADDFD \
	_IOW('!', 3, struct seccomp_notif_addfd)
#endif

#ifndef SECCOMP_IOCTL_NOTIF_RING_SETUP
#define SECCOMP_NOTIF_RING_MAX_SLOTS	32
#define SECCOMP_NOTIF_RING_VERSION	1
#define SECCOMP_NOTIF_RING_FREE		0
#define SECCOMP_NOTIF_RING_READY	1

struct seccomp_notif_ring_event {
	uint64_t id;
	uint32_t pid;
	uint32_t state;
	struct seccomp_data data;
};

struct seccomp_notif_ring {
	uint32_t version;
	uint32_t nr_slots;
	uint32_t reserved[2];
	struct seccomp_notif_ring_event events[];
};

struct seccomp_notif_ring_setup {
	uint32_t nr_slots;
	uint32_t flags;
};

#define SECCOMP_IOCTL_NOTIF_RING_SETUP \
	_IOW('!', 5, struct seccomp_notif_ring_setup)
#endif

#ifndef SECCOMP_IOCTL_NOTIF_RING_REPLY_WAIT
#define SECCOMP_IOCTL_NOTIF_RING_REPLY_WAIT \
	_IOWR('!', 6, struct seccomp_notif_resp)
#endif

#ifndef SECCOMP_ADDFD_FLAG_SEND
#define SECCOMP_ADDFD_FLAG_SETFD	(1UL << 0)
#define SECCOMP_ADDFD_FLAG_SEND		(1UL << 1)
#endif

#if defined(__aarch64__)
#define TRACEE_ARCH	AUDIT_ARCH_AARCH64
#elif defined(__x86_64__)
#define TRACEE_ARCH	AUDIT_ARCH_X86_64
#else
#error "unsupported architecture"
#endif

static size_t ring_page_size(void)
{
	long s = sysconf(_SC_PAGESIZE);

	return s > 0 ? (size_t)s : 4096;
}

/*
 * Policy layer: getpid is handed to the supervisor, getuid is denied with
 * EPERM by the filter itself, and every other syscall is allowed.
 */
static const struct sock_filter policy_filter[] = {
	BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
		 offsetof(struct seccomp_data, arch)),
	BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, TRACEE_ARCH, 1, 0),
	BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
	BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
		 offsetof(struct seccomp_data, nr)),
	BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_getpid, 1, 0),
	BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_getuid, 1, 2),
	BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_USER_NOTIF),
	BPF_STMT(BPF_RET | BPF_K,
		 SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
	BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
};

enum trigger {
	TRIG_EXIT = 0,
	TRIG_GETPID,
	TRIG_GETUID,
	TRIG_GETPPID,
	TRIG_GETPID_READFD,
};

struct tracee_result {
	int64_t ret;
	int32_t err;
	int32_t ch;
};

struct tracee_pair {
	pid_t pid;
	int listen_fd;
	int go_wr;
	int res_rd;
};

static int install_filter(void)
{
	struct sock_fprog prog = {
		.len = sizeof(policy_filter) / sizeof(policy_filter[0]),
		.filter = (struct sock_filter *)policy_filter,
	};

	return syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
		       SECCOMP_FILTER_FLAG_NEW_LISTENER, &prog);
}

static int send_fd(int sock, int fd)
{
	struct msghdr msg = {};
	struct cmsghdr *cmsg;
	struct iovec iov;
	char control[CMSG_SPACE(sizeof(int))];
	char byte = 'f';

	iov.iov_base = &byte;
	iov.iov_len = 1;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = control;
	msg.msg_controllen = sizeof(control);

	memset(control, 0, sizeof(control));
	cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));

	return sendmsg(sock, &msg, 0);
}

static int recv_fd(int sock)
{
	struct msghdr msg = {};
	struct cmsghdr *cmsg;
	struct iovec iov;
	char control[CMSG_SPACE(sizeof(int))];
	char byte;
	int fd = -1;

	iov.iov_base = &byte;
	iov.iov_len = 1;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = control;
	msg.msg_controllen = sizeof(control);

	if (recvmsg(sock, &msg, 0) <= 0)
		return -1;
	cmsg = CMSG_FIRSTHDR(&msg);
	if (cmsg && cmsg->cmsg_level == SOL_SOCKET &&
	    cmsg->cmsg_type == SCM_RIGHTS)
		memcpy(&fd, CMSG_DATA(cmsg), sizeof(fd));
	return fd;
}

static void run_trigger(int cmd, struct tracee_result *r)
{
	long ret = 0;
	char ch = 0;

	errno = 0;
	switch (cmd) {
	case TRIG_GETPID:
		ret = syscall(__NR_getpid);
		break;
	case TRIG_GETUID:
		ret = syscall(__NR_getuid);
		break;
	case TRIG_GETPPID:
		ret = syscall(__NR_getppid);
		break;
	case TRIG_GETPID_READFD:
		ret = syscall(__NR_getpid);
		if (ret >= 0 && read((int)ret, &ch, 1) != 1)
			ch = 0;
		break;
	}
	r->ret = ret;
	r->err = errno;
	r->ch = ch;
}

/* @nr_tracees is 1 or 2; two tracees share the filter through fork(). */
static int spawn_tracees(struct tracee_pair *t, int nr_tracees)
{
	int fd_sock[2], go[2], res[2];
	pid_t pid;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd_sock) ||
	    pipe(go) || pipe(res))
		return -1;

	pid = fork();
	if (pid == 0) {
		int lfd;
		pid_t grandchild = -1;

		close(fd_sock[0]);
		close(go[1]);
		close(res[0]);

		if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
			_exit(111);
		lfd = install_filter();
		if (lfd < 0)
			_exit(112);
		if (send_fd(fd_sock[1], lfd) < 0)
			_exit(113);
		close(lfd);
		close(fd_sock[1]);

		if (nr_tracees == 2) {
			grandchild = fork();
			if (grandchild < 0)
				_exit(114);
		}

		for (;;) {
			struct tracee_result r = {};
			char cmd;

			if (read(go[0], &cmd, 1) != 1)
				break;
			if (cmd == TRIG_EXIT)
				break;
			run_trigger(cmd, &r);
			if (write(res[1], &r, sizeof(r)) != sizeof(r))
				break;
		}

		if (grandchild > 0) {
			int st;

			waitpid(grandchild, &st, 0);
		}
		_exit(0);
	}

	close(fd_sock[1]);
	close(go[0]);
	close(res[1]);

	t->pid = pid;
	t->go_wr = go[1];
	t->res_rd = res[0];
	t->listen_fd = recv_fd(fd_sock[0]);
	close(fd_sock[0]);
	return t->listen_fd < 0 ? -1 : 0;
}

static int stop_tracees(struct tracee_pair *t)
{
	int st = 0;

	if (t->pid > 0)
		waitpid(t->pid, &st, 0);
	if (t->listen_fd >= 0)
		close(t->listen_fd);
	if (t->go_wr >= 0)
		close(t->go_wr);
	if (t->res_rd >= 0)
		close(t->res_rd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int send_triggers(struct tracee_pair *t, int cmd, int count)
{
	char buf[2] = { cmd, cmd };
	int i;

	for (i = 0; i < count; i++) {
		if (write(t->go_wr, buf, 1) != 1)
			return -1;
	}
	return 0;
}

static int read_result(struct tracee_pair *t, struct tracee_result *r)
{
	size_t done = 0;

	while (done < sizeof(*r)) {
		ssize_t n = read(t->res_rd, (char *)r + done,
				 sizeof(*r) - done);
		if (n <= 0)
			return -1;
		done += n;
	}
	return 0;
}

static int setup_ring(int fd, uint32_t nr_slots)
{
	struct seccomp_notif_ring_setup setup = {
		.nr_slots = nr_slots,
		.flags = 0,
	};

	return ioctl(fd, SECCOMP_IOCTL_NOTIF_RING_SETUP, &setup);
}

static struct seccomp_notif_ring *map_ring(int fd)
{
	void *p;

	p = mmap(NULL, ring_page_size(), PROT_READ, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		return NULL;
	return p;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static struct seccomp_notif_ring_event *
ring_find_ready(struct seccomp_notif_ring *ring)
{
	unsigned int i;

	for (i = 0; i < ring->nr_slots; i++) {
		uint32_t state = __atomic_load_n(&ring->events[i].state,
						 __ATOMIC_ACQUIRE);

		if (state == SECCOMP_NOTIF_RING_READY)
			return &ring->events[i];
	}
	return NULL;
}

static unsigned int
ring_collect_ready(struct seccomp_notif_ring *ring,
		   struct seccomp_notif_ring_event *out, unsigned int max)
{
	unsigned int i, n = 0;

	for (i = 0; i < ring->nr_slots && n < max; i++) {
		uint32_t state = __atomic_load_n(&ring->events[i].state,
						 __ATOMIC_ACQUIRE);

		if (state == SECCOMP_NOTIF_RING_READY)
			out[n++] = ring->events[i];
	}
	return n;
}

static struct seccomp_notif_ring_event *
ring_wait_ready(struct seccomp_notif_ring *ring, int timeout_ms)
{
	uint64_t deadline = now_ms() + timeout_ms;

	for (;;) {
		struct seccomp_notif_ring_event *ev = ring_find_ready(ring);

		if (ev)
			return ev;
		if (now_ms() >= deadline)
			return NULL;
		usleep(1000);
	}
}

static int ring_wait_free(struct seccomp_notif_ring *ring,
			  unsigned int idx, int timeout_ms)
{
	uint64_t deadline = now_ms() + timeout_ms;

	for (;;) {
		uint32_t state = __atomic_load_n(&ring->events[idx].state,
						 __ATOMIC_ACQUIRE);

		if (state == SECCOMP_NOTIF_RING_FREE)
			return 0;
		if (now_ms() >= deadline)
			return -1;
		usleep(1000);
	}
}

static int notif_reply(int fd, uint64_t id, int64_t val, int32_t error,
		       uint32_t flags)
{
	struct seccomp_notif_resp resp = {
		.id = id,
		.val = val,
		.error = error,
		.flags = flags,
	};

	return ioctl(fd, SECCOMP_IOCTL_NOTIF_SEND, &resp);
}

static int notif_reply_wait(int fd, uint64_t id, int64_t val, int32_t error,
			    uint32_t flags)
{
	struct seccomp_notif_resp resp = {
		.id = id,
		.val = val,
		.error = error,
		.flags = flags,
	};

	return ioctl(fd, SECCOMP_IOCTL_NOTIF_RING_REPLY_WAIT, &resp);
}

TEST(ring_setup_and_mmap)
{
	struct tracee_pair t = {
		.pid = -1,
		.listen_fd = -1,
		.go_wr = -1,
		.res_rd = -1,
	};
	struct seccomp_notif_ring_setup setup;
	struct seccomp_notif_ring *ring;
	unsigned int i;
	void *p;

	ASSERT_EQ(0, spawn_tracees(&t, 1));
	ASSERT_GE(t.listen_fd, 0);

	p = mmap(NULL, ring_page_size(), PROT_READ, MAP_SHARED, t.listen_fd, 0);
	EXPECT_EQ(MAP_FAILED, p);
	EXPECT_EQ(ENXIO, errno);

	memset(&setup, 0, sizeof(setup));
	EXPECT_EQ(-1, ioctl(t.listen_fd, SECCOMP_IOCTL_NOTIF_RING_SETUP,
			    &setup));
	EXPECT_EQ(EINVAL, errno);
	setup.nr_slots = SECCOMP_NOTIF_RING_MAX_SLOTS + 1;
	EXPECT_EQ(-1, ioctl(t.listen_fd, SECCOMP_IOCTL_NOTIF_RING_SETUP,
			    &setup));
	EXPECT_EQ(EINVAL, errno);
	setup.nr_slots = 8;
	setup.flags = 1;
	EXPECT_EQ(-1, ioctl(t.listen_fd, SECCOMP_IOCTL_NOTIF_RING_SETUP,
			    &setup));
	EXPECT_EQ(EINVAL, errno);

	EXPECT_EQ(0, setup_ring(t.listen_fd, 8));
	EXPECT_EQ(-1, setup_ring(t.listen_fd, 8));
	EXPECT_EQ(EBUSY, errno);

	p = mmap(NULL, 2 * ring_page_size(), PROT_READ, MAP_SHARED, t.listen_fd,
		 0);
	EXPECT_EQ(MAP_FAILED, p);
	EXPECT_EQ(EINVAL, errno);
	p = mmap(NULL, ring_page_size(), PROT_READ, MAP_PRIVATE, t.listen_fd, 0);
	EXPECT_EQ(MAP_FAILED, p);
	EXPECT_EQ(EINVAL, errno);
	p = mmap(NULL, ring_page_size(), PROT_READ | PROT_WRITE, MAP_SHARED,
		 t.listen_fd, 0);
	EXPECT_EQ(MAP_FAILED, p);
	EXPECT_EQ(EINVAL, errno);
	p = mmap(NULL, ring_page_size(), PROT_READ, MAP_SHARED, t.listen_fd,
		 ring_page_size());
	EXPECT_EQ(MAP_FAILED, p);
	EXPECT_EQ(EINVAL, errno);

	ring = map_ring(t.listen_fd);
	ASSERT_NE(NULL, ring) TH_LOG("mmap failed: %s", strerror(errno));
	EXPECT_EQ(-1, mprotect(ring, ring_page_size(),
			       PROT_READ | PROT_WRITE));
	EXPECT_EQ(EACCES, errno);
	EXPECT_EQ(SECCOMP_NOTIF_RING_VERSION, ring->version);
	EXPECT_EQ(8u, ring->nr_slots);
	for (i = 0; i < ring->nr_slots; i++)
		EXPECT_EQ(SECCOMP_NOTIF_RING_FREE, ring->events[i].state);
	munmap(ring, ring_page_size());

	ASSERT_EQ(0, send_triggers(&t, TRIG_EXIT, 1));
	ASSERT_EQ(0, stop_tracees(&t));
}

TEST(ring_event_reply)
{
	struct tracee_pair t = {
		.pid = -1,
		.listen_fd = -1,
		.go_wr = -1,
		.res_rd = -1,
	};
	struct seccomp_notif_ring_event *ev;
	struct seccomp_notif_ring *ring;
	struct tracee_result r;
	uint64_t id;
	unsigned int idx;
	uint64_t valid;

	ASSERT_EQ(0, spawn_tracees(&t, 1));
	ASSERT_GE(t.listen_fd, 0);
	ASSERT_EQ(0, setup_ring(t.listen_fd, 8));
	ring = map_ring(t.listen_fd);
	ASSERT_NE(NULL, ring);

	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 1));
	ev = ring_wait_ready(ring, 5000);
	ASSERT_NE(NULL, ev);
	id = ev->id;
	idx = ev - ring->events;
	EXPECT_EQ(t.pid, ev->pid);
	EXPECT_EQ(__NR_getpid, ev->data.nr);
	EXPECT_EQ(TRACEE_ARCH, ev->data.arch);
	EXPECT_NE(0ull, ev->data.instruction_pointer);

	valid = id;
	EXPECT_EQ(0, ioctl(t.listen_fd, SECCOMP_IOCTL_NOTIF_ID_VALID, &valid));

	ASSERT_EQ(0, notif_reply(t.listen_fd, id, 0x4242, 0, 0));
	EXPECT_EQ(0, ring_wait_free(ring, idx, 2000));
	valid = id;
	EXPECT_EQ(-1, ioctl(t.listen_fd, SECCOMP_IOCTL_NOTIF_ID_VALID,
			    &valid));
	EXPECT_EQ(ENOENT, errno);

	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(0x4242, r.ret);
	EXPECT_EQ(0, r.err);

	ASSERT_EQ(0, send_triggers(&t, TRIG_EXIT, 1));
	ASSERT_EQ(0, stop_tracees(&t));
	munmap(ring, ring_page_size());
}

TEST(ring_event_continue)
{
	struct tracee_pair t = {
		.pid = -1,
		.listen_fd = -1,
		.go_wr = -1,
		.res_rd = -1,
	};
	struct seccomp_notif_ring_event *ev;
	struct seccomp_notif_ring *ring;
	struct tracee_result r;
	uint64_t id;
	unsigned int idx;
	int ret;

	ASSERT_EQ(0, spawn_tracees(&t, 1));
	ASSERT_GE(t.listen_fd, 0);
	ASSERT_EQ(0, setup_ring(t.listen_fd, 8));
	ring = map_ring(t.listen_fd);
	ASSERT_NE(NULL, ring);

	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 1));
	ev = ring_wait_ready(ring, 5000);
	ASSERT_NE(NULL, ev);
	id = ev->id;
	idx = ev - ring->events;

	ret = notif_reply(t.listen_fd, id, 0, 0,
			  SECCOMP_USER_NOTIF_FLAG_CONTINUE);
	EXPECT_EQ(0, ret);
	EXPECT_EQ(0, ring_wait_free(ring, idx, 2000));

	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(t.pid, r.ret);
	EXPECT_EQ(0, r.err);

	ASSERT_EQ(0, send_triggers(&t, TRIG_EXIT, 1));
	ASSERT_EQ(0, stop_tracees(&t));
	munmap(ring, ring_page_size());
}

TEST(ring_full_fallback_recv)
{
	struct tracee_pair t = {
		.pid = -1,
		.listen_fd = -1,
		.go_wr = -1,
		.res_rd = -1,
	};
	struct seccomp_notif_ring_event *ev;
	struct seccomp_notif_ring *ring;
	struct seccomp_notif notif = {};
	struct tracee_result r1, r2;
	uint64_t ring_id;
	unsigned int idx;

	ASSERT_EQ(0, spawn_tracees(&t, 2));
	ASSERT_GE(t.listen_fd, 0);
	ASSERT_EQ(0, setup_ring(t.listen_fd, 1));
	ring = map_ring(t.listen_fd);
	ASSERT_NE(NULL, ring);

	/* One event takes the only ring slot, the other stays for RECV. */
	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 2));
	ev = ring_wait_ready(ring, 5000);
	ASSERT_NE(NULL, ev);
	ring_id = ev->id;
	idx = ev - ring->events;
	EXPECT_EQ(__NR_getpid, ev->data.nr);

	ASSERT_EQ(0, ioctl(t.listen_fd, SECCOMP_IOCTL_NOTIF_RECV, &notif));
	EXPECT_EQ(__NR_getpid, notif.data.nr);
	EXPECT_NE(ring_id, notif.id);

	ASSERT_EQ(0, notif_reply(t.listen_fd, ring_id, 0x1111, 0, 0));
	ASSERT_EQ(0, notif_reply(t.listen_fd, notif.id, 0x2222, 0, 0));
	EXPECT_EQ(0, ring_wait_free(ring, idx, 2000));

	ASSERT_EQ(0, read_result(&t, &r1));
	ASSERT_EQ(0, read_result(&t, &r2));
	EXPECT_EQ(0, r1.err);
	EXPECT_EQ(0, r2.err);
	EXPECT_TRUE((r1.ret == 0x1111 && r2.ret == 0x2222) ||
		    (r1.ret == 0x2222 && r2.ret == 0x1111));

	ASSERT_EQ(0, send_triggers(&t, TRIG_EXIT, 2));
	ASSERT_EQ(0, stop_tracees(&t));
	munmap(ring, ring_page_size());
}

TEST(ring_addfd_send)
{
	struct tracee_pair t = {
		.pid = -1,
		.listen_fd = -1,
		.go_wr = -1,
		.res_rd = -1,
	};
	struct seccomp_notif_ring_event *ev;
	struct seccomp_notif_ring *ring;
	struct seccomp_notif_addfd addfd;
	struct tracee_result r;
	uint64_t id;
	unsigned int idx;
	int pipefd[2];
	int added;

	ASSERT_EQ(0, pipe(pipefd));
	ASSERT_EQ(1, write(pipefd[1], "A", 1));

	ASSERT_EQ(0, spawn_tracees(&t, 1));
	ASSERT_GE(t.listen_fd, 0);
	ASSERT_EQ(0, setup_ring(t.listen_fd, 4));
	ring = map_ring(t.listen_fd);
	ASSERT_NE(NULL, ring);

	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID_READFD, 1));
	ev = ring_wait_ready(ring, 5000);
	ASSERT_NE(NULL, ev);
	id = ev->id;
	idx = ev - ring->events;

	memset(&addfd, 0, sizeof(addfd));
	addfd.id = id;
	addfd.flags = SECCOMP_ADDFD_FLAG_SEND;
	addfd.srcfd = pipefd[0];
	added = ioctl(t.listen_fd, SECCOMP_IOCTL_NOTIF_ADDFD, &addfd);
	ASSERT_GE(added, 0);
	EXPECT_EQ(0, ring_wait_free(ring, idx, 2000));

	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(added, r.ret);
	EXPECT_EQ('A', r.ch);

	ASSERT_EQ(0, send_triggers(&t, TRIG_EXIT, 1));
	ASSERT_EQ(0, stop_tracees(&t));
	munmap(ring, ring_page_size());
	close(pipefd[0]);
	close(pipefd[1]);
}

TEST(bpf_policy_dispatch)
{
	struct tracee_pair t = {
		.pid = -1,
		.listen_fd = -1,
		.go_wr = -1,
		.res_rd = -1,
	};
	struct seccomp_notif_ring_event *ev;
	struct seccomp_notif_ring *ring;
	struct tracee_result r;
	pid_t parent;

	parent = getpid();
	ASSERT_EQ(0, spawn_tracees(&t, 1));
	ASSERT_GE(t.listen_fd, 0);
	ASSERT_EQ(0, setup_ring(t.listen_fd, 8));
	ring = map_ring(t.listen_fd);
	ASSERT_NE(NULL, ring);

	/* SECCOMP_RET_ERRNO: denied by the filter without a notification. */
	ASSERT_EQ(0, send_triggers(&t, TRIG_GETUID, 1));
	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(-1, r.ret);
	EXPECT_EQ(EPERM, r.err);
	EXPECT_EQ(NULL, ring_find_ready(ring));

	/* SECCOMP_RET_ALLOW: runs in the kernel. */
	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPPID, 1));
	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(parent, r.ret);
	EXPECT_EQ(0, r.err);
	EXPECT_EQ(NULL, ring_find_ready(ring));

	/* SECCOMP_RET_USER_NOTIF: published into the ring. */
	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 1));
	ev = ring_wait_ready(ring, 5000);
	ASSERT_NE(NULL, ev);
	ASSERT_EQ(0, notif_reply(t.listen_fd, ev->id, 0x77, 0, 0));
	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(0x77, r.ret);
	EXPECT_EQ(0, r.err);

	ASSERT_EQ(0, send_triggers(&t, TRIG_EXIT, 1));
	ASSERT_EQ(0, stop_tracees(&t));
	munmap(ring, ring_page_size());
}

TEST(ring_poll_wakeup)
{
	struct tracee_pair t = {
		.pid = -1,
		.listen_fd = -1,
		.go_wr = -1,
		.res_rd = -1,
	};
	struct seccomp_notif_ring_event *ev;
	struct seccomp_notif_ring *ring;
	struct tracee_result r;
	struct epoll_event eev = { .events = EPOLLIN };
	struct pollfd pfd = { .events = POLLIN | POLLRDNORM };
	int epfd;

	ASSERT_EQ(0, spawn_tracees(&t, 1));
	ASSERT_GE(t.listen_fd, 0);
	ASSERT_EQ(0, setup_ring(t.listen_fd, 4));
	ring = map_ring(t.listen_fd);
	ASSERT_NE(NULL, ring);

	epfd = epoll_create1(0);
	ASSERT_GE(epfd, 0);
	ASSERT_EQ(0, epoll_ctl(epfd, EPOLL_CTL_ADD, t.listen_fd, &eev));

	pfd.fd = t.listen_fd;
	EXPECT_EQ(0, poll(&pfd, 1, 0));

	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 1));
	pfd.revents = 0;
	ASSERT_EQ(1, poll(&pfd, 1, 5000));
	EXPECT_TRUE(pfd.revents & POLLIN);
	EXPECT_TRUE(pfd.revents & POLLRDNORM);
	ev = ring_find_ready(ring);
	ASSERT_NE(NULL, ev);
	ASSERT_EQ(0, notif_reply(t.listen_fd, ev->id, 0x31, 0, 0));
	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(0x31, r.ret);
	EXPECT_EQ(0, r.err);
	pfd.revents = 0;
	EXPECT_EQ(0, poll(&pfd, 1, 100));

	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 1));
	ASSERT_EQ(1, epoll_wait(epfd, &eev, 1, 5000));
	EXPECT_TRUE(eev.events & EPOLLIN);
	ev = ring_find_ready(ring);
	ASSERT_NE(NULL, ev);
	ASSERT_EQ(0, notif_reply(t.listen_fd, ev->id, 0x32, 0, 0));
	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(0x32, r.ret);
	EXPECT_EQ(0, r.err);
	EXPECT_EQ(0, epoll_wait(epfd, &eev, 1, 100));

	close(epfd);
	ASSERT_EQ(0, send_triggers(&t, TRIG_EXIT, 1));
	ASSERT_EQ(0, stop_tracees(&t));
	munmap(ring, ring_page_size());
}

struct delayed_tracee_action {
	unsigned int	delay_ms;
	pthread_t	target;
	int		signo;
	int		go_wr;
};

static void sigusr1_handler(int sig)
{
	(void)sig;
}

static void *delayed_tracee_action_fn(void *arg)
{
	struct delayed_tracee_action *d = arg;

	usleep(d->delay_ms * 1000);
	if (d->signo) {
		pthread_kill(d->target, d->signo);
	} else {
		char cmd = TRIG_GETPID;

		if (write(d->go_wr, &cmd, 1) != 1)
			return (void *)-1;
	}
	return NULL;
}

TEST(ring_reply_wait)
{
	struct tracee_pair t = {
		.pid = -1,
		.listen_fd = -1,
		.go_wr = -1,
		.res_rd = -1,
	};
	struct seccomp_notif_ring_event evs[2], *ev;
	struct delayed_tracee_action d;
	struct seccomp_notif_ring *ring;
	struct sigaction sa = { .sa_handler = sigusr1_handler };
	struct sigaction old;
	struct tracee_result r;
	pthread_t helper;
	uint64_t deadline;
	int64_t sum;
	unsigned int n;
	int i;

	ASSERT_EQ(0, sigaction(SIGUSR1, &sa, &old));
	ASSERT_EQ(0, spawn_tracees(&t, 2));
	ASSERT_GE(t.listen_fd, 0);
	EXPECT_EQ(-1, notif_reply_wait(t.listen_fd, ~0ULL, 0, 0, 0));
	EXPECT_EQ(ENXIO, errno);
	ASSERT_EQ(0, setup_ring(t.listen_fd, 8));
	ring = map_ring(t.listen_fd);
	ASSERT_NE(NULL, ring);

	EXPECT_EQ(-1, notif_reply_wait(t.listen_fd, ~0ULL, 0, 0, 0));
	EXPECT_EQ(ENOENT, errno);

	/* A reply that leaves another event pending returns without waiting. */
	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 2));
	deadline = now_ms() + 5000;
	while ((n = ring_collect_ready(ring, evs, 2)) < 2) {
		if (now_ms() >= deadline)
			break;
		usleep(1000);
	}
	ASSERT_EQ(2u, n);
	EXPECT_EQ(0, notif_reply_wait(t.listen_fd, evs[0].id, 0x41, 0, 0));
	EXPECT_EQ(0, notif_reply(t.listen_fd, evs[1].id, 0x42, 0, 0));
	sum = 0;
	for (i = 0; i < 2; i++) {
		ASSERT_EQ(0, read_result(&t, &r));
		EXPECT_EQ(0, r.err);
		sum += r.ret;
	}
	EXPECT_EQ(0x41 + 0x42, sum);

	/* Waiting with nothing pending returns when the next event arrives. */
	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 1));
	ev = ring_wait_ready(ring, 5000);
	ASSERT_NE(NULL, ev);
	d.go_wr = t.go_wr;
	d.target = pthread_self();
	d.signo = 0;
	d.delay_ms = 30;
	ASSERT_EQ(0, pthread_create(&helper, NULL, delayed_tracee_action_fn, &d));
	EXPECT_EQ(0, notif_reply_wait(t.listen_fd, ev->id, 0x51, 0, 0));
	pthread_join(helper, NULL);
	ev = ring_wait_ready(ring, 5000);
	ASSERT_NE(NULL, ev);
	EXPECT_EQ(0, notif_reply(t.listen_fd, ev->id, 0x52, 0, 0));
	sum = 0;
	for (i = 0; i < 2; i++) {
		ASSERT_EQ(0, read_result(&t, &r));
		EXPECT_EQ(0, r.err);
		sum += r.ret;
	}
	EXPECT_EQ(0x51 + 0x52, sum);

	/* A signal ends the wait after the reply has been applied. */
	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 1));
	ev = ring_wait_ready(ring, 5000);
	ASSERT_NE(NULL, ev);
	d.go_wr = -1;
	d.target = pthread_self();
	d.signo = SIGUSR1;
	d.delay_ms = 30;
	ASSERT_EQ(0, pthread_create(&helper, NULL, delayed_tracee_action_fn, &d));
	EXPECT_EQ(-1, notif_reply_wait(t.listen_fd, ev->id, 0x61, 0, 0));
	EXPECT_EQ(EINTR, errno);
	pthread_join(helper, NULL);
	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(0x61, r.ret);
	EXPECT_EQ(0, r.err);

	ASSERT_EQ(0, send_triggers(&t, TRIG_EXIT, 2));
	ASSERT_EQ(0, stop_tracees(&t));
	munmap(ring, ring_page_size());
	sigaction(SIGUSR1, &old, NULL);
}

TEST(ring_reply_wait_tracee_exit)
{
	struct tracee_pair t = {
		.pid = -1,
		.listen_fd = -1,
		.go_wr = -1,
		.res_rd = -1,
	};
	struct seccomp_notif_ring_event *ev;
	struct seccomp_notif_ring *ring;
	struct tracee_result r;

	ASSERT_EQ(0, spawn_tracees(&t, 1));
	ASSERT_GE(t.listen_fd, 0);
	ASSERT_EQ(0, setup_ring(t.listen_fd, 4));
	ring = map_ring(t.listen_fd);
	ASSERT_NE(NULL, ring);

	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 1));
	ev = ring_wait_ready(ring, 5000);
	ASSERT_NE(NULL, ev);

	/* Closing the trigger pipe lets the tracee exit after the reply. */
	close(t.go_wr);
	t.go_wr = -1;
	EXPECT_EQ(-1, notif_reply_wait(t.listen_fd, ev->id, 0x71, 0, 0));
	EXPECT_EQ(ENOENT, errno);
	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(0x71, r.ret);
	EXPECT_EQ(0, r.err);

	ASSERT_EQ(0, stop_tracees(&t));
	munmap(ring, ring_page_size());
}

TEST(ring_listener_teardown)
{
	struct tracee_pair t = {
		.pid = -1,
		.listen_fd = -1,
		.go_wr = -1,
		.res_rd = -1,
	};
	struct seccomp_notif_ring_event *ev;
	struct seccomp_notif_ring *ring;
	struct tracee_result r;

	ASSERT_EQ(0, spawn_tracees(&t, 1));
	ASSERT_GE(t.listen_fd, 0);
	ASSERT_EQ(0, setup_ring(t.listen_fd, 4));
	ring = map_ring(t.listen_fd);
	ASSERT_NE(NULL, ring);

	ASSERT_EQ(0, send_triggers(&t, TRIG_GETPID, 1));
	ev = ring_wait_ready(ring, 5000);
	ASSERT_NE(NULL, ev);

	/* The mapping keeps the listener alive after the descriptor closes. */
	close(t.listen_fd);
	t.listen_fd = -1;
	usleep(100000);
	EXPECT_EQ(SECCOMP_NOTIF_RING_READY,
		  __atomic_load_n(&ev->state, __ATOMIC_ACQUIRE));

	munmap(ring, ring_page_size());
	ASSERT_EQ(0, read_result(&t, &r));
	EXPECT_EQ(-1, r.ret);
	EXPECT_EQ(ENOSYS, r.err);

	ASSERT_EQ(0, send_triggers(&t, TRIG_EXIT, 1));
	ASSERT_EQ(0, stop_tracees(&t));
}

TEST_HARNESS_MAIN
