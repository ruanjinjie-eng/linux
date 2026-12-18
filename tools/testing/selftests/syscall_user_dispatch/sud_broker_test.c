// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test PR_SYS_DISPATCH_BROKER: an fd-backed shared ring with multiple
 * slots, a kernel waitqueue handshake, and poll/ioctl reply.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "kselftest_harness.h"

#ifndef PR_SET_SYSCALL_USER_DISPATCH
# define PR_SET_SYSCALL_USER_DISPATCH	59
# define PR_SYS_DISPATCH_OFF		0
#endif
#ifndef PR_SYS_DISPATCH_BROKER
# define PR_SYS_DISPATCH_BROKER		5
#endif
#ifndef SYS_syscall_broker_create
# define SYS_syscall_broker_create	473
#endif

#define BROKER_MAX_SLOTS	32
#define BROKER_VERSION		1
#define BROKER_FREE		0
#define BROKER_READY		1

struct broker_event {
	uint64_t	id;
	uint64_t	nr;
	uint64_t	args[6];
	uint64_t	ip;
	uint64_t	sp;
	uint32_t	pid;
	uint32_t	tid;
	uint32_t	arch;
	uint32_t	state;
};

struct broker_ring {
	uint32_t		version;
	uint32_t		nr_slots;
	uint64_t		evt_seq;
	uint32_t		reserved[2];
	struct broker_event	events[];
};

struct broker_reply {
	uint64_t	id;
	int64_t		result;
	uint32_t	flags;
	uint32_t	reserved;
};

#define BROKER_IOC_REPLY	_IOW('B', 0x01, struct broker_reply)
#define BROKER_IOC_REPLY_WAIT	_IOW('B', 0x02, struct broker_reply)
#define BROKER_REPLY_CONTINUE	0x1

#define BROKER_MAX_REGS		34
struct broker_regs {
	uint64_t	id;
	uint32_t	nr_regs;
	uint32_t	arch;
	int64_t		nr;
	uint64_t	regs[BROKER_MAX_REGS];
};

#define BROKER_IOC_GET_REGS	_IOWR('B', 0x03, struct broker_regs)
#define BROKER_IOC_SET_REGS	_IOW('B', 0x04, struct broker_regs)

struct broker_addfd {
	uint64_t	id;
	uint32_t	flags;
	uint32_t	srcfd;
	uint32_t	newfd;
	uint32_t	newfd_flags;
};

#define BROKER_ADDFD_FLAG_SETFD	0x1
#define BROKER_ADDFD_FLAG_SEND	0x2
#define BROKER_IOC_ADDFD	_IOW('B', 0x05, struct broker_addfd)

#define LOOP_ADDR		0x10000000UL
#define LOOP_LEN		4096UL

#if defined(__x86_64__)
#define AUDIT_ARCH_EXPECTED	0xc000003eUL
#elif defined(__aarch64__)
#define AUDIT_ARCH_EXPECTED	0xc00000b7UL
#endif

asm(
".pushsection .rodata\n"
".global broker_stub_start\n"
".global broker_stub_end\n"
"broker_stub_start:\n"
#if defined(__x86_64__)
"	mov %rcx, %r10\n"
"	mov $39, %eax\n"
"	syscall\n"
"	ret\n"
#elif defined(__aarch64__)
"	mov x8, #172\n"
"	svc #0\n"
"	ret\n"
#endif
"broker_stub_end:\n"
".popsection\n");
extern const char broker_stub_start[], broker_stub_end[];

typedef long (*stub_fn)(long, long, long, long, long, long);

static stub_fn stub;

