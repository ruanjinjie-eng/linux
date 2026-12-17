// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Test that futex_swap() wakes a waiter on one futex and waits on a second
 * futex in a single call.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "futextest.h"
#include "futex2test.h"
#include "kselftest_harness.h"

#define WAITER_TIMEOUT_S	5
#define SWAP_TIMEOUT_MS		5000
#define QUEUE_WAIT_US		50000
#define WAKE_RETRY_US		1000

struct swap_ctx {
	futex_t *uaddr;
	futex_t *uaddr2;
	futex_t val;
	unsigned int flags2;
	int timeout_ms;
	bool wake_back;
	atomic_int waiter_queued;
	atomic_int waiter_ret;
	atomic_int waiter_err;
	atomic_int swap_done;
	long swap_ret;
	int swap_err;
};

static futex_t *map_futex_pair(void)
{
	futex_t *words;

	words = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (words == MAP_FAILED)
		return NULL;
	words[0] = 0;
	words[1] = 0;
	return words;
}

static long long now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void *waiter_fn(void *arg)
{
	struct swap_ctx *ctx = arg;
	struct timespec to = { .tv_sec = WAITER_TIMEOUT_S };
	int opflags = (ctx->flags2 & FUTEX2_PRIVATE) ? FUTEX_PRIVATE_FLAG : 0;
	long ret;

	atomic_store(&ctx->waiter_queued, 1);
	ret = futex_wait(ctx->uaddr, *ctx->uaddr, &to, opflags);
	atomic_store(&ctx->waiter_ret, (int)ret);
	atomic_store(&ctx->waiter_err, ret < 0 ? errno : 0);
	if (ret == 0 && ctx->wake_back) {
		/*
		 * Retry the wake until the swapper finishes: one wake can
		 * land before it queues on uaddr2.
		 */
		while (!atomic_load(&ctx->swap_done)) {
			futex_wake(ctx->uaddr2, 1, opflags);
			usleep(WAKE_RETRY_US);
		}
	}
	return NULL;
}

static void *swapper_fn(void *arg)
{
	struct swap_ctx *ctx = arg;
	struct futex_waitv waiters[2] = {
		{
			.uaddr = (uintptr_t)ctx->uaddr,
			.flags = FUTEX2_SIZE_U32 | ctx->flags2,
		},
		{
			.val = ctx->val,
			.uaddr = (uintptr_t)ctx->uaddr2,
			.flags = FUTEX2_SIZE_U32 | ctx->flags2,
		},
	};
	struct timespec to, *tp = NULL;
	long ret;

	if (ctx->timeout_ms) {
		clock_gettime(CLOCK_MONOTONIC, &to);
		to.tv_sec += ctx->timeout_ms / 1000;
		to.tv_nsec += (ctx->timeout_ms % 1000) * 1000000L;
		if (to.tv_nsec >= 1000000000L) {
			to.tv_sec++;
			to.tv_nsec -= 1000000000L;
		}
		tp = &to;
	}
	ret = futex2_swap(waiters, tp, CLOCK_MONOTONIC);
	ctx->swap_err = ret < 0 ? errno : 0;
	ctx->swap_ret = ret;
	atomic_store(&ctx->swap_done, 1);
	return NULL;
}

static void start_with_waiter(struct __test_metadata *_metadata,
			      struct swap_ctx *ctx, pthread_t *waiter,
			      pthread_t *swapper)
{
	ASSERT_EQ(0, pthread_create(waiter, NULL, waiter_fn, ctx));
	while (!atomic_load(&ctx->waiter_queued))
		usleep(WAKE_RETRY_US);
	/* Give the waiter time to enter the kernel and queue on uaddr. */
	usleep(QUEUE_WAIT_US);
	ASSERT_EQ(0, pthread_create(swapper, NULL, swapper_fn, ctx));
}

