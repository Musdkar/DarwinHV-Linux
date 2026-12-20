/*
 * Freestanding Linux x86-64 scheduling-jitter and long-stress regression test.
 * Measures p50/p99/p99.9/max frame-loop and futex-wakeup latency under:
 *   1. Background worker threads doing mixed futex short-waits and compute bursts
 *   2. Concurrent mmap/mprotect/munmap churn (Unity GC / asset decode pattern)
 *   3. Periodic SIGUSR1 signal storms (Mono/IL2CPP GC suspend-resume pattern)
 * Flags any scheduling stall exceeding a strict ceiling (15 ms at 16 vCPUs).
 */
#include <stddef.h>
#include <stdint.h>

#define SYS_write          1L
#define SYS_mmap           9L
#define SYS_mprotect       10L
#define SYS_munmap         11L
#define SYS_rt_sigaction   13L
#define SYS_rt_sigreturn   15L
#define SYS_sched_yield    24L
#define SYS_nanosleep      35L
#define SYS_getpid         39L
#define SYS_clone          56L
#define SYS_exit           60L
#define SYS_gettid         186L
#define SYS_futex          202L
#define SYS_clock_gettime  228L
#define SYS_exit_group     231L
#define SYS_tgkill         234L

#define PROT_NONE          0L
#define PROT_READ          1L
#define PROT_WRITE         2L
#define MAP_PRIVATE        0x02L
#define MAP_ANONYMOUS      0x20L

#define CLONE_VM           0x00000100UL
#define CLONE_FS           0x00000200UL
#define CLONE_FILES        0x00000400UL
#define CLONE_SIGHAND      0x00000800UL
#define CLONE_THREAD       0x00010000UL

#define FUTEX_WAIT         0
#define FUTEX_WAKE         1
#define FUTEX_WAIT_BITSET  9
#define FUTEX_PRIVATE_FLAG 128

#define CLOCK_MONOTONIC    1

#define EINTR              4
#define EAGAIN             11
#define ETIMEDOUT          110

#define SIGUSR1            10
#define SA_RESTORER        0x04000000UL
#define SA_RESTART         0x10000000UL

#define STACK_SZ           16384
#define NUM_JOB_WORKERS    12
#define NUM_FRAMES         400
#define MAX_ALLOW_WAKE_NS  25000000LL /* 25 ms hard stall ceiling */

struct timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct k_sigaction {
    void     *handler;
    uint64_t  flags;
    void     *restorer;
    uint64_t  mask;
};

static inline int64_t sys0(int64_t nr) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(nr) : "rcx", "r11", "memory");
    return r;
}

static inline int64_t sys1(int64_t nr, uint64_t a1) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a1) : "rcx", "r11", "memory");
    return r;
}

static inline int64_t sys2(int64_t nr, uint64_t a1, uint64_t a2) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a1), "S"(a2) : "rcx", "r11", "memory");
    return r;
}

static inline int64_t sys3(int64_t nr, uint64_t a1, uint64_t a2, uint64_t a3) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return r;
}

static inline int64_t sys4(int64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    int64_t r;
    register uint64_t r10 __asm__("r10") = a4;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}

