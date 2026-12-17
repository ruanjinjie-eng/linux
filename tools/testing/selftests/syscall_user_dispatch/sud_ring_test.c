// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test PR_SYS_DISPATCH_RING: a syscall outside the bypass range is
 * published into a shared ring page and parked until a supervisor
 * writes the result, instead of raising SIGSYS.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "kselftest_harness.h"

#ifndef PR_SET_SYSCALL_USER_DISPATCH
# define PR_SET_SYSCALL_USER_DISPATCH	59
# define PR_SYS_DISPATCH_OFF		0
# define PR_SYS_DISPATCH_EXCLUSIVE_ON	1
# define PR_SYS_DISPATCH_INCLUSIVE_ON	2
#endif
#ifndef PR_SYS_DISPATCH_RING
# define PR_SYS_DISPATCH_RING		4
#endif

#if !defined(SYS_futex) && defined(SYS_futex_time64)
# define SYS_futex SYS_futex_time64
#endif

struct sud_ring_event {
	uint64_t scno;
	uint64_t args[6];
	uint64_t ip;
	int64_t result;
};

struct sud_ring {
	uint32_t evt_seq;
	uint32_t rpl_seq;
	struct sud_ring_event event;
};

/*
 * Tiny syscall stub copied into an executable page outside the bypass
 * range. It issues __NR_getpid with the six arguments left in place.
 */
#if defined(__x86_64__)
asm(
".pushsection .rodata\n"
".global ring_syscall_template_start\n"
".global ring_syscall_template_end\n"
"ring_syscall_template_start:\n"
"	mov %rcx, %r10\n"
"	mov $39, %eax\n"
"	syscall\n"
"	ret\n"
"ring_syscall_template_end:\n"
".popsection\n");
#define HAVE_RING_STUB 1
#elif defined(__aarch64__)
asm(
".pushsection .rodata\n"
".global ring_syscall_template_start\n"
".global ring_syscall_template_end\n"
"ring_syscall_template_start:\n"
"	mov x8, #172\n"
"	svc #0\n"
"	ret\n"
"ring_syscall_template_end:\n"
".popsection\n");
#define HAVE_RING_STUB 1
#endif

#ifdef HAVE_RING_STUB
extern const char ring_syscall_template_start[];
extern const char ring_syscall_template_end[];

typedef long (*ring_syscall_fn)(long, long, long, long, long, long);

static ring_syscall_fn map_syscall_stub(unsigned long *addr)
{
	const char *start = ring_syscall_template_start;
	size_t len = ring_syscall_template_end - start;
	void *p;

	p = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return NULL;
	memcpy(p, start, len);
	__builtin___clear_cache(p, (char *)p + 4096);
	*addr = (unsigned long)p;
	return (ring_syscall_fn)p;
}
#endif

static struct sud_ring *map_ring(void)
{
	struct sud_ring *ring;

	ring = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (ring == MAP_FAILED)
		return NULL;
	memset(ring, 0, 4096);
	return ring;
}

/*
 * Find the executable mapping containing both addr1 and addr2; the
 * dispatcher bypass range covers it while the stub page is dispatched.
 */
static int find_text_range(unsigned long addr1, unsigned long addr2,
			   unsigned long *start, unsigned long *len)
{
	FILE *f;
	char line[512];
	int found = 0;

	f = fopen("/proc/self/maps", "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		unsigned long s, e;
		char perms[8];

		if (sscanf(line, "%lx-%lx %7s", &s, &e, perms) != 3)
			continue;
		if (perms[2] != 'x')
			continue;
		if (addr1 >= s && addr1 < e && addr2 >= s && addr2 < e) {
			*start = s;
			*len = e - s;
			found = 1;
			break;
		}
	}
	fclose(f);
	return found ? 0 : -1;
}

static int futex_wait_shared(uint32_t *uaddr, uint32_t val,
			     const struct timespec *timeout)
{
	return syscall(SYS_futex, uaddr, FUTEX_WAIT, val, timeout, NULL, 0);
}

