// SPDX-License-Identifier: MIT
// Static Linux x86-64 guest. Measure actual SYSCALL instructions, not libc/vDSO.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts)) abort();
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static atomic_int turn;
enum { N = 20000, ROUNDS = 3000 };

static void *pingpong(void *arg) {
    int me = arg != NULL;
    for (int n = 0; n < ROUNDS; ++n) {
        while (atomic_load(&turn) != me)
            if (syscall(SYS_futex, &turn, FUTEX_WAIT_PRIVATE, !me, NULL, NULL, 0)
                    && errno != EAGAIN && errno != EINTR) abort();
        atomic_store(&turn, !me);
        if (syscall(SYS_futex, &turn, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0) < 0) abort();
    }
    return NULL;
}

#define BENCH(label, bad) do { \
    uint64_t begin = now_ns(); \
    for (int i = 0; i < N; ++i) if (bad) abort(); \
    printf("%s %.3f us/call\n", label, (now_ns() - begin) / (1000.0 * N)); \
} while (0)

int main(void) {
    long tid = syscall(SYS_gettid);
    uint64_t start = now_ns();
    BENCH("gettid", syscall(SYS_gettid) != tid);
    BENCH("clock_gettime", now_ns() < start);
    BENCH("futex_wake", syscall(SYS_futex, &turn, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0) != 0);
    BENCH("sched_yield", syscall(SYS_sched_yield) != 0);
    BENCH("futex_miss", syscall(SYS_futex, &turn, FUTEX_WAIT_PRIVATE, 1, NULL, NULL, 0) != -1 || errno != EAGAIN);
    pthread_t th;
    start = now_ns();
    if (pthread_create(&th, NULL, pingpong, &start)) abort();
    pingpong(NULL);
    if (pthread_join(th, NULL) || atomic_load(&turn)) abort();
    printf("pingpong %.3f us/roundtrip\n", (now_ns() - start) / (1000.0 * ROUNDS));
    return 0;
}