static int map_stub(void)
{
	void *p;

	p = mmap((void *)LOOP_ADDR, LOOP_LEN, PROT_READ | PROT_WRITE | PROT_EXEC,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return -1;
	if ((unsigned long)p != LOOP_ADDR) {
		munmap(p, LOOP_LEN);
		errno = ENOMEM;
		return -1;
	}
	memcpy(p, broker_stub_start, broker_stub_end - broker_stub_start);
	__builtin___clear_cache(p, (char *)p + LOOP_LEN);
	stub = (stub_fn)p;
	return 0;
}

static void unmap_stub(void)
{
	munmap((void *)LOOP_ADDR, LOOP_LEN);
}

static int broker_create(unsigned int nr_slots)
{
	return syscall(SYS_syscall_broker_create, nr_slots, 0);
}

static struct broker_ring *broker_map(int fd)
{
	void *p;

	p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		return NULL;
	return p;
}

static int broker_reply_flags(int fd, uint64_t id, int64_t result,
			      uint32_t flags)
{
	struct broker_reply rpl = {
		.id = id,
		.result = result,
		.flags = flags,
	};

	return ioctl(fd, BROKER_IOC_REPLY, &rpl);
}

static int broker_reply(int fd, uint64_t id, int64_t result)
{
	return broker_reply_flags(fd, id, result, 0);
}

static int broker_next_event(int fd, struct broker_ring *ring,
			     struct broker_event *ev, int timeout_ms)
{
	struct timespec start, now;
	unsigned int i;

	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int ret = poll(&pfd, 1, 10);

		if (ret > 0) {
			for (i = 0; i < ring->nr_slots; i++) {
				if (__atomic_load_n(&ring->events[i].state,
						    __ATOMIC_ACQUIRE) ==
				    BROKER_READY) {
					*ev = ring->events[i];
					return 0;
				}
			}
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		if ((now.tv_sec - start.tv_sec) * 1000 +
		    (now.tv_nsec - start.tv_nsec) / 1000000 >= timeout_ms)
			return -ETIMEDOUT;
	}
}

static int arm_broker(int fd)
{
	return prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_BROKER,
		     0, LOOP_ADDR, (void *)(long)fd);
}

static void disarm_broker(void)
{
	prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_OFF, 0, 0, NULL);
}

struct stub_worker {
	int		fd;
	uint32_t	tid;
	long		args[6];
	long		ret;
};

static void *stub_worker_fn(void *arg)
{
	struct stub_worker *w = arg;

	w->tid = syscall(SYS_gettid);
	if (arm_broker(w->fd)) {
		w->ret = -2;
		return NULL;
	}
	w->ret = stub(w->args[0], w->args[1], w->args[2], w->args[3],
		      w->args[4], w->args[5]);
	disarm_broker();
	return NULL;
}

struct start_worker {
	int		fd;
	long		arg;
	long		ret;
	atomic_int	*go;
	atomic_int	*returned;
};

static void *start_worker_fn(void *arg)
{
	struct start_worker *w = arg;

	while (!atomic_load_explicit(w->go, memory_order_acquire))
		;
	if (arm_broker(w->fd)) {
		w->ret = -2;
		return NULL;
	}
	w->ret = stub(w->arg, 0, 0, 0, 0, 0);
	disarm_broker();
	atomic_fetch_add(w->returned, 1);
	return NULL;
}

TEST(broker_create_invalid)
{
	struct broker_ring *ring;
	void *p;
	int fd, ret, pipefd[2];

	EXPECT_EQ(-1, broker_create(0));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, broker_create(BROKER_MAX_SLOTS + 1));
	EXPECT_EQ(EINVAL, errno);
	ret = syscall(SYS_syscall_broker_create, 4, 1);
	EXPECT_EQ(-1, ret);
	EXPECT_EQ(EINVAL, errno);

	fd = broker_create(4);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring) TH_LOG("mmap failed: %s", strerror(errno));
	EXPECT_EQ(BROKER_VERSION, ring->version);
	EXPECT_EQ(4, ring->nr_slots);
	munmap(ring, 4096);

	p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	EXPECT_EQ(MAP_FAILED, p);
	EXPECT_EQ(EINVAL, errno);
	p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 4096);
	EXPECT_EQ(MAP_FAILED, p);
	EXPECT_EQ(EINVAL, errno);
	p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	EXPECT_EQ(MAP_FAILED, p);
	EXPECT_EQ(EINVAL, errno);

	ASSERT_EQ(0, pipe(pipefd));
	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_BROKER,
		    0, LOOP_ADDR, (void *)(long)pipefd[0]);
	EXPECT_EQ(-1, ret);
	EXPECT_EQ(EINVAL, errno);
	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_BROKER,
		    0, LOOP_ADDR, (void *)-1);
	EXPECT_EQ(-1, ret);
	EXPECT_EQ(EBADF, errno);
	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_BROKER,
		    -1UL, 2, (void *)(long)fd);
	EXPECT_EQ(-1, ret);
	EXPECT_EQ(EINVAL, errno);
	close(pipefd[0]);
	close(pipefd[1]);
	close(fd);
}

