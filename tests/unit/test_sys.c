/* SPDX-License-Identifier: Apache-2.0 */
/* The transports' threading layer (src/transport/sys.h). */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DARWIN_C_SOURCE
#endif

#include "sys.h"
#include "utest.h"

UTEST(sys, timed_wait_times_out)
{
    kamak__mutex mu;
    kamak__cond cv;
    kamak__mutex_init(&mu);
    kamak__cond_init(&cv);
#if defined(__linux__)
    /* A wall-clock step must not stretch the wait. */
    EXPECT_TRUE(cv.clock == CLOCK_MONOTONIC);
#endif
    kamak__mutex_lock(&mu);
    uint64_t start = kamak__mono_ms();
    uint64_t now = start;
    /* Spurious wake-ups are allowed: wait until 50 ms have passed. */
    int waits = 0;
    while (now - start < 50) {
        waits++;
        kamak__cond_timedwait(&cv, &mu, (uint32_t)(50 - (now - start)));
        now = kamak__mono_ms();
    }
    kamak__mutex_unlock(&mu);
    EXPECT_GE(now - start, (uint64_t)50);
    EXPECT_LT(now - start, (uint64_t)5000);
    EXPECT_LE(waits, 20); /* it waits, rather than return at once */
    kamak__cond_dispose(&cv);
    kamak__mutex_dispose(&mu);
}

#if !defined(_WIN32) && !defined(__APPLE__)
#  include <pthread.h>
#  include <signal.h>

UTEST(sys, a_sigpipe_between_block_and_restore_is_taken)
{
    kamak__sigpipe sp;
    kamak__os_sigpipe_block(&sp);
    EXPECT_FALSE(sp.blocked);
    EXPECT_EQ(0, pthread_kill(pthread_self(), SIGPIPE)); /* as a write to a closed socket does */
    kamak__os_sigpipe_restore(&sp);                      /* would end the process otherwise */
    sigset_t set;
    ASSERT_EQ(0, pthread_sigmask(SIG_BLOCK, NULL, &set));
    EXPECT_EQ(0, sigismember(&set, SIGPIPE));

    /* An application that blocks it, with one pending: both stay as they were. */
    sigset_t one;
    sigemptyset(&one);
    sigaddset(&one, SIGPIPE);
    ASSERT_EQ(0, pthread_sigmask(SIG_BLOCK, &one, &set));
    EXPECT_EQ(0, pthread_kill(pthread_self(), SIGPIPE));
    kamak__os_sigpipe_block(&sp);
    EXPECT_TRUE(sp.blocked && sp.pending);
    kamak__os_sigpipe_restore(&sp);
    sigset_t pending;
    ASSERT_EQ(0, sigpending(&pending));
    EXPECT_EQ(1, sigismember(&pending, SIGPIPE));
    int sig = 0;
    EXPECT_EQ(0, sigwait(&one, &sig));
    ASSERT_EQ(0, pthread_sigmask(SIG_SETMASK, &set, NULL));
}
#endif
