/*
 * Freestanding Linux x86-64 stress test for A2.1 direct-on-vCPU bounded futex
 * short-wait (pingpong, oversubscribed preemption, signal EINTR/SA_RESTART,
 * short & long FUTEX_WAIT_BITSET timeouts, and fork during active short-waits).
 */
#include <stddef.h>
#include <stdint.h>

#define SYS_write          1L
#define SYS_mmap           9L
#define SYS_rt_sigaction   13L
#define SYS_rt_sigreturn   15L
#define SYS_sched_yield    24L
#define SYS_nanosleep      35L
#define SYS_getpid         39L
#define SYS_clone          56L
#define SYS_fork           57L
#define SYS_exit           60L
#define SYS_wait4          61L
#define SYS_gettid         186L
#define SYS_futex          202L
#define SYS_clock_gettime  228L
#define SYS_exit_group     231L
#define SYS_tgkill         234L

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
#define FUTEX_WAKE_BITSET  10
#define FUTEX_PRIVATE_FLAG 128

#define CLOCK_MONOTONIC    1

#define EINTR              4
#define EAGAIN             11
#define ETIMEDOUT          110

#define SIGUSR1            10
#define SA_RESTORER        0x04000000UL
#define SA_RESTART         0x10000000UL

#define STACK_SZ           16384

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
static int seq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static void puts_s(const char *s) { (void)sys3(SYS_write, 1, (uint64_t)(uintptr_t)s, slen(s)); }
static void put_u64(uint64_t v) {
    char b[32];
    int i = 31;
    b[i] = '\0';
    if (!v) b[--i] = '0';
    while (v) { b[--i] = (char)('0' + (v % 10)); v /= 10; }
    puts_s(&b[i]);
}
static void put_i64(int64_t v) {
    if (v < 0) { puts_s("-"); put_u64((uint64_t)(-v)); }
    else put_u64((uint64_t)v);
}

static void fail(const char *msg, int64_t detail) {
    puts_s("FAIL: ");
    puts_s(msg);
    puts_s(" (");
    put_i64(detail);
    puts_s(")\n");
    sys1(SYS_exit_group, 1);
}