TEST(broker_dispatch)
{
	struct broker_event ev;
	struct broker_ring *ring;
	struct stub_worker w = {
		.args = { 0x1111, 0x2222, 0x3333, 0x4444, 0x5555, 0x6666 },
	};
	pthread_t th;
	int fd, i;

	ASSERT_EQ(0, map_stub());
	fd = broker_create(4);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);

	w.fd = fd;
	ASSERT_EQ(0, pthread_create(&th, NULL, stub_worker_fn, &w));
	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	EXPECT_EQ((uint64_t)__NR_getpid, ev.nr);
	for (i = 0; i < 6; i++)
		EXPECT_EQ((uint64_t)w.args[i], ev.args[i]);
	EXPECT_GE(ev.ip, (uint64_t)LOOP_ADDR);
	EXPECT_LT(ev.ip, (uint64_t)(LOOP_ADDR + LOOP_LEN));
	EXPECT_NE(0, ev.sp);
	EXPECT_EQ((uint32_t)getpid(), ev.pid);
	EXPECT_EQ(w.tid, ev.tid);
	EXPECT_EQ(AUDIT_ARCH_EXPECTED, ev.arch);
	EXPECT_EQ(BROKER_READY, ev.state);
	EXPECT_EQ(0, broker_reply(fd, ev.id, 0x12345678));
	EXPECT_EQ(-1, broker_reply(fd, ev.id, 0));
	EXPECT_EQ(ENOENT, errno);

	pthread_join(th, NULL);
	EXPECT_EQ(0x12345678, w.ret);
	EXPECT_EQ(1, ring->evt_seq);
	unmap_stub();
	close(fd);
}

TEST(broker_bypass_range)
{
	struct broker_ring *ring;
	long expected = getpid();
	int fd;

	ASSERT_EQ(0, map_stub());
	fd = broker_create(2);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);
	ASSERT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_BROKER,
			   0, LOOP_ADDR + LOOP_LEN, (void *)(long)fd));
	EXPECT_EQ(expected, stub(0, 0, 0, 0, 0, 0));
	ASSERT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_OFF,
			   0, 0, NULL));
	EXPECT_EQ(0, ring->evt_seq);
	EXPECT_EQ(BROKER_FREE, ring->events[0].state);
	unmap_stub();
	close(fd);
}

TEST(broker_multi_thread)
{
	struct broker_ring *ring;
	struct stub_worker w[4];
	struct broker_event ev;
	uint64_t ids[4] = {};
	pthread_t th[4];
	int fd, i, handled = 0;

	ASSERT_EQ(0, map_stub());
	fd = broker_create(8);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);

	for (i = 0; i < 4; i++) {
		memset(&w[i], 0, sizeof(w[i]));
		w[i].fd = fd;
		w[i].args[0] = 10 + i;
		ASSERT_EQ(0, pthread_create(&th[i], NULL, stub_worker_fn,
					    &w[i]));
	}
	while (handled < 4) {
		ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
		EXPECT_NE(0, ev.id);
		for (i = 0; i < handled; i++)
			EXPECT_NE(ids[i], ev.id);
		ids[handled++] = ev.id;
		EXPECT_EQ(0, broker_reply(fd, ev.id, 0x1000 + ev.args[0]));
	}
	for (i = 0; i < 4; i++) {
		pthread_join(th[i], NULL);
		EXPECT_EQ(0x1000 + 10 + i, w[i].ret);
	}
	EXPECT_EQ(4, ring->evt_seq);
	unmap_stub();
	close(fd);
}