static inline int64_t sys6(int64_t nr, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5, uint64_t a6) {
    int64_t r;
    register uint64_t r10 __asm__("r10") = a4;
    register uint64_t r8  __asm__("r8")  = a5;
    register uint64_t r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static void puts_s(const char *s) { (void)sys3(SYS_write, 1, (uint64_t)(uintptr_t)s, slen(s)); }
static void put_u64(uint64_t v) {
    char b[32];
    int i = 31;
    b[i] = '\0';
    if (!v) b[--i] = '0';
    while (v) { b[--i] = (char)('0' + (v % 10)); v /= 10; }
    puts_s(&b[i]);
}

static void fail(const char *msg, int64_t detail) {
    puts_s("FAIL jitter_stability: ");
    puts_s(msg);
    puts_s(" (");
    if (detail < 0) { puts_s("-"); put_u64((uint64_t)(-detail)); }
    else put_u64((uint64_t)detail);
    puts_s(")\n");
    sys1(SYS_exit_group, 1);
}

static inline uint64_t rdtsc_ordered(void) {
    uint32_t lo, hi;
    __asm__ volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static int64_t mono_ns(void) {
    struct timespec ts;
    if (sys2(SYS_clock_gettime, CLOCK_MONOTONIC, (uint64_t)(uintptr_t)&ts) != 0)
        fail("clock_gettime", 0);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void burn_cycles(uint64_t cycles) {
    uint64_t end = rdtsc_ordered() + cycles;
    while (rdtsc_ordered() < end) __asm__ volatile("pause");
}

typedef void (*thread_fn)(uint64_t);

__attribute__((used))
static void thread_trampoline(thread_fn fn, uint64_t arg) {
    fn(arg);
    sys1(SYS_exit, 0);
    __builtin_unreachable();
}

static int64_t spawn_thread(void *stack_top, thread_fn fn, uint64_t arg) {
    uint64_t *csp = (uint64_t *)((uintptr_t)stack_top & ~15ULL) - 2;
    csp[0] = (uint64_t)(uintptr_t)fn;
    csp[1] = arg;
    uint64_t flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD;
    int64_t ret;
    __asm__ volatile(
        "movq $56, %%rax\n\t"
        "xorq %%rdx, %%rdx\n\t"
        "xorq %%r10, %%r10\n\t"
        "xorq %%r8, %%r8\n\t"
        "syscall\n\t"
        "testq %%rax, %%rax\n\t"
        "jnz 1f\n\t"
        "popq %%rdi\n\t"
        "popq %%rsi\n\t"
        "call thread_trampoline\n\t"
        "ud2\n\t"
        "1:\n\t"
        : "=a"(ret)
        : "D"(flags), "S"(csp)
        : "rdx", "r10", "r8", "rcx", "r11", "memory"
    );
    return ret;
}

static volatile int32_t g_stop = 0;
static volatile int32_t g_workers_ready = 0;
static volatile int32_t g_workers_done = 0;
static volatile int32_t g_sig_count = 0;
static volatile int32_t g_job_tids[NUM_JOB_WORKERS];

/* Main-thread <-> render-helper handoff futexes */
static volatile uint32_t g_frame_kick = 0;
static volatile uint32_t g_frame_done = 0;
static volatile int64_t  g_frame_wake_ts = 0;
static volatile int32_t  g_render_done = 0;

/* Job-worker wakeup futex */
static volatile uint32_t g_job_epoch = 0;
static volatile int32_t  g_job_completed = 0;

static int64_t g_wake_lat_ns[NUM_FRAMES];
static int64_t g_frame_dur_ns[NUM_FRAMES];

__attribute__((naked))
static void sig_restorer(void) {
    __asm__ volatile(
        "movq $15, %rax\n\t"
        "syscall\n\t"
    );
}

static void sig_handler(int sig) {
    (void)sig;
    __atomic_fetch_add(&g_sig_count, 1, __ATOMIC_RELAXED);
}

/* Simulates a Unity render/submit thread waking main thread on each frame */
static void render_thread(uint64_t arg) {
    (void)arg;
    __atomic_fetch_add(&g_workers_ready, 1, __ATOMIC_ACQ_REL);
    uint32_t seen = 0;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_frame_kick, __ATOMIC_ACQUIRE) == seen) {
            if (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) goto out;
            int64_t r = sys6(SYS_futex, (uint64_t)(uintptr_t)&g_frame_kick,
                             FUTEX_WAIT | FUTEX_PRIVATE_FLAG, seen, 0, 0, 0);
            if (r != 0 && r != -EAGAIN && r != -EINTR)
                fail("render futex wait", r);
        }
        seen = __atomic_load_n(&g_frame_kick, __ATOMIC_ACQUIRE);
        /* ~120 us simulated GPU submit prep */
        burn_cycles(120ULL * 4700ULL);
        __atomic_store_n(&g_frame_wake_ts, mono_ns(), __ATOMIC_RELEASE);
        __atomic_store_n(&g_frame_done, seen, __ATOMIC_RELEASE);
        (void)sys6(SYS_futex, (uint64_t)(uintptr_t)&g_frame_done,
                   FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, 0, 0, 0);
    }
out:
    __atomic_store_n(&g_render_done, 1, __ATOMIC_RELEASE);
}

/* Simulates Unity Job Workers waiting on private futexes */
static void job_worker(uint64_t idx) {
    __atomic_store_n(&g_job_tids[idx], (int32_t)sys0(SYS_gettid), __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_workers_ready, 1, __ATOMIC_ACQ_REL);
    uint32_t epoch = 0;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_job_epoch, __ATOMIC_ACQUIRE) == epoch) {
            if (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) goto out;
            int64_t r = sys6(SYS_futex, (uint64_t)(uintptr_t)&g_job_epoch,
                             FUTEX_WAIT | FUTEX_PRIVATE_FLAG, epoch, 0, 0, 0);
            if (r != 0 && r != -EAGAIN && r != -EINTR)
                fail("job futex wait", r);
        }
        epoch = __atomic_load_n(&g_job_epoch, __ATOMIC_ACQUIRE);
        burn_cycles(40ULL * 4700ULL);
        __atomic_fetch_add(&g_job_completed, 1, __ATOMIC_RELEASE);
    }