static void run_handshake(struct __test_metadata *_metadata,
			  unsigned int flags2, const char *name)
{
	futex_t *words = map_futex_pair();
	pthread_t waiter, swapper;
	struct swap_ctx ctx = {
		.flags2 = flags2,
		.timeout_ms = SWAP_TIMEOUT_MS,
		.wake_back = true,
	};

	ASSERT_NE(NULL, words);
	ctx.uaddr = &words[0];
	ctx.uaddr2 = &words[1];

	start_with_waiter(_metadata, &ctx, &waiter, &swapper);
	pthread_join(swapper, NULL);
	pthread_join(waiter, NULL);

	EXPECT_EQ(0, ctx.swap_ret) TH_LOG("%s: swap returned %ld (%s)",
					  name, ctx.swap_ret,
					  strerror(ctx.swap_err));
	EXPECT_EQ(0, atomic_load(&ctx.waiter_ret))
		TH_LOG("%s: waiter returned %d (%s)", name,
		       atomic_load(&ctx.waiter_ret),
		       strerror(atomic_load(&ctx.waiter_err)));
	munmap((void *)words, 4096);
}

static void run_wouldblock(struct __test_metadata *_metadata,
			   unsigned int flags2, const char *name)
{
	futex_t *words = map_futex_pair();
	pthread_t waiter, swapper;
	struct swap_ctx ctx = {
		.flags2 = flags2,
		.timeout_ms = SWAP_TIMEOUT_MS,
	};

	ASSERT_NE(NULL, words);
	ctx.uaddr = &words[0];
	ctx.uaddr2 = &words[1];
	words[1] = 1;	/* differs from the expected value 0 */
	ctx.val = 0;

	start_with_waiter(_metadata, &ctx, &waiter, &swapper);
	pthread_join(swapper, NULL);
	pthread_join(waiter, NULL);

	EXPECT_EQ(-1, ctx.swap_ret) TH_LOG("%s: swap returned %ld", name,
					   ctx.swap_ret);
	EXPECT_EQ(EWOULDBLOCK, ctx.swap_err)
		TH_LOG("%s: errno is %d (%s)", name, ctx.swap_err,
		       strerror(ctx.swap_err));
	/* The wake half runs before the value check. */
	EXPECT_EQ(0, atomic_load(&ctx.waiter_ret))
		TH_LOG("%s: waiter returned %d (%s)", name,
		       atomic_load(&ctx.waiter_ret),
		       strerror(atomic_load(&ctx.waiter_err)));
	munmap((void *)words, 4096);
}

/*
 * The two entries may name the same futex: wake a waiter there, then sleep
 * on the same word until the woken waiter wakes it back.
 */
TEST(same_futex)
{
	futex_t *words = map_futex_pair();
	pthread_t waiter, swapper;
	struct swap_ctx ctx = {
		.flags2 = FUTEX2_PRIVATE,
		.timeout_ms = SWAP_TIMEOUT_MS,
		.wake_back = true,
	};

	ASSERT_NE(NULL, words);
	ctx.uaddr = &words[0];
	ctx.uaddr2 = &words[0];

	start_with_waiter(_metadata, &ctx, &waiter, &swapper);
	pthread_join(swapper, NULL);
	pthread_join(waiter, NULL);

	EXPECT_EQ(0, ctx.swap_ret) TH_LOG("same: swap returned %ld (%s)",
					  ctx.swap_ret, strerror(ctx.swap_err));
	EXPECT_EQ(0, atomic_load(&ctx.waiter_ret))
		TH_LOG("same: waiter returned %d (%s)",
		       atomic_load(&ctx.waiter_ret),
		       strerror(atomic_load(&ctx.waiter_err)));
	munmap((void *)words, 4096);
}