TEST(broker_slot_exhaustion)
{
	struct broker_ring *ring;
	struct start_worker w[2];
	struct broker_event ev;
	pthread_t th[2];
	atomic_int go = 0, returned = 0;
	int fd, i;

	ASSERT_EQ(0, map_stub());
	fd = broker_create(1);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);
	ASSERT_EQ(1, ring->nr_slots);

	for (i = 0; i < 2; i++) {
		memset(&w[i], 0, sizeof(w[i]));
		w[i].fd = fd;
		w[i].arg = 100 + i;
		w[i].go = &go;
		w[i].returned = &returned;
		ASSERT_EQ(0, pthread_create(&th[i], NULL, start_worker_fn,
					    &w[i]));
	}
	atomic_store_explicit(&go, 1, memory_order_release);

	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	usleep(20000);
	EXPECT_EQ(0, atomic_load(&returned));
	EXPECT_EQ(1, ring->evt_seq);
	EXPECT_EQ(0, broker_reply(fd, ev.id, 200 + ev.args[0]));
	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	EXPECT_EQ(0, broker_reply(fd, ev.id, 200 + ev.args[0]));

	for (i = 0; i < 2; i++) {
		pthread_join(th[i], NULL);
		EXPECT_EQ(300 + i, w[i].ret);
	}
	unmap_stub();
	close(fd);
}

static void sigusr1_handler(int sig)
{
	(void)sig;
}

TEST(broker_signal_abort)
{
	struct broker_ring *ring;
	struct broker_event ev;
	struct sigaction sa = { .sa_handler = sigusr1_handler };
	struct sigaction old;
	struct start_worker w;
	pthread_t th;
	atomic_int go = 0, returned = 0;
	struct broker_reply rpl;
	uint64_t old_id;
	int fd, ret;

	ASSERT_EQ(0, sigaction(SIGUSR1, &sa, &old));
	ASSERT_EQ(0, map_stub());
	fd = broker_create(2);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);

	memset(&w, 0, sizeof(w));
	w.fd = fd;
	w.arg = 7;
	w.go = &go;
	w.returned = &returned;
	ASSERT_EQ(0, pthread_create(&th, NULL, start_worker_fn, &w));
	atomic_store_explicit(&go, 1, memory_order_release);

	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	old_id = ev.id;
	ret = syscall(SYS_tgkill, getpid(), ev.tid, SIGUSR1);
	ASSERT_EQ(0, ret);
	pthread_join(th, NULL);
	EXPECT_EQ(-EINTR, w.ret);

	EXPECT_EQ(-1, broker_reply(fd, old_id, 0));
	EXPECT_EQ(ENOENT, errno);
	memset(&rpl, 0, sizeof(rpl));
	rpl.id = old_id;
	rpl.flags = BROKER_REPLY_CONTINUE;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_REPLY, &rpl));
	EXPECT_EQ(ENOENT, errno);
	rpl.flags = 0x2;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_REPLY, &rpl));
	EXPECT_EQ(EINVAL, errno);
	rpl.flags = 0;
	rpl.reserved = 1;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_REPLY, &rpl));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, ioctl(fd, _IOW('B', 0x7f, int), &rpl));
	EXPECT_EQ(ENOTTY, errno);

	/* The abandoned slot can be reused by a later dispatch. */
	atomic_store(&go, 0);
	ASSERT_EQ(0, pthread_create(&th, NULL, start_worker_fn, &w));
	atomic_store_explicit(&go, 1, memory_order_release);
	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	EXPECT_NE(old_id, ev.id);
	EXPECT_EQ(0, broker_reply(fd, ev.id, 0x777));
	pthread_join(th, NULL);
	EXPECT_EQ(0x777, w.ret);

	unmap_stub();
	sigaction(SIGUSR1, &old, NULL);
	close(fd);
}