static int futex_wake_shared(uint32_t *uaddr, int nr)
{
	return syscall(SYS_futex, uaddr, FUTEX_WAKE, nr, NULL, NULL, 0);
}

struct sup_ctx {
	struct sud_ring *ring;
	atomic_int stop;
	atomic_int abort_mode;
	atomic_int signals_sent;
	pid_t target_tid;
	long reply;
	int handled;
	struct sud_ring_event event;
};

static void *ring_supervisor(void *arg)
{
	struct sup_ctx *s = arg;
	uint32_t last = 0;

	while (!atomic_load_explicit(&s->stop, memory_order_acquire)) {
		struct sud_ring *ring = s->ring;
		uint32_t cur = __atomic_load_n(&ring->evt_seq,
					       __ATOMIC_ACQUIRE);

		if (cur == last) {
			struct timespec to = { .tv_nsec = 100000000 };
			struct timespec *tp = &to;

			futex_wait_shared(&ring->evt_seq, last, tp);
			continue;
		}

		s->event = ring->event;
		if (atomic_load_explicit(&s->abort_mode,
					 memory_order_relaxed)) {
			atomic_store(&s->signals_sent, 1);
			syscall(SYS_tgkill, getpid(), s->target_tid,
				SIGUSR1);
		} else {
			ring->event.result = s->reply;
			__atomic_store_n(&ring->rpl_seq, ring->rpl_seq + 1,
					 __ATOMIC_RELEASE);
			futex_wake_shared(&ring->rpl_seq, 1);
		}
		last = cur;
		s->handled++;
	}
	return NULL;
}

#ifdef HAVE_RING_STUB
struct ring_env {
	struct sud_ring *ring;
	ring_syscall_fn stub;
	unsigned long stub_addr;
	unsigned long range_start;
	unsigned long range_len;
	struct sup_ctx sup;
	pthread_t sup_thread;
};

static void ring_env_destroy(struct ring_env *env)
{
	atomic_store(&env->sup.stop, 1);
	pthread_join(env->sup_thread, NULL);
	munmap(env->ring, 4096);
	munmap((void *)env->stub_addr, 4096);
}

static void ring_env_setup(struct __test_metadata *_metadata,
			   struct ring_env *env, long reply, bool abort_mode)
{
	unsigned long addr1 = (unsigned long)&syscall;
	unsigned long addr2 = (unsigned long)&prctl;

	memset(env, 0, sizeof(*env));
	env->sup.reply = reply;
	atomic_store(&env->sup.abort_mode, abort_mode);
	env->sup.target_tid = syscall(SYS_gettid);

	ASSERT_EQ(0, find_text_range(addr1, addr2, &env->range_start,
				     &env->range_len))
		TH_LOG("syscall and prctl not in one executable mapping");

	env->stub = map_syscall_stub(&env->stub_addr);
	ASSERT_NE(NULL, env->stub) TH_LOG("failed to map syscall stub");
	if (env->stub_addr >= env->range_start &&
	    env->stub_addr < env->range_start + env->range_len)
		SKIP(return, "syscall stub overlaps the bypass range");

	env->ring = map_ring();
	ASSERT_NE(NULL, env->ring) TH_LOG("failed to map ring page");
	env->sup.ring = env->ring;

	ASSERT_EQ(0, pthread_create(&env->sup_thread, NULL,
				    ring_supervisor, &env->sup));
}

static void ring_env_arm(struct __test_metadata *_metadata,
			 struct ring_env *env)
{
	int ret;

	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_RING,
		    env->range_start, env->range_len, env->ring);
	ASSERT_EQ(0, ret) TH_LOG("PR_SYS_DISPATCH_RING failed: %s",
				 strerror(errno));
}
#endif