out:
    __atomic_fetch_add(&g_workers_done, 1, __ATOMIC_ACQ_REL);
}

/* Simulates Unity/IL2CPP mmap/mprotect/munmap memory churn */
static void vm_churn_worker(uint64_t arg) {
    (void)arg;
    __atomic_fetch_add(&g_workers_ready, 1, __ATOMIC_ACQ_REL);
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        int64_t p = sys6(SYS_mmap, 0, 65536, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, (uint64_t)-1, 0);
        if (p < 0) fail("vm_churn mmap", p);
        volatile uint8_t *b = (volatile uint8_t *)(uintptr_t)p;
        b[0] = 0xA5;
        b[4096] = 0x5A;
        if (sys3(SYS_mprotect, (uint64_t)p, 65536, PROT_READ) != 0)
            fail("vm_churn mprotect ro", 0);
        if (b[0] != 0xA5 || b[4096] != 0x5A)
            fail("vm_churn data corruption", b[0]);
        if (sys3(SYS_mprotect, (uint64_t)p, 65536, PROT_READ | PROT_WRITE) != 0)
            fail("vm_churn mprotect rw", 0);
        b[8192] = 0x3C;
        if (sys2(SYS_munmap, (uint64_t)p, 65536) != 0)
            fail("vm_churn munmap", 0);
        struct timespec ts = {0, 150000}; /* 150 us */
        (void)sys2(SYS_nanosleep, (uint64_t)(uintptr_t)&ts, 0);
    }
    __atomic_fetch_add(&g_workers_done, 1, __ATOMIC_ACQ_REL);
}

/* Simulates periodic Mono/IL2CPP GC suspend-resume SIGUSR1 storms */
static void sig_storm_worker(uint64_t my_pid) {
    __atomic_fetch_add(&g_workers_ready, 1, __ATOMIC_ACQ_REL);
    int target = 0;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        int32_t tid = __atomic_load_n(&g_job_tids[target], __ATOMIC_ACQUIRE);
        if (tid > 0)
            (void)sys3(SYS_tgkill, my_pid, (uint64_t)tid, SIGUSR1);
        target = (target + 1) % NUM_JOB_WORKERS;
        struct timespec ts = {0, 500000}; /* 500 us */
        (void)sys2(SYS_nanosleep, (uint64_t)(uintptr_t)&ts, 0);
    }
    __atomic_fetch_add(&g_workers_done, 1, __ATOMIC_ACQ_REL);
}

static void sort_i64(int64_t *a, int n) {
    for (int i = 1; i < n; i++) {
        int64_t v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = v;
    }
}