TEST(broker_closed_fd)
{
	int fd;

	ASSERT_EQ(0, map_stub());
	fd = broker_create(1);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(0, arm_broker(fd));
	close(fd);
	EXPECT_EQ(-EBADF, stub(0, 0, 0, 0, 0, 0));
	ASSERT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_OFF,
			   0, 0, NULL));
	unmap_stub();
}

struct delayed_wake {
	atomic_int	*go;
	pthread_t	target;
	unsigned int	delay_ms;
	int		signo;
};

static void *delayed_wake_fn(void *arg)
{
	struct delayed_wake *d = arg;

	usleep(d->delay_ms * 1000);
	if (d->signo)
		pthread_kill(d->target, d->signo);
	else
		atomic_store_explicit(d->go, 1, memory_order_release);
	return NULL;
}

TEST(broker_reply_wait)
{
	struct broker_ring *ring;
	struct start_worker w1, w2;
	struct broker_event ev, evs[2];
	struct broker_reply rpl;
	struct delayed_wake d;
	struct sigaction sa = { .sa_handler = sigusr1_handler };
	struct sigaction old;
	pthread_t th1, th2, helper;
	atomic_int go1 = 0, go2 = 0, returned = 0;
	unsigned int i, ready;
	int fd;

	ASSERT_EQ(0, sigaction(SIGUSR1, &sa, &old));
	ASSERT_EQ(0, map_stub());
	fd = broker_create(4);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);

	memset(&w1, 0, sizeof(w1));
	w1.fd = fd;
	w1.arg = 11;
	w1.go = &go1;
	w1.returned = &returned;
	memset(&w2, 0, sizeof(w2));
	w2.fd = fd;
	w2.arg = 22;
	w2.go = &go2;
	w2.returned = &returned;

	memset(&rpl, 0, sizeof(rpl));
	rpl.id = ~0ULL;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_REPLY_WAIT, &rpl));
	EXPECT_EQ(ENOENT, errno);

	/* A reply that leaves another event pending returns without waiting. */
	ASSERT_EQ(0, pthread_create(&th1, NULL, start_worker_fn, &w1));
	ASSERT_EQ(0, pthread_create(&th2, NULL, start_worker_fn, &w2));
	atomic_store_explicit(&go1, 1, memory_order_release);
	atomic_store_explicit(&go2, 1, memory_order_release);
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };

		poll(&pfd, 1, 10);
		ready = 0;
		for (i = 0; i < ring->nr_slots; i++)
			if (__atomic_load_n(&ring->events[i].state,
					    __ATOMIC_ACQUIRE) ==
			    BROKER_READY)
				evs[ready++] = ring->events[i];
		if (ready >= 2)
			break;
	}
	rpl.id = evs[0].id;
	rpl.result = 200 + evs[0].args[0];
	EXPECT_EQ(0, ioctl(fd, BROKER_IOC_REPLY_WAIT, &rpl));
	rpl.id = evs[1].id;
	rpl.result = 200 + evs[1].args[0];
	EXPECT_EQ(0, ioctl(fd, BROKER_IOC_REPLY, &rpl));
	pthread_join(th1, NULL);
	pthread_join(th2, NULL);
	EXPECT_EQ(211, w1.ret);
	EXPECT_EQ(222, w2.ret);

	/* Waiting with nothing pending returns when the next event arrives. */
	atomic_store(&go1, 0);
	atomic_store(&go2, 0);
	atomic_store(&returned, 0);
	memset(&rpl, 0, sizeof(rpl));
	ASSERT_EQ(0, pthread_create(&th1, NULL, start_worker_fn, &w1));
	ASSERT_EQ(0, pthread_create(&th2, NULL, start_worker_fn, &w2));
	atomic_store_explicit(&go2, 1, memory_order_release);
	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	d.go = &go1;
	d.delay_ms = 30;
	d.signo = 0;
	ASSERT_EQ(0, pthread_create(&helper, NULL, delayed_wake_fn, &d));
	rpl.id = ev.id;
	rpl.result = 200 + ev.args[0];
	EXPECT_EQ(0, ioctl(fd, BROKER_IOC_REPLY_WAIT, &rpl));
	pthread_join(helper, NULL);
	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	rpl.id = ev.id;
	rpl.result = 200 + ev.args[0];
	EXPECT_EQ(0, ioctl(fd, BROKER_IOC_REPLY, &rpl));
	pthread_join(th1, NULL);
	pthread_join(th2, NULL);
	EXPECT_EQ(211, w1.ret);
	EXPECT_EQ(222, w2.ret);

	/* A signal ends the wait after the reply has been applied. */
	atomic_store(&go1, 0);
	atomic_store(&returned, 0);
	ASSERT_EQ(0, pthread_create(&th1, NULL, start_worker_fn, &w1));
	atomic_store_explicit(&go1, 1, memory_order_release);
	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	d.go = NULL;
	d.target = pthread_self();
	d.delay_ms = 30;
	d.signo = SIGUSR1;
	ASSERT_EQ(0, pthread_create(&helper, NULL, delayed_wake_fn, &d));
	rpl.id = ev.id;
	rpl.result = 0x333;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_REPLY_WAIT, &rpl));
	EXPECT_EQ(EINTR, errno);
	pthread_join(helper, NULL);
	pthread_join(th1, NULL);
	EXPECT_EQ(0x333, w1.ret);

	unmap_stub();
	sigaction(SIGUSR1, &old, NULL);
	close(fd);
}