TEST(no_waiter)
{
	futex_t *words = map_futex_pair();
	pthread_t swapper;
	struct swap_ctx ctx = {
		.flags2 = FUTEX2_PRIVATE,
		.timeout_ms = SWAP_TIMEOUT_MS,
	};
	long long deadline;

	ASSERT_NE(NULL, words);
	ctx.uaddr = &words[0];
	ctx.uaddr2 = &words[1];
	ctx.val = 0;

	ASSERT_EQ(0, pthread_create(&swapper, NULL, swapper_fn, &ctx));

	/*
	 * Retry the wake until the swap finishes; there is no waiter on
	 * uaddr, so the swap only sleeps on uaddr2.
	 */
	deadline = now_ns() + (long long)(WAITER_TIMEOUT_S + 1) * 1000000000LL;
	while (!atomic_load(&ctx.swap_done) && now_ns() < deadline) {
		futex_wake(ctx.uaddr2, 1, FUTEX_PRIVATE_FLAG);
		usleep(WAKE_RETRY_US);
	}
	pthread_join(swapper, NULL);

	EXPECT_EQ(0, ctx.swap_ret) TH_LOG("swap returned %ld (%s)",
					  ctx.swap_ret, strerror(ctx.swap_err));
	munmap((void *)words, 4096);
}

TEST(private_handshake)
{
	run_handshake(_metadata, FUTEX2_PRIVATE, "private");
}

TEST(shared_handshake)
{
	run_handshake(_metadata, 0, "shared");
}

TEST(private_wouldblock)
{
	run_wouldblock(_metadata, FUTEX2_PRIVATE, "private");
}

TEST(shared_wouldblock)
{
	run_wouldblock(_metadata, 0, "shared");
}

TEST(timeout)
{
	futex_t *words = map_futex_pair();
	pthread_t swapper;
	struct swap_ctx ctx = {
		.flags2 = FUTEX2_PRIVATE,
		.timeout_ms = 100,
	};
	long long t0, t1;

	ASSERT_NE(NULL, words);
	ctx.uaddr = &words[0];
	ctx.uaddr2 = &words[1];
	ctx.val = 0;

	t0 = now_ns();
	ASSERT_EQ(0, pthread_create(&swapper, NULL, swapper_fn, &ctx));
	pthread_join(swapper, NULL);
	t1 = now_ns();

	EXPECT_EQ(-1, ctx.swap_ret) TH_LOG("swap returned %ld", ctx.swap_ret);
	EXPECT_EQ(ETIMEDOUT, ctx.swap_err) TH_LOG("errno is %d (%s)",
						  ctx.swap_err,
						  strerror(ctx.swap_err));
	EXPECT_GT(t1 - t0, 80000000LL) TH_LOG("elapsed %lld ns", t1 - t0);
	EXPECT_LT(t1 - t0, 2000000000LL) TH_LOG("elapsed %lld ns", t1 - t0);
	munmap((void *)words, 4096);
}

static void sigusr1_handler(int sig)
{
	(void)sig;
}

TEST(eintr)
{
	futex_t *words = map_futex_pair();
	struct sigaction sa = { .sa_handler = sigusr1_handler };
	struct sigaction old;
	pthread_t swapper;
	struct swap_ctx ctx = {
		.flags2 = FUTEX2_PRIVATE,
		.timeout_ms = SWAP_TIMEOUT_MS,
	};
	long long deadline;

	ASSERT_NE(NULL, words);
	ctx.uaddr = &words[0];
	ctx.uaddr2 = &words[1];
	ctx.val = 0;

	ASSERT_EQ(0, sigaction(SIGUSR1, &sa, &old));
	ASSERT_EQ(0, pthread_create(&swapper, NULL, swapper_fn, &ctx));

	/* Keep signalling until the swap is interrupted in its wait. */
	deadline = now_ns() + (long long)WAITER_TIMEOUT_S * 1000000000LL;
	while (!atomic_load(&ctx.swap_done) && now_ns() < deadline) {
		pthread_kill(swapper, SIGUSR1);
		usleep(10000);
	}
	pthread_join(swapper, NULL);
	sigaction(SIGUSR1, &old, NULL);

	EXPECT_EQ(-1, ctx.swap_ret) TH_LOG("swap returned %ld", ctx.swap_ret);
	EXPECT_EQ(EINTR, ctx.swap_err) TH_LOG("errno is %d (%s)",
					      ctx.swap_err,
					      strerror(ctx.swap_err));
	munmap((void *)words, 4096);
}

TEST_HARNESS_MAIN