static int64_t mono_ns(void) {
    struct timespec ts;
    if (sys2(SYS_clock_gettime, CLOCK_MONOTONIC, (uint64_t)(uintptr_t)&ts) != 0)
        fail("clock_gettime", 0);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void sleep_us(int64_t us) {
    struct timespec ts = { us / 1000000LL, (us % 1000000LL) * 1000LL };
    (void)sys2(SYS_nanosleep, (uint64_t)(uintptr_t)&ts, 0);
}

typedef void (*thread_fn)(uint64_t);

__attribute__((used))
static void thread_trampoline(thread_fn fn, uint64_t arg) {
    fn(arg);
    sys1(SYS_exit, 0);
    __builtin_unreachable();
}

static int64_t spawn_thread(void *stack_top, thread_fn fn, uint64_t arg) {
    uint64_t *csp = (uint64_t *)((uintptr_t)stack_top & ~15ULL);
    csp -= 2;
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

static uint8_t *g_stack_pool;
static uint64_t g_stack_idx;

static void *alloc_stack(void) {
    uint64_t i = g_stack_idx++;
    return g_stack_pool + (i + 1) * STACK_SZ - 16;
}

/* ---- Test 1: 2-thread pingpong (tight & true-sleep 20us work) ---- */
static volatile uint32_t g_pp_turn = 0;
static volatile int32_t g_pp_done = 0;
#define PP_ROUNDS 4000
#define PP_SLEEP_ROUNDS 400

static inline uint64_t rdtsc_ordered(void) {
    uint32_t lo, hi;
    __asm__ volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static void burn_cycles(uint64_t cycles) {
    uint64_t end = rdtsc_ordered() + cycles;
    while (rdtsc_ordered() < end) __asm__ volatile("pause");
}

static void pp_run(uint32_t me, uint64_t work_cyc, int rounds) {
    for (int n = 0; n < rounds; n++) {
        while (__atomic_load_n(&g_pp_turn, __ATOMIC_ACQUIRE) != me) {
            int64_t r = sys6(SYS_futex, (uint64_t)(uintptr_t)&g_pp_turn,
                             FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 1U - me, 0, 0, 0);
            if (r != 0 && r != -EAGAIN && r != -EINTR)
                fail("pingpong futex wait", r);
        }
        if (work_cyc) burn_cycles(work_cyc);
        __atomic_store_n(&g_pp_turn, 1U - me, __ATOMIC_RELEASE);
        int64_t w = sys6(SYS_futex, (uint64_t)(uintptr_t)&g_pp_turn,
                         FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, 0, 0, 0);
        if (w < 0) fail("pingpong futex wake", w);
    }
}

static void pp_peer(uint64_t work_cyc) {
    pp_run(1, work_cyc, work_cyc ? PP_SLEEP_ROUNDS : PP_ROUNDS);
    __atomic_store_n(&g_pp_done, 1, __ATOMIC_RELEASE);
}

/* ---- Test 2: Oversubscribed preemption stress (24 waiters > 16 vCPUs) ---- */
#define NUM_OVERSUB 24
static volatile uint32_t g_ov_gate[NUM_OVERSUB];
static volatile int32_t g_ov_entered = 0;
static volatile int32_t g_ov_woken = 0;

static void ov_waiter(uint64_t idx) {
    __atomic_fetch_add(&g_ov_entered, 1, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&g_ov_gate[idx], __ATOMIC_ACQUIRE) == 0) {
        int64_t r = sys6(SYS_futex, (uint64_t)(uintptr_t)&g_ov_gate[idx],
                         FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, 0, 0, 0);
        if (r != 0 && r != -EAGAIN && r != -EINTR)
            fail("oversub futex wait", r);
    }
    __atomic_fetch_add(&g_ov_woken, 1, __ATOMIC_ACQ_REL);
}

/* ---- Test 3: Signal EINTR & SA_RESTART during short-wait ---- */
static volatile int32_t g_sig_hits = 0;
static volatile int32_t g_sig_tid = 0;
static volatile uint32_t g_sig_fx = 0;
static volatile int64_t g_sig_ret = 0;
static volatile int32_t g_sig_done = 0;

__attribute__((naked))
static void sig_restorer(void) {
    __asm__ volatile(
        "movq $15, %rax\n\t"
        "syscall\n\t"
    );
}

static void sig_handler(int sig) {
    (void)sig;
    __atomic_fetch_add(&g_sig_hits, 1, __ATOMIC_ACQ_REL);
}

static void sig_waiter(uint64_t arg) {
    (void)arg;
    __atomic_store_n(&g_sig_tid, (int32_t)sys0(SYS_gettid), __ATOMIC_RELEASE);
    int64_t r = sys6(SYS_futex, (uint64_t)(uintptr_t)&g_sig_fx,
                     FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, 0, 0, 0);
    __atomic_store_n(&g_sig_ret, r, __ATOMIC_RELEASE);
    __atomic_store_n(&g_sig_done, 1, __ATOMIC_RELEASE);
}

/* ---- Test 4: Fork while helpers are actively short-waiting ---- */
#define NUM_FORK_WAITERS 4
static volatile uint32_t g_fk_gate = 0;
static volatile int32_t g_fk_ready = 0;
static volatile int32_t g_fk_done = 0;

static void fk_waiter(uint64_t arg) {
    (void)arg;
    __atomic_fetch_add(&g_fk_ready, 1, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&g_fk_gate, __ATOMIC_ACQUIRE) == 0) {
        (void)sys6(SYS_futex, (uint64_t)(uintptr_t)&g_fk_gate,
                   FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, 0, 0, 0);
    }
    __atomic_fetch_add(&g_fk_done, 1, __ATOMIC_ACQ_REL);
}

__attribute__((used))
void guest_main(uint64_t *sp) {
    uint64_t argc = sp[0];
    char **argv = (char **)&sp[1];
    int single_vm = 0;
    for (uint64_t i = 1; i < argc; i++) {
        if (seq(argv[i], "--single-vm")) single_vm = 1;
    }

    int64_t mem = sys6(SYS_mmap, 0, 64ULL * STACK_SZ, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, (uint64_t)-1, 0);
    if (mem < 0) fail("mmap stacks", mem);
    g_stack_pool = (uint8_t *)(uintptr_t)mem;

    /* 1a. 2-thread tight pingpong */
    int64_t t0 = mono_ns();
    if (spawn_thread(alloc_stack(), pp_peer, 0) < 0) fail("spawn pp_peer", 0);
    pp_run(0, 0, PP_ROUNDS);
    while (!__atomic_load_n(&g_pp_done, __ATOMIC_ACQUIRE)) (void)sys0(SYS_sched_yield);
    int64_t pp_ns = (mono_ns() - t0) / PP_ROUNDS;
    if (g_pp_turn != 0) fail("pingpong final turn", g_pp_turn);

    /* 1b. 2-thread true-sleep pingpong (~20us work per turn -> exercises futex park+wake) */
    g_pp_turn = 0; g_pp_done = 0;
    const uint64_t work_cyc = 20ULL * 4700ULL;
    t0 = mono_ns();
    if (spawn_thread(alloc_stack(), pp_peer, work_cyc) < 0) fail("spawn pp_peer sleep", 0);
    pp_run(0, work_cyc, PP_SLEEP_ROUNDS);
    while (!__atomic_load_n(&g_pp_done, __ATOMIC_ACQUIRE)) (void)sys0(SYS_sched_yield);
    int64_t pp_sleep_rt_ns = (mono_ns() - t0) / PP_SLEEP_ROUNDS;
    int64_t pp_sleep_ovh_ns = pp_sleep_rt_ns > 40000LL ? (pp_sleep_rt_ns - 40000LL) : 0;
    if (g_pp_turn != 0) fail("pingpong sleep final turn", g_pp_turn);

    /* 2. Oversubscribed preemption (24 threads all enter short-wait, then wake) */
    for (uint64_t i = 0; i < NUM_OVERSUB; i++) {
        if (spawn_thread(alloc_stack(), ov_waiter, i) < 0) fail("spawn ov_waiter", (int64_t)i);
    }
    while (__atomic_load_n(&g_ov_entered, __ATOMIC_ACQUIRE) < NUM_OVERSUB)
        (void)sys0(SYS_sched_yield);
    /* Give waiters 50us to enter short-wait, then wake all 24 */
    sleep_us(50);
    for (uint64_t i = 0; i < NUM_OVERSUB; i++) {
        __atomic_store_n(&g_ov_gate[i], 1, __ATOMIC_RELEASE);
        (void)sys6(SYS_futex, (uint64_t)(uintptr_t)&g_ov_gate[i],
                   FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, 0, 0, 0);
    }
    while (__atomic_load_n(&g_ov_woken, __ATOMIC_ACQUIRE) < NUM_OVERSUB)
        (void)sys0(SYS_sched_yield);

    /* 3a. Signal interruption WITHOUT SA_RESTART during short-wait -> -EINTR */
    struct k_sigaction sa = {
        .handler  = (void *)sig_handler,
        .flags    = SA_RESTORER,
        .restorer = (void *)sig_restorer,
        .mask     = 0,
    };
    if (sys4(SYS_rt_sigaction, SIGUSR1, (uint64_t)(uintptr_t)&sa, 0, 8) != 0)
        fail("sigaction EINTR", 0);
    int64_t my_pid = sys0(SYS_getpid);
    g_sig_hits = 0; g_sig_tid = 0; g_sig_fx = 0; g_sig_ret = 0; g_sig_done = 0;
    if (spawn_thread(alloc_stack(), sig_waiter, 0) < 0) fail("spawn sig_waiter 1", 0);
    while (!__atomic_load_n(&g_sig_tid, __ATOMIC_ACQUIRE)) (void)sys0(SYS_sched_yield);
    sleep_us(50); /* inside 250us short-wait window */
    if (sys3(SYS_tgkill, (uint64_t)my_pid, (uint64_t)g_sig_tid, SIGUSR1) != 0)
        fail("tgkill EINTR", 0);
    while (!__atomic_load_n(&g_sig_done, __ATOMIC_ACQUIRE)) (void)sys0(SYS_sched_yield);
    if (g_sig_hits != 1 || g_sig_ret != -EINTR)
        fail("short-wait EINTR mismatch", g_sig_ret);

    /* 3b. Signal interruption WITH SA_RESTART during short-wait -> restarts and returns 0 on wake */
    sa.flags = SA_RESTORER | SA_RESTART;
    if (sys4(SYS_rt_sigaction, SIGUSR1, (uint64_t)(uintptr_t)&sa, 0, 8) != 0)
        fail("sigaction SA_RESTART", 0);
    g_sig_hits = 0; g_sig_tid = 0; g_sig_fx = 0; g_sig_ret = -999; g_sig_done = 0;
    if (spawn_thread(alloc_stack(), sig_waiter, 0) < 0) fail("spawn sig_waiter 2", 0);
    while (!__atomic_load_n(&g_sig_tid, __ATOMIC_ACQUIRE)) (void)sys0(SYS_sched_yield);
    sleep_us(50);
    if (sys3(SYS_tgkill, (uint64_t)my_pid, (uint64_t)g_sig_tid, SIGUSR1) != 0)
        fail("tgkill SA_RESTART", 0);
    while (__atomic_load_n(&g_sig_hits, __ATOMIC_ACQUIRE) < 1) (void)sys0(SYS_sched_yield);
    sleep_us(50);
    if (__atomic_load_n(&g_sig_done, __ATOMIC_ACQUIRE) != 0)
        fail("SA_RESTART waiter exited early", g_sig_ret);
    __atomic_store_n(&g_sig_fx, 1, __ATOMIC_RELEASE);
    (void)sys6(SYS_futex, (uint64_t)(uintptr_t)&g_sig_fx,
               FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, 0, 0, 0);
    while (!__atomic_load_n(&g_sig_done, __ATOMIC_ACQUIRE)) (void)sys0(SYS_sched_yield);
    if (g_sig_ret != 0) fail("SA_RESTART wake expected 0", g_sig_ret);

    /* 4. FUTEX_WAIT_BITSET_PRIVATE short timeout (inside cap) & long timeout (fallback) */
    uint32_t to_fx = 0;
    int64_t start = mono_ns();
    int64_t dl_short = start + 80000LL; /* 80 us */
    struct timespec ts_short = { dl_short / 1000000000LL, dl_short % 1000000000LL };
    int64_t r_short = sys6(SYS_futex, (uint64_t)(uintptr_t)&to_fx,
                           FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, 0,
                           (uint64_t)(uintptr_t)&ts_short, 0, 1);
    int64_t elapsed_short = mono_ns() - start;
    if (r_short != -ETIMEDOUT || elapsed_short < 50000LL)
        fail("short bitset timeout", r_short);

    start = mono_ns();
    int64_t dl_long = start + 3000000LL; /* 3 ms > 250 us cap -> exercises fallback */
    struct timespec ts_long = { dl_long / 1000000000LL, dl_long % 1000000000LL };
    int64_t r_long = sys6(SYS_futex, (uint64_t)(uintptr_t)&to_fx,
                          FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, 0,
                          (uint64_t)(uintptr_t)&ts_long, 0, 1);
    int64_t elapsed_long = mono_ns() - start;
    if (r_long != -ETIMEDOUT || elapsed_long < 2500000LL)
        fail("long bitset timeout fallback", r_long);

    /* 5. Fork during active short-waits (PauseForFork preemption + A2.4 lazy child VM) */
    if (!single_vm) {
        for (uint64_t i = 0; i < NUM_FORK_WAITERS; i++) {
            if (spawn_thread(alloc_stack(), fk_waiter, i) < 0) fail("spawn fk_waiter", (int64_t)i);
        }
        while (__atomic_load_n(&g_fk_ready, __ATOMIC_ACQUIRE) < NUM_FORK_WAITERS)
            (void)sys0(SYS_sched_yield);
        for (int f = 0; f < 3; f++) {
            sleep_us(40);
            int64_t pid = sys0(SYS_fork);
            if (pid < 0) fail("fork during short-wait", pid);
            if (pid == 0) {
                if (sys0(SYS_getpid) <= 1) sys1(SYS_exit_group, 10);
                if (mono_ns() <= 0) sys1(SYS_exit_group, 11);
                sys1(SYS_exit_group, 0);
            }
            int32_t st = -1;
            if (sys4(SYS_wait4, (uint64_t)pid, (uint64_t)(uintptr_t)&st, 0, 0) != pid || st != 0)
                fail("wait4 fork child", st);
        }
        __atomic_store_n(&g_fk_gate, 1, __ATOMIC_RELEASE);
        (void)sys6(SYS_futex, (uint64_t)(uintptr_t)&g_fk_gate,
                   FUTEX_WAKE | FUTEX_PRIVATE_FLAG, NUM_FORK_WAITERS, 0, 0, 0);
        while (__atomic_load_n(&g_fk_done, __ATOMIC_ACQUIRE) < NUM_FORK_WAITERS)
            (void)sys0(SYS_sched_yield);
    }

    puts_s("PASS short_wait: pingpong="); put_u64((uint64_t)pp_ns);
    puts_s(" ns/rt sleep_sync_ovh="); put_u64((uint64_t)pp_sleep_ovh_ns);
    puts_s(" ns/rt oversub="); put_u64(NUM_OVERSUB);
    puts_s(" sig=EINTR+RESTART timeout=short+long");
    puts_s(single_vm ? " (single-vm)\n" : " fork=3x_ok\n");
    sys1(SYS_exit_group, 0);
}

__attribute__((naked, section(".text.start")))
void _start(void) {
    __asm__ volatile(
        "movq %rsp, %rdi\n\t"
        "andq $-16, %rsp\n\t"
        "call guest_main\n\t"
        "ud2\n\t"
    );
}
