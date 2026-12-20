// SPDX-License-Identifier: MIT
// Linux x86-64, link with -static -pthread -mavx. Run with AMDHV_VCPUS=1
// as well as the default, so the main thread must preempt a busy guest.
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { COUNT = 224, SPINNERS = 20 };
static pthread_t threads[COUNT];
static atomic_int ready, go, spinning, delivered;
static _Thread_local volatile sig_atomic_t seen;
static _Thread_local uint64_t cookie;

static void on_signal(int sig) {
    if (sig == SIGUSR1) {
        __asm__ volatile("vpxor %%ymm15, %%ymm15, %%ymm15" ::: "ymm15");
        seen = 1;
        atomic_fetch_add(&delivered, 1);
    }
}

static void check(int ok, const char *where) {
    if (!ok) {
        fprintf(stderr, "FAIL %s (errno %d)\n", where, errno);
        _exit(1);
    }
}

static void *worker(void *arg) {
    uintptr_t i = (uintptr_t)arg;
    const uint64_t tag = 0x73c5000000000000ULL + i;
    cookie = tag;
    check(!syscall(SYS_arch_prctl, ARCH_SET_GS, &cookie), "ARCH_SET_GS");
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&go)) {
        long rc = syscall(SYS_futex, &go, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
        check(!rc || errno == EAGAIN || errno == EINTR, "futex wait");
    }

    // No syscalls inside the spin. Keep all 256 bits live while the signal
    // handler clobbers YMM15, then check rt_sigreturn and scheduler state.
    uint64_t in[4] = {tag, ~tag, tag + 42, tag ^ 0xcafef00d}, out[4], gs;
    if (i < SPINNERS) {
        __asm__ volatile("vmovdqu %2, %%ymm15\n"
                         "lock incl %1\n"
                         "1: pause\n"
                         "cmpl $0, %3\n"
                         "je 1b\n"
                         "vmovdqu %%ymm15, %0"
                         : "=m"(out), "+m"(spinning) : "m"(in), "m"(seen)
                         : "ymm15", "memory", "cc");
        check(!memcmp(in, out, sizeof(in)), "signal YMM restore");
    }
    for (int n = 0; n < 16; ++n) {
        long tid;
        __asm__ volatile("vmovdqu %3, %%ymm15\n"
                         "syscall\n"
                         "vmovdqu %%ymm15, %1\n"
                         "mov %%gs:0, %2"
                         : "=a"(tid), "=m"(out), "=r"(gs)
                         : "m"(in), "a"((long)SYS_gettid)
                         : "rcx", "r11", "ymm15", "memory", "cc");
        check(tid > 0 && cookie == tag && gs == tag, "tid or FS/GS");
        check(!memcmp(in, out, sizeof(in)), "syscall YMM restore");
    }
    return arg;
}

int main(int argc, char **argv) {
    // Useful while the desktop VM registry only has one slot free.
    const int single_vm = argc == 2 && !strcmp(argv[1], "--single-vm");
    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    check(sigaction(SIGUSR1, &sa, NULL) == 0, "sigaction");
    for (uintptr_t i = 0; i < COUNT; ++i) {
        int e = pthread_create(&threads[i], NULL, worker, (void *)i);
        if (e) {
            fprintf(stderr, "FAIL pthread_create[%lu] = %d\n", (unsigned long)i, e);
            return 1;
        }
    }
    while (atomic_load(&ready) != COUNT) usleep(1000);
    fprintf(stderr, "pthread ready=%d\n", atomic_load(&ready));
    check(!pthread_kill(threads[COUNT-1], SIGUSR1), "kick futex waiter");
    while (!atomic_load(&delivered)) usleep(1000);
    atomic_store(&go, 1);
    long woke = syscall(SYS_futex, &go, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
    check(woke > 0, "futex wake");
    while (atomic_load(&spinning) != SPINNERS) usleep(1000);
    if (!single_vm) {
        pid_t child = syscall(SYS_fork);
        check(child >= 0, "fork with live workers");
        if (!child) _exit(syscall(SYS_gettid) == getpid() ? 42 : 2);
        int status;
        check(waitpid(child, &status, 0) == child && status == (42 << 8), "child pool");
    }
    for (int i = 0; i < SPINNERS; ++i)
        check(!pthread_kill(threads[i], SIGUSR1), "kick spinner");
    for (uintptr_t i = 0; i < COUNT; ++i) {
        void *result;
        check(!pthread_join(threads[i], &result) && result == (void *)i, "pthread_join");
    }
    check(atomic_load(&delivered) == SPINNERS + 1, "signal count");
    printf("PASS pthread=%d futex_woken=%ld busy=%d signals=%d %s FS/GS YMM\n",
           COUNT, woke, SPINNERS, atomic_load(&delivered), single_vm ? "single-VM" : "fork");
    return 0;
}
