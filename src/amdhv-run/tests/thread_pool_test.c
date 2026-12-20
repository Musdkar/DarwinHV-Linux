/*
 * Freestanding Linux x86-64 clone/futex stress test for the shared vCPU pool.
 * Also runs without a Linux libc toolchain.
 */
#include <stdint.h>
#include <stddef.h>

#define SYS_write      1L
#define SYS_mmap       9L
#define SYS_sched_yield 24L
#define SYS_clone      56L
#define SYS_exit       60L
#define SYS_gettid     186L
#define SYS_exit_group 231L

#define PROT_READ      1L
#define PROT_WRITE     2L
#define MAP_PRIVATE    0x02L
#define MAP_ANONYMOUS  0x20L

#define CLONE_VM       0x00000100UL
#define CLONE_FS       0x00000200UL
#define CLONE_FILES    0x00000400UL
#define CLONE_SIGHAND  0x00000800UL
#define CLONE_THREAD   0x00010000UL
#define CLONE_SETTLS   0x00080000UL

#define NUM_THREADS    224
#define STACK_SZ       16384

static volatile int32_t g_ready = 0;
static volatile int32_t g_go = 0;
static volatile int32_t g_done = 0;
static volatile int32_t g_tls_errors = 0;
static volatile int32_t g_xmm_errors = 0;
static uint64_t g_tls[NUM_THREADS][2];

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
static inline int64_t sys3(int64_t nr, uint64_t a1, uint64_t a2, uint64_t a3) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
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
static void puts_s(const char *s) { sys3(SYS_write, 1, (uint64_t)(uintptr_t)s, slen(s)); }
static void put_u64(uint64_t v) {
    char b[32]; int i = 31; b[i] = '\0';
    if (!v) b[--i] = '0';
    while (v) { b[--i] = (char)('0' + (v % 10)); v /= 10; }
    puts_s(&b[i]);
}

#define SYS_futex      202L
#define FUTEX_WAIT     0L
#define FUTEX_WAKE     1L
#define FUTEX_PRIVATE  128L

__attribute__((used))
void worker_entry(uint64_t idx) {
    /* Sleep until all cloned threads are alive. */
    __atomic_fetch_add(&g_ready, 1, __ATOMIC_ACQ_REL);
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE))
        sys6(SYS_futex, (uint64_t)(uintptr_t)&g_go, FUTEX_WAIT | FUTEX_PRIVATE, 0, 0, 0, 0);

    /* Verify FS_BASE TLS + XMM register preservation across VcpuPool context switches */
    uint64_t expected_magic = 0xABCD000000000000ULL | idx;
    double xmm_val = (double)(idx + 1) * 1.25;
    for (int iter = 0; iter < 50; iter++) {
        uint64_t tls_val = 0;
        __asm__ volatile("movq %%fs:8, %0" : "=r"(tls_val));
        if (tls_val != expected_magic) {
            __atomic_fetch_add(&g_tls_errors, 1, __ATOMIC_RELAXED);
            break;
        }
        xmm_val += 0.5;
        if ((iter & 7) == 0)
            (void)sys0(SYS_gettid);
    }
    double expected_xmm = (double)(idx + 1) * 1.25 + 25.0;
    if (xmm_val != expected_xmm) {
        __atomic_fetch_add(&g_xmm_errors, 1, __ATOMIC_RELAXED);
        puts_s("  XMM MISMATCH idx="); put_u64(idx);
        puts_s(" got="); put_u64((uint64_t)xmm_val);
        puts_s(" exp="); put_u64((uint64_t)expected_xmm);
        puts_s("\n");
    }

    __atomic_fetch_add(&g_done, 1, __ATOMIC_ACQ_REL);
    sys1(SYS_exit, 0);
}

/* Raw clone wrapper: child jumps straight to worker_entry(idx) on its new stack */
static int64_t spawn_worker(void *stack_top, void *tls, uint64_t idx) {
    uint64_t flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SETTLS;
    int64_t ret;
    register uint64_t r10 __asm__("r10") = 0;
    register uint64_t r8  __asm__("r8")  = (uint64_t)(uintptr_t)tls;
    register uint64_t r9  __asm__("r9")  = idx;
    __asm__ volatile(
        "syscall\n\t"
        "test %%rax, %%rax\n\t"
        "jnz 1f\n\t"
        "mov %%r9, %%rdi\n\t"
        "andq $-16, %%rsp\n\t"
        "call worker_entry\n\t"
        "ud2\n\t"
        "1:\n\t"
        : "=a"(ret)
        : "a"(SYS_clone), "D"(flags), "S"(stack_top), "d"(0), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory"
    );
    return ret;
}

void guest_main(void) {
    int64_t stacks = sys6(SYS_mmap, 0, (uint64_t)NUM_THREADS * STACK_SZ,
                          PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, (uint64_t)-1, 0);
    if (stacks < 0) {
        puts_s("FAIL: mmap stacks\n");
        sys1(SYS_exit_group, 1);
    }

    for (uint64_t i = 0; i < NUM_THREADS; i++) {
        g_tls[i][0] = (uint64_t)(uintptr_t)&g_tls[i][0];
        g_tls[i][1] = 0xABCD000000000000ULL | i;
        void *sp = (void *)(uintptr_t)((uint64_t)stacks + (i + 1) * STACK_SZ - 16);
        int64_t tid = spawn_worker(sp, &g_tls[i][0], i);
        if (tid < 0) {
            puts_s("FAIL: clone failed at thread "); put_u64(i); puts_s("\n");
            sys1(SYS_exit_group, 2);
        }
    }

    /* Wait for all workers to reach the barrier. */
    while (__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) < NUM_THREADS)
        sys0(SYS_sched_yield);
    __atomic_store_n(&g_go, 1, __ATOMIC_RELEASE);
    sys6(SYS_futex, (uint64_t)(uintptr_t)&g_go, FUTEX_WAKE | FUTEX_PRIVATE, NUM_THREADS, 0, 0, 0);

    /* Wait for all threads to finish TLS + XMM + syscall iterations. */
    while (__atomic_load_n(&g_done, __ATOMIC_ACQUIRE) < NUM_THREADS)
        sys0(SYS_sched_yield);

    int32_t terrs = __atomic_load_n(&g_tls_errors, __ATOMIC_ACQUIRE);
    int32_t xerrs = __atomic_load_n(&g_xmm_errors, __ATOMIC_ACQUIRE);
    puts_s("THREAD_POOL_TEST: spawned="); put_u64(NUM_THREADS);
    puts_s(" concurrent_ready="); put_u64((uint64_t)g_ready);
    puts_s(" done="); put_u64((uint64_t)g_done);
    puts_s(" tls_err="); put_u64((uint64_t)terrs);
    puts_s(" xmm_err="); put_u64((uint64_t)xerrs);
    puts_s((terrs == 0 && xerrs == 0) ? " -> PASS!\n" : " -> FAIL!\n");
    sys1(SYS_exit_group, (terrs == 0 && xerrs == 0) ? 0 : 3);
}

__attribute__((naked, section(".text.start")))
void _start(void) {
    __asm__ volatile(
        "andq $-16, %rsp\n\t"
        "call guest_main\n\t"
        "ud2\n\t"
    );
}