TEST(broker_continue)
{
	struct broker_event ev;
	struct broker_ring *ring;
	struct stub_worker w = {
		.args = { 0 },
	};
	pthread_t th;
	int fd;

	ASSERT_EQ(0, map_stub());
	fd = broker_create(2);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);
	w.fd = fd;
	ASSERT_EQ(0, pthread_create(&th, NULL, stub_worker_fn, &w));
	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	EXPECT_EQ((uint64_t)__NR_getpid, ev.nr);
	EXPECT_EQ(0, broker_reply_flags(fd, ev.id, 0xbad,
					BROKER_REPLY_CONTINUE));
	pthread_join(th, NULL);
	EXPECT_EQ(getpid(), w.ret);
	EXPECT_EQ(1, ring->evt_seq);
	unmap_stub();
	close(fd);
}

TEST(broker_multi_process)
{
	struct broker_ring *ring;
	struct broker_event ev;
	pid_t pids[4];
	uint64_t ids[4] = {};
	int fd, i, status, handled = 0;

	ASSERT_EQ(0, map_stub());
	fd = broker_create(4);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);

	for (i = 0; i < 4; i++) {
		pid_t pid = fork();

		ASSERT_GE(pid, 0);
		if (!pid) {
			long ret = -2;

			if (!arm_broker(fd)) {
				ret = stub(10 + i, 0, 0, 0, 0, 0);
				disarm_broker();
			}
			_exit(ret == 0x1000 + 10 + i ? 0 : 1);
		}
		pids[i] = pid;
	}
	while (handled < 4) {
		ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
		EXPECT_NE(0, ev.id);
		EXPECT_GE(ev.sp, (uint64_t)1);
		for (i = 0; i < handled; i++)
			EXPECT_NE(ids[i], ev.id);
		EXPECT_EQ(AUDIT_ARCH_EXPECTED, ev.arch);
		ids[handled++] = ev.id;
		EXPECT_EQ(0, broker_reply(fd, ev.id, 0x1000 + ev.args[0]));
	}
	for (i = 0; i < 4; i++) {
		ASSERT_EQ(pids[i], waitpid(pids[i], &status, 0));
		EXPECT_TRUE(WIFEXITED(status));
		EXPECT_EQ(0, WEXITSTATUS(status));
	}
	EXPECT_EQ(4, ring->evt_seq);
	EXPECT_EQ(BROKER_FREE, ring->events[0].state);
	unmap_stub();
	close(fd);
}