TEST(ring_prctl_invalid)
{
	struct sud_ring *ring = map_ring();
	struct sud_ring *ro;
	int ret;

	ASSERT_NE(NULL, ring) TH_LOG("failed to map ring page");

	/* Bypass range wraps around. */
	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_RING,
		    -1UL, 2, ring);
	EXPECT_EQ(-1, ret);
	EXPECT_EQ(EINVAL, errno);

	/* Unmapped ring pointer. */
	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_RING,
		    0, 0, (void *)-1);
	EXPECT_EQ(-1, ret);
	EXPECT_EQ(EFAULT, errno);

	/* NULL ring pointer. */
	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_RING,
		    0, 0, NULL);
	EXPECT_EQ(-1, ret);
	EXPECT_EQ(EFAULT, errno);

	/* Read-only ring page. */
	ro = mmap(NULL, 4096, PROT_READ, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(MAP_FAILED, ro);
	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_RING,
		    0, 0, ro);
	EXPECT_EQ(-1, ret);
	EXPECT_EQ(EFAULT, errno);
	munmap(ro, 4096);
	munmap(ring, 4096);
}

TEST(ring_dispatch)
{
#ifndef HAVE_RING_STUB
	SKIP(return, "unsupported architecture");
#else
	struct ring_env env;
	long args[6] = {
		0x11111111L, 0x22222222L, 0x33333333L,
		0x44444444L, 0x55555555L, 0x66666666L,
	};
	long ret;
	int i;

	ring_env_setup(_metadata, &env, 0x12345678L, false);
	ring_env_arm(_metadata, &env);

	ret = env.stub(args[0], args[1], args[2], args[3], args[4], args[5]);
	prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_OFF, 0, 0, NULL);
	ring_env_destroy(&env);

	EXPECT_EQ(0x12345678L, ret);
	EXPECT_EQ(1, env.sup.handled);
	EXPECT_EQ((uint64_t)__NR_getpid, env.sup.event.scno);
	for (i = 0; i < 6; i++)
		EXPECT_EQ((uint64_t)args[i], env.sup.event.args[i]);
	EXPECT_GE(env.sup.event.ip, env.stub_addr);
	EXPECT_LT(env.sup.event.ip, env.stub_addr + 4096);
#endif
}

TEST(ring_bypass_range)
{
#ifndef HAVE_RING_STUB
	SKIP(return, "unsupported architecture");
#else
	struct ring_env env;
	long expected = getpid();
	unsigned long start, len;
	long ret;

	ring_env_setup(_metadata, &env, 0x12345678L, false);
	start = env.range_start;
	len = env.range_len;
	if (env.stub_addr < start) {
		len += start - env.stub_addr;
		start = env.stub_addr;
	} else if (env.stub_addr >= start + len) {
		len = env.stub_addr + 4096 - start;
	}
	env.range_start = start;
	env.range_len = len;

	ring_env_arm(_metadata, &env);
	ret = env.stub(0, 0, 0, 0, 0, 0);
	prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_OFF, 0, 0, NULL);
	ring_env_destroy(&env);

	/* The stub is inside the bypass range, so the real syscall ran. */
	EXPECT_EQ(expected, ret);
	EXPECT_EQ(0, env.sup.handled);
#endif
}

static void sigusr1_handler(int sig)
{
	(void)sig;
}

TEST(ring_signal_abort)
{
#ifndef HAVE_RING_STUB
	SKIP(return, "unsupported architecture");
#else
	struct ring_env env;
	struct sigaction sa = { .sa_handler = sigusr1_handler };
	struct sigaction old;
	long ret;

	ASSERT_EQ(0, sigaction(SIGUSR1, &sa, &old));
	ring_env_setup(_metadata, &env, 0, true);
	ring_env_arm(_metadata, &env);

	ret = env.stub(0, 0, 0, 0, 0, 0);
	prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_OFF, 0, 0, NULL);
	ring_env_destroy(&env);
	sigaction(SIGUSR1, &old, NULL);

	/* A pending signal aborts the parked dispatch with -EINTR. */
	EXPECT_EQ(-EINTR, ret);
	EXPECT_EQ(1, env.sup.handled);
	EXPECT_EQ(1, atomic_load(&env.sup.signals_sent));
#endif
}

TEST_HARNESS_MAIN