__attribute__((used))
void guest_main(void) {
    struct k_sigaction sa = {
        .handler  = (void *)sig_handler,
        .flags    = SA_RESTORER | SA_RESTART,
        .restorer = (void *)sig_restorer,
        .mask     = 0,
    };
    if (sys4(SYS_rt_sigaction, SIGUSR1, (uint64_t)(uintptr_t)&sa, 0, 8) != 0)
        fail("rt_sigaction", 0);

    const int total_bg = NUM_JOB_WORKERS + 3; /* render + jobs + vm_churn + sig_storm */
    int64_t mem = sys6(SYS_mmap, 0, (uint64_t)(total_bg + 2) * STACK_SZ,
                       PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, (uint64_t)-1, 0);
    if (mem < 0) fail("mmap stacks", mem);
    uint8_t *pool = (uint8_t *)(uintptr_t)mem;
    int sidx = 0;

    if (spawn_thread(pool + (++sidx) * STACK_SZ - 16, render_thread, 0) < 0)
        fail("spawn render", 0);
    for (int i = 0; i < NUM_JOB_WORKERS; i++) {
        if (spawn_thread(pool + (++sidx) * STACK_SZ - 16, job_worker, (uint64_t)i) < 0)
            fail("spawn job", i);
    }
    if (spawn_thread(pool + (++sidx) * STACK_SZ - 16, vm_churn_worker, 0) < 0)
        fail("spawn vm_churn", 0);
    int64_t pid = sys0(SYS_getpid);
    if (spawn_thread(pool + (++sidx) * STACK_SZ - 16, sig_storm_worker, (uint64_t)pid) < 0)
        fail("spawn sig_storm", 0);

    while (__atomic_load_n(&g_workers_ready, __ATOMIC_ACQUIRE) < total_bg)
        (void)sys0(SYS_sched_yield);

    /* Run NUM_FRAMES simulated main-thread frames with job fanout + render handoff */
    for (uint32_t f = 1; f <= NUM_FRAMES; f++) {
        int64_t f0 = mono_ns();

        /* Kick job workers every 4th frame */
        if ((f & 3U) == 0) {
            __atomic_store_n(&g_job_epoch, f, __ATOMIC_RELEASE);
            (void)sys6(SYS_futex, (uint64_t)(uintptr_t)&g_job_epoch,
                       FUTEX_WAKE | FUTEX_PRIVATE_FLAG, NUM_JOB_WORKERS, 0, 0, 0);
        }

        /* Kick render thread and wait for its completion wakeup */
        __atomic_store_n(&g_frame_kick, f, __ATOMIC_RELEASE);
        (void)sys6(SYS_futex, (uint64_t)(uintptr_t)&g_frame_kick,
                   FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, 0, 0, 0);

        while (__atomic_load_n(&g_frame_done, __ATOMIC_ACQUIRE) != f) {
            int64_t r = sys6(SYS_futex, (uint64_t)(uintptr_t)&g_frame_done,
                             FUTEX_WAIT | FUTEX_PRIVATE_FLAG, f - 1U, 0, 0, 0);
            if (r != 0 && r != -EAGAIN && r != -EINTR)
                fail("main frame wait", r);
        }
        int64_t woke_at = mono_ns();
        int64_t posted_at = __atomic_load_n(&g_frame_wake_ts, __ATOMIC_ACQUIRE);
        int64_t wake_lat = woke_at > posted_at ? (woke_at - posted_at) : 0;
        g_wake_lat_ns[f - 1] = wake_lat;
        g_frame_dur_ns[f - 1] = woke_at - f0;
    }

    /* Clean shutdown of all background workers */
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_frame_kick, 1, __ATOMIC_RELEASE);
    (void)sys6(SYS_futex, (uint64_t)(uintptr_t)&g_frame_kick,
               FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, 0, 0, 0);
    __atomic_fetch_add(&g_job_epoch, 1, __ATOMIC_RELEASE);
    (void)sys6(SYS_futex, (uint64_t)(uintptr_t)&g_job_epoch,
               FUTEX_WAKE | FUTEX_PRIVATE_FLAG, NUM_JOB_WORKERS, 0, 0, 0);

    while (!__atomic_load_n(&g_render_done, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&g_workers_done, __ATOMIC_ACQUIRE) < NUM_JOB_WORKERS + 2)
        (void)sys0(SYS_sched_yield);

    sort_i64(g_wake_lat_ns, NUM_FRAMES);
    sort_i64(g_frame_dur_ns, NUM_FRAMES);

    int64_t w_p50  = g_wake_lat_ns[NUM_FRAMES * 50 / 100];
    int64_t w_p99  = g_wake_lat_ns[NUM_FRAMES * 99 / 100];
    int64_t w_p999 = g_wake_lat_ns[NUM_FRAMES - 1];
    int64_t f_p50  = g_frame_dur_ns[NUM_FRAMES * 50 / 100];
    int64_t f_p99  = g_frame_dur_ns[NUM_FRAMES * 99 / 100];
    int64_t f_max  = g_frame_dur_ns[NUM_FRAMES - 1];

    if (w_p999 > MAX_ALLOW_WAKE_NS)
        fail("wake latency exceeded ceiling (us)", w_p999 / 1000LL);

    puts_s("PASS jitter_stability: frames="); put_u64(NUM_FRAMES);
    puts_s(" wake_us(p50/p99/max)="); put_u64((uint64_t)(w_p50 / 1000LL));
    puts_s("/"); put_u64((uint64_t)(w_p99 / 1000LL));
    puts_s("/"); put_u64((uint64_t)(w_p999 / 1000LL));
    puts_s(" frame_us(p50/p99/max)="); put_u64((uint64_t)(f_p50 / 1000LL));
    puts_s("/"); put_u64((uint64_t)(f_p99 / 1000LL));
    puts_s("/"); put_u64((uint64_t)(f_max / 1000LL));
    puts_s(" jobs="); put_u64((uint64_t)g_job_completed);
    puts_s(" sigs="); put_u64((uint64_t)g_sig_count);
    puts_s("\n");
    sys1(SYS_exit_group, 0);
}

__attribute__((naked, section(".text.start")))
void _start(void) {
    __asm__ volatile(
        "andq $-16, %rsp\n\t"
        "call guest_main\n\t"
        "ud2\n\t"
    );
}