TEST(broker_regs)
{
	struct broker_event ev;
	struct broker_ring *ring;
	struct broker_regs regs, check, bad;
	struct stub_worker w;
	pthread_t th;
	pid_t pgid;
	int fd;

	ASSERT_EQ(0, map_stub());
	fd = broker_create(2);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);

	memset(&w, 0, sizeof(w));
	w.fd = fd;
	w.args[0] = 0x1234;
	pgid = getpgid(getpid());
	ASSERT_EQ(0, pthread_create(&th, NULL, stub_worker_fn, &w));
	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));

	memset(&regs, 0, sizeof(regs));
	regs.id = ev.id;
	ASSERT_EQ(0, ioctl(fd, BROKER_IOC_GET_REGS, &regs));
	EXPECT_EQ(ev.id, regs.id);
	EXPECT_EQ(AUDIT_ARCH_EXPECTED, regs.arch);
	EXPECT_EQ((uint64_t)__NR_getpid, (uint64_t)regs.nr);
#if defined(__aarch64__)
	EXPECT_EQ(BROKER_MAX_REGS, regs.nr_regs);
	EXPECT_EQ(ev.args[0], regs.regs[0]);
	EXPECT_EQ(ev.sp, regs.regs[31]);
	EXPECT_EQ(ev.ip, regs.regs[32]);
#elif defined(__x86_64__)
	EXPECT_EQ(21, regs.nr_regs);
	EXPECT_EQ(ev.args[0], regs.regs[14]);
	EXPECT_EQ(ev.sp, regs.regs[19]);
	EXPECT_EQ(ev.ip, regs.regs[16]);
#endif

	bad = regs;
	bad.id = ~0ULL;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_GET_REGS, &bad));
	EXPECT_EQ(ENOENT, errno);
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_SET_REGS, &bad));
	EXPECT_EQ(ENOENT, errno);
	bad = regs;
	bad.nr_regs--;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_SET_REGS, &bad));
	EXPECT_EQ(EOPNOTSUPP, errno);
	bad = regs;
	bad.arch ^= 1;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_SET_REGS, &bad));
	EXPECT_EQ(EOPNOTSUPP, errno);
	bad = regs;
	bad.nr = (int64_t)1 << 40;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_SET_REGS, &bad));
	EXPECT_EQ(EINVAL, errno);

	/* Run getpgid() with arg0 set to the current pid. */
	regs.nr = __NR_getpgid;
#if defined(__aarch64__)
	regs.regs[0] = (uint64_t)getpid();
#elif defined(__x86_64__)
	regs.regs[14] = (uint64_t)getpid();
#endif
	ASSERT_EQ(0, ioctl(fd, BROKER_IOC_SET_REGS, &regs));
	check = regs;
	check.nr = 0;
	memset(check.regs, 0, sizeof(check.regs));
	ASSERT_EQ(0, ioctl(fd, BROKER_IOC_GET_REGS, &check));
	EXPECT_EQ((uint64_t)__NR_getpgid, (uint64_t)check.nr);
#if defined(__aarch64__)
	EXPECT_EQ(regs.regs[0], check.regs[0]);
#elif defined(__x86_64__)
	EXPECT_EQ(regs.regs[14], check.regs[14]);
#endif

	EXPECT_EQ(0, broker_reply_flags(fd, ev.id, 0,
					BROKER_REPLY_CONTINUE));
	pthread_join(th, NULL);
	EXPECT_EQ(pgid, w.ret);

	check.id = ev.id;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_GET_REGS, &check));
	EXPECT_EQ(ENOENT, errno);
	unmap_stub();
	close(fd);
}

TEST(broker_addfd_send)
{
	struct broker_ring *ring;
	struct broker_event ev;
	struct broker_addfd addfd, bad;
	int fd, pfd[2], status, ret;
	pid_t pid;

	ASSERT_EQ(0, map_stub());
	ASSERT_EQ(0, pipe(pfd));
	fd = broker_create(2);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		char c = 0;
		long newfd;

		if (arm_broker(fd))
			_exit(10);
		newfd = stub(0, 0, 0, 0, 0, 0);
		disarm_broker();
		if (newfd < 0)
			_exit(11);
		if (!(fcntl((int)newfd, F_GETFD) & FD_CLOEXEC))
			_exit(12);
		if (read((int)newfd, &c, 1) != 1)
			_exit(13);
		if (c != 'Z')
			_exit(14);
		_exit(0);
	}
	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	EXPECT_EQ((uint32_t)pid, ev.pid);

	addfd.id = ev.id;
	addfd.flags = BROKER_ADDFD_FLAG_SEND;
	addfd.srcfd = pfd[0];
	addfd.newfd = 0;
	addfd.newfd_flags = O_CLOEXEC;
	bad = addfd;
	bad.flags |= 0x4;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_ADDFD, &bad));
	EXPECT_EQ(EINVAL, errno);
	bad = addfd;
	bad.newfd_flags = O_NONBLOCK;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_ADDFD, &bad));
	EXPECT_EQ(EINVAL, errno);
	bad = addfd;
	bad.newfd = 5;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_ADDFD, &bad));
	EXPECT_EQ(EINVAL, errno);
	bad = addfd;
	bad.srcfd = 0x7fffffff;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_ADDFD, &bad));
	EXPECT_EQ(EBADF, errno);
	bad = addfd;
	bad.id = ~0ULL;
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_ADDFD, &bad));
	EXPECT_EQ(ENOENT, errno);

	ret = ioctl(fd, BROKER_IOC_ADDFD, &addfd);
	ASSERT_GE(ret, 0);
	EXPECT_EQ(1, write(pfd[1], "Z", 1));
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
	EXPECT_EQ(BROKER_FREE, ring->events[0].state);
	EXPECT_EQ(-1, broker_reply(fd, ev.id, 0));
	EXPECT_EQ(ENOENT, errno);
	EXPECT_EQ(-1, ioctl(fd, BROKER_IOC_ADDFD, &addfd));
	EXPECT_EQ(ENOENT, errno);

	close(pfd[0]);
	close(pfd[1]);
	unmap_stub();
	close(fd);
}

TEST(broker_addfd_setfd)
{
	struct broker_ring *ring;
	struct broker_event ev;
	struct broker_addfd addfd;
	int fd, pfd[2], status, ret;
	pid_t pid;

	ASSERT_EQ(0, map_stub());
	ASSERT_EQ(0, pipe(pfd));
	fd = broker_create(2);
	ASSERT_GE(fd, 0);
	ring = broker_map(fd);
	ASSERT_NE(NULL, ring);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		char c = 0;
		long newfd;

		if (arm_broker(fd))
			_exit(20);
		newfd = stub(0, 0, 0, 0, 0, 0);
		disarm_broker();
		if (newfd != 50)
			_exit(21);
		if (read(50, &c, 1) != 1)
			_exit(22);
		_exit(c == 'Q' ? 0 : 23);
	}
	ASSERT_EQ(0, broker_next_event(fd, ring, &ev, 2000));
	addfd.id = ev.id;
	addfd.flags = BROKER_ADDFD_FLAG_SETFD;
	addfd.srcfd = pfd[0];
	addfd.newfd = 50;
	addfd.newfd_flags = 0;
	ret = ioctl(fd, BROKER_IOC_ADDFD, &addfd);
	ASSERT_EQ(50, ret);
	EXPECT_EQ(BROKER_READY, ring->events[0].state);
	EXPECT_EQ(1, write(pfd[1], "Q", 1));
	EXPECT_EQ(0, broker_reply(fd, ev.id, 50));
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
	EXPECT_EQ(BROKER_FREE, ring->events[0].state);

	close(pfd[0]);
	close(pfd[1]);
	unmap_stub();
	close(fd);
}

TEST_HARNESS_MAIN
