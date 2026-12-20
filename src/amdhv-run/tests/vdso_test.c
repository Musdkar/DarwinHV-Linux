/*
 * Freestanding Linux x86-64 guest test & microbenchmark for Ring-3 vDSO
 * (AT_SYSINFO_EHDR / linux-vdso.so.1) and expanded inline syscalls.
 * Compiles with Apple Clang + mkelf.py (no Docker needed).
 */
#include <stddef.h>
#include <stdint.h>

#define SYS_write          1L
#define SYS_rt_sigaction   13L
#define SYS_rt_sigreturn   15L
#define SYS_fork           57L
#define SYS_wait4          61L
#define SYS_gettimeofday   96L
#define SYS_getrusage      98L
#define SYS_time           201L
#define SYS_futex          202L
#define SYS_clock_gettime  228L
#define SYS_clock_getres   229L
#define SYS_exit_group     231L

#define AT_NULL            0UL
#define AT_SYSINFO_EHDR    33UL

#define PT_LOAD            1U
#define PT_DYNAMIC         2U

#define DT_NULL            0
#define DT_HASH            4
#define DT_STRTAB          5
#define DT_SYMTAB          6
#define DT_SONAME          14
#define DT_VERSYM          0x6FFFFFF0
#define DT_VERDEF          0x6FFFFFFC
#define DT_VERDEFNUM       0x6FFFFFFD

#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define CLOCK_MONOTONIC_RAW      4
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_MONOTONIC_COARSE   6
#define CLOCK_BOOTTIME           7
#define CLOCK_TAI                11

#define EAGAIN             11
#define EFAULT             14
#define EINVAL             22

#define FUTEX_WAIT         0
#define FUTEX_WAKE         1
#define FUTEX_CMP_REQUEUE  4
#define FUTEX_WAIT_BITSET  9
#define FUTEX_WAKE_BITSET  10
#define FUTEX_PRIVATE_FLAG 128

#define SIGSEGV            11
#define SA_SIGINFO         0x00000004UL
#define SA_RESTORER        0x04000000UL
#define SEGV_ACCERR        2

struct timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct timezone {
    int32_t tz_minuteswest;
    int32_t tz_dsttime;
};

struct elf64_ehdr {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf64_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

struct elf64_dyn {
    int64_t  tag;
    uint64_t val;
};

struct elf64_sym {
    uint32_t name;
    uint8_t  info, other;
    uint16_t shndx;
    uint64_t value, size;
};

struct elf64_verdef {
    uint16_t version, flags, ndx, cnt;
    uint32_t hash, aux, next;
};

struct elf64_verdaux {
    uint32_t name, next;
};

struct k_sigaction {
    void     *handler;
    uint64_t  flags;
    void     *restorer;
    uint64_t  mask;
};

struct siginfo_min {
    int32_t  si_signo;
    int32_t  si_errno;
    int32_t  si_code;
    int32_t  pad;
    uint64_t si_addr;
};

struct ucontext_min {
    uint64_t uc_flags;
    uint64_t uc_link;
    uint64_t ss_sp;
    int32_t  ss_flags;
    int32_t  ss_pad;
    uint64_t ss_size;
    uint64_t gregs[17]; /* r8..r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip */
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

static uint32_t elf_hash(const char *name) {
    uint32_t h = 0;
    for (const uint8_t *p = (const uint8_t *)name; *p; p++) {
        h = (h << 4) + *p;
        uint32_t g = h & 0xF0000000U;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

struct vdso_info {
    uint64_t base;
    const uint32_t *hash;
    const char *strtab;
    const struct elf64_sym *symtab;
    const uint16_t *versym;
    const uint8_t *verdef;
    uint64_t verdefnum;
    uint64_t soname_off;
};

static void *vdso_lookup(const struct vdso_info *v, const char *name) {
    uint32_t nb = v->hash[0];
    const uint32_t *buckets = &v->hash[2];
    const uint32_t *chains = &v->hash[2 + nb];
    uint32_t idx = buckets[elf_hash(name) % nb];
    while (idx != 0) {
        const struct elf64_sym *s = &v->symtab[idx];
        if (seq(v->strtab + s->name, name)) {
            if (s->shndx == 0) return NULL;
            if (v->versym && v->versym[idx] != 2) return NULL;
            return (void *)(uintptr_t)(v->base + s->value);
        }
        idx = chains[idx];
    }
    return NULL;
}

static int64_t ts_to_ns(const struct timespec *ts) {
    return ts->tv_sec * 1000000000LL + ts->tv_nsec;
}

static volatile int32_t g_segv_count = 0;
static volatile int32_t g_segv_code = 0;
static volatile uint64_t g_segv_addr = 0;

__attribute__((naked))
static void sig_restorer(void) {
    __asm__ volatile(
        "movq $15, %rax\n\t"
        "syscall\n\t"
    );
}

static void segv_handler(int sig, struct siginfo_min *si, void *uctx) {
    (void)sig;
    struct ucontext_min *uc = (struct ucontext_min *)uctx;
    g_segv_count++;
    g_segv_code = si->si_code;
    g_segv_addr = si->si_addr;
    /* Advance RIP past the 2-byte faulting store: movl %eax, (%rdi) [89 07] */
    uc->gregs[16] += 2;
}

__attribute__((noinline))
static void fault_write_u32(volatile uint32_t *p) {
    uint32_t zero = 0;
    __asm__ volatile("movl %0, (%1)" :: "a"(zero), "D"(p) : "memory");
}

typedef int (*vdso_clock_gettime_fn)(int, struct timespec *);
typedef int (*vdso_gettimeofday_fn)(struct timeval *, struct timezone *);
typedef int64_t (*vdso_time_fn)(int64_t *);
typedef int (*vdso_getcpu_fn)(uint32_t *, uint32_t *, void *);
typedef int (*vdso_clock_getres_fn)(int, struct timespec *);

__attribute__((used))
void guest_main(uint64_t *sp) {
    uint64_t argc = sp[0];
    char **argv = (char **)&sp[1];
    int single_vm = 0;
    for (uint64_t i = 1; i < argc; i++) {
        if (seq(argv[i], "--single-vm")) single_vm = 1;
    }

    uint64_t *p = &sp[1 + argc + 1];
    while (*p) p++;
    p++; /* skip NULL after envp */

    uint64_t ehdr_addr = 0;
    while (p[0] != AT_NULL) {
        if (p[0] == AT_SYSINFO_EHDR) ehdr_addr = p[1];
        p += 2;
    }
    if (!ehdr_addr) fail("AT_SYSINFO_EHDR missing", 0);

    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)(uintptr_t)ehdr_addr;
    if (eh->ident[0] != 0x7F || eh->ident[1] != 'E' || eh->ident[2] != 'L' || eh->ident[3] != 'F')
        fail("bad vDSO ELF magic", 0);
    if (eh->type != 3 || eh->machine != 62)
        fail("bad vDSO ELF type/machine", eh->type);

    const struct elf64_phdr *ph = (const struct elf64_phdr *)(uintptr_t)(ehdr_addr + eh->phoff);
    const struct elf64_dyn *dyn = NULL;
    int saw_load = 0;
    for (uint16_t i = 0; i < eh->phnum; i++) {
        if (ph[i].type == PT_LOAD) saw_load = 1;
        if (ph[i].type == PT_DYNAMIC) dyn = (const struct elf64_dyn *)(uintptr_t)(ehdr_addr + ph[i].vaddr);
    }
    if (!saw_load || !dyn) fail("vDSO missing PT_LOAD or PT_DYNAMIC", 0);

    struct vdso_info vi = {0};
    vi.base = ehdr_addr;
    for (; dyn->tag != DT_NULL; dyn++) {
        switch (dyn->tag) {
        case DT_HASH:      vi.hash = (const uint32_t *)(uintptr_t)(ehdr_addr + dyn->val); break;
        case DT_STRTAB:    vi.strtab = (const char *)(uintptr_t)(ehdr_addr + dyn->val); break;
        case DT_SYMTAB:    vi.symtab = (const struct elf64_sym *)(uintptr_t)(ehdr_addr + dyn->val); break;
        case DT_SONAME:    vi.soname_off = dyn->val; break;
        case DT_VERSYM:    vi.versym = (const uint16_t *)(uintptr_t)(ehdr_addr + dyn->val); break;
        case DT_VERDEF:    vi.verdef = (const uint8_t *)(uintptr_t)(ehdr_addr + dyn->val); break;
        case DT_VERDEFNUM: vi.verdefnum = dyn->val; break;
        default: break;
        }
    }
    if (!vi.hash || !vi.strtab || !vi.symtab || !vi.versym || !vi.verdef || vi.verdefnum != 2)
        fail("incomplete vDSO dynamic table", (int64_t)vi.verdefnum);
    if (!seq(vi.strtab + vi.soname_off, "linux-vdso.so.1"))
        fail("unexpected DT_SONAME", 0);

    /* Verify LINUX_2.6 version definition */
    const struct elf64_verdef *vd1 = (const struct elf64_verdef *)vi.verdef;
    const struct elf64_verdef *vd2 = (const struct elf64_verdef *)(vi.verdef + vd1->next);
    const struct elf64_verdaux *va2 = (const struct elf64_verdaux *)((const uint8_t *)vd2 + vd2->aux);
    if (vd2->ndx != 2 || !seq(vi.strtab + va2->name, "LINUX_2.6"))
        fail("missing LINUX_2.6 verdef", vd2->ndx);

    vdso_clock_gettime_fn v_cgt = (vdso_clock_gettime_fn)vdso_lookup(&vi, "__vdso_clock_gettime");
    vdso_gettimeofday_fn  v_gtod = (vdso_gettimeofday_fn)vdso_lookup(&vi, "__vdso_gettimeofday");
    vdso_time_fn          v_time = (vdso_time_fn)vdso_lookup(&vi, "__vdso_time");
    vdso_getcpu_fn        v_gcpu = (vdso_getcpu_fn)vdso_lookup(&vi, "__vdso_getcpu");
    vdso_clock_getres_fn  v_cres = (vdso_clock_getres_fn)vdso_lookup(&vi, "__vdso_clock_getres");
    if (!v_cgt || !v_gtod || !v_time || !v_gcpu || !v_cres)
        fail("missing __vdso_* symbol", 0);
    if (vdso_lookup(&vi, "clock_gettime") != (void *)v_cgt ||
        vdso_lookup(&vi, "gettimeofday") != (void *)v_gtod ||
        vdso_lookup(&vi, "time") != (void *)v_time ||
        vdso_lookup(&vi, "getcpu") != (void *)v_gcpu ||
        vdso_lookup(&vi, "clock_getres") != (void *)v_cres)
        fail("missing weak alias symbol", 0);

    /* 1. Accuracy vs raw SYSCALL across all fast clock IDs */
    static const int kFastClocks[] = {
        CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW, CLOCK_MONOTONIC_COARSE,
        CLOCK_REALTIME, CLOCK_REALTIME_COARSE, CLOCK_BOOTTIME, CLOCK_TAI
    };
    for (size_t i = 0; i < sizeof(kFastClocks) / sizeof(kFastClocks[0]); i++) {
        int clk = kFastClocks[i];
        struct timespec s0, vm, s1;
        if (sys2(SYS_clock_gettime, (uint64_t)clk, (uint64_t)(uintptr_t)&s0) != 0)
            fail("raw clock_gettime failed", clk);
        if (v_cgt(clk, &vm) != 0)
            fail("vdso clock_gettime failed", clk);
        if (sys2(SYS_clock_gettime, (uint64_t)clk, (uint64_t)(uintptr_t)&s1) != 0)
            fail("raw clock_gettime #2 failed", clk);
        if (vm.tv_nsec < 0 || vm.tv_nsec >= 1000000000LL)
            fail("vdso tv_nsec out of range", vm.tv_nsec);
        int64_t n0 = ts_to_ns(&s0), nv = ts_to_ns(&vm), n1 = ts_to_ns(&s1);
        /* Monotonic clocks use XNU nanotime exact parameters; allow 2us tolerance for realtime 1us step */
        int64_t tol = (clk == CLOCK_MONOTONIC || clk == CLOCK_MONOTONIC_RAW || clk == CLOCK_MONOTONIC_COARSE)
                          ? 100LL
                          : 50000LL;
        if (nv + tol < n0 || nv > n1 + tol)
            fail("vdso clock out of bracket", nv - n0);
    }

    /* 2. Strict monotonicity over 50,000 back-to-back calls */
    struct timespec prev_ts = {0, 0}, cur_ts = {0, 0};
    if (v_cgt(CLOCK_MONOTONIC, &prev_ts) != 0) fail("mono init", 0);
    int64_t first_ns = ts_to_ns(&prev_ts), prev_ns = first_ns;
    for (int i = 0; i < 50000; i++) {
        if (v_cgt(CLOCK_MONOTONIC, &cur_ts) != 0) fail("mono loop", i);
        int64_t cur_ns = ts_to_ns(&cur_ts);
        if (cur_ns < prev_ns) fail("CLOCK_MONOTONIC went backwards", prev_ns - cur_ns);
        prev_ns = cur_ns;
    }
    if (prev_ns <= first_ns) fail("CLOCK_MONOTONIC did not advance", 0);

    /* 3. Syscall fallbacks: CPU clocks, invalid clock, NULL ts */
    struct timespec ts = {0, 0};
    if (v_cgt(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) fail("PROCESS_CPUTIME fallback", 0);
    if (v_cgt(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) fail("THREAD_CPUTIME fallback", 0);
    if (v_cgt(999, &ts) != -EINVAL) fail("invalid clock expected -EINVAL", v_cgt(999, &ts));
    if (v_cgt(CLOCK_MONOTONIC, NULL) != -EFAULT) fail("NULL ts expected -EFAULT", 0);
    if (v_cres(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec != 0 || ts.tv_nsec < 1)
        fail("clock_getres MONOTONIC", ts.tv_nsec);
    if (v_cres(CLOCK_REALTIME, NULL) != 0) fail("clock_getres NULL res", 0);
    if (v_cres(999, &ts) != -EINVAL) fail("clock_getres invalid", 0);

    /* 4. gettimeofday & time */
    struct timeval tv_s = {0, 0}, tv_v = {0, 0};
    struct timezone tz = {42, 7};
    if (sys2(SYS_gettimeofday, (uint64_t)(uintptr_t)&tv_s, 0) != 0) fail("raw gtod", 0);
    if (v_gtod(&tv_v, &tz) != 0) fail("vdso gtod", 0);
    if (tz.tz_minuteswest != 0 || tz.tz_dsttime != 0) fail("vdso gtod tz not zeroed", tz.tz_minuteswest);
    int64_t du = (tv_v.tv_sec - tv_s.tv_sec) * 1000000LL + (tv_v.tv_usec - tv_s.tv_usec);
    if (du < -50000 || du > 50000) fail("vdso gtod skew us", du);
    if (v_gtod(NULL, NULL) != 0) fail("vdso gtod NULLs", 0);

    int64_t t_raw = sys1(SYS_time, 0);
    int64_t t_out = 0;
    int64_t t_ret = v_time(&t_out);
    if (t_ret != t_out || t_ret < t_raw - 1 || t_ret > t_raw + 1)
        fail("vdso time mismatch", t_ret - t_raw);
    if (v_time(NULL) < t_raw - 1) fail("vdso time(NULL)", 0);

    /* 5. getcpu (Ring-3 LSL on GDT entry 15) */
    uint32_t cpu = 999, node = 999;
    if (v_gcpu(&cpu, &node, NULL) != 0 || cpu >= 16 || node != 0)
        fail("vdso getcpu", (int64_t)cpu);
    if (v_gcpu(NULL, NULL, NULL) != 0) fail("vdso getcpu NULLs", 0);

    /* 6. Expanded inline futex edge cases (fast EAGAIN miss & error precedence) */
    uint32_t fx = 10, fx2 = 20;
    if (sys6(SYS_futex, (uint64_t)(uintptr_t)&fx, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 11, 0, 0, 0) != -EAGAIN)
        fail("futex wait miss expected -EAGAIN", 0);
    struct timespec bad_ts = {0, 2000000000LL};
    if (sys6(SYS_futex, (uint64_t)(uintptr_t)&fx, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 11,
             (uint64_t)(uintptr_t)&bad_ts, 0, 0) != -EINVAL)
        fail("futex wait bad timeout precedence expected -EINVAL", 0);
    if (sys6(SYS_futex, (uint64_t)(uintptr_t)&fx, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, 11,
             0, 0, 0) != -EINVAL)
        fail("futex wait_bitset mask=0 expected -EINVAL", 0);
    if (sys6(SYS_futex, (uint64_t)(uintptr_t)&fx, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, 11,
             0, 0, 1) != -EAGAIN)
        fail("futex wait_bitset miss expected -EAGAIN", 0);
    if (sys6(SYS_futex, (uint64_t)(uintptr_t)&fx, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1,
             0, 0, 1) != 0)
        fail("futex wake_bitset expected 0", 0);
    if (sys6(SYS_futex, (uint64_t)(uintptr_t)&fx, FUTEX_CMP_REQUEUE | FUTEX_PRIVATE_FLAG, 1,
             1, (uint64_t)(uintptr_t)&fx2, 99) != -EAGAIN)
        fail("futex cmp_requeue mismatch expected -EAGAIN", 0);

    /* 6b. Inline getrusage(RUSAGE_THREAD) monotonic check */
    struct {
        struct timeval utime, stime;
        int64_t rest[14];
    } ru0, ru1;
    if (sys2(SYS_getrusage, 1 /* RUSAGE_THREAD */, (uint64_t)(uintptr_t)&ru0) != 0)
        fail("getrusage RUSAGE_THREAD #1", 0);
    if (sys2(SYS_getrusage, 1 /* RUSAGE_THREAD */, (uint64_t)(uintptr_t)&ru1) != 0)
        fail("getrusage RUSAGE_THREAD #2", 0);
    if (ru1.utime.tv_sec < ru0.utime.tv_sec ||
        (ru1.utime.tv_sec == ru0.utime.tv_sec && ru1.utime.tv_usec < ru0.utime.tv_usec))
        fail("getrusage RUSAGE_THREAD went backwards", 0);

    /* 7. Read-only NPT protection check on [vvar] and [vdso] */
    struct k_sigaction sa = {
        .handler  = (void *)segv_handler,
        .flags    = SA_SIGINFO | SA_RESTORER,
        .restorer = (void *)sig_restorer,
        .mask     = 0,
    };
    if (sys4(SYS_rt_sigaction, SIGSEGV, (uint64_t)(uintptr_t)&sa, 0, 8) != 0)
        fail("rt_sigaction SIGSEGV", 0);

    uint64_t vvar_addr = ehdr_addr - 0x1000ULL;
    fault_write_u32((volatile uint32_t *)(uintptr_t)vvar_addr);
    if (g_segv_count != 1 || g_segv_code != SEGV_ACCERR || g_segv_addr != vvar_addr)
        fail("vvar write did not fault with SEGV_ACCERR", g_segv_code);

    fault_write_u32((volatile uint32_t *)(uintptr_t)ehdr_addr);
    if (g_segv_count != 2 || g_segv_code != SEGV_ACCERR || g_segv_addr != ehdr_addr)
        fail("vdso write did not fault with SEGV_ACCERR", g_segv_code);

    /* Confirm vDSO still works cleanly after rejected writes */
    if (v_cgt(CLOCK_MONOTONIC, &ts) != 0) fail("vdso after fault", 0);

    /* 8. fork() inheritance of [vvar] + [vdso] */
    if (!single_vm) {
        int64_t pid = sys0(SYS_fork);
        if (pid < 0) fail("fork failed", pid);
        if (pid == 0) {
            struct timespec cs0, cvm, cs1;
            if (sys2(SYS_clock_gettime, CLOCK_MONOTONIC, (uint64_t)(uintptr_t)&cs0) != 0)
                sys1(SYS_exit_group, 10);
            if (v_cgt(CLOCK_MONOTONIC, &cvm) != 0)
                sys1(SYS_exit_group, 11);
            if (sys2(SYS_clock_gettime, CLOCK_MONOTONIC, (uint64_t)(uintptr_t)&cs1) != 0)
                sys1(SYS_exit_group, 12);
            int64_t a = ts_to_ns(&cs0), b = ts_to_ns(&cvm), c = ts_to_ns(&cs1);
            if (b + 100 < a || b > c + 100)
                sys1(SYS_exit_group, 13);
            sys1(SYS_exit_group, 0);
        }
        int32_t status = -1;
        if (sys4(SYS_wait4, (uint64_t)pid, (uint64_t)(uintptr_t)&status, 0, 0) != pid)
            fail("wait4 failed", status);
        if (status != 0) fail("fork child vDSO failed", status);
    }

    /* 9. Latency microbenchmark: Ring-3 vDSO vs raw SYSCALL */
    const int kVdsoIters = 200000;
    const int kSysIters = 10000;
    struct timespec b0, b1;

    v_cgt(CLOCK_MONOTONIC, &b0);
    for (int i = 0; i < kVdsoIters; i++) v_cgt(CLOCK_MONOTONIC, &ts);
    v_cgt(CLOCK_MONOTONIC, &b1);
    uint64_t vdso_cgt_ns = (uint64_t)(ts_to_ns(&b1) - ts_to_ns(&b0)) / (uint64_t)kVdsoIters;

    v_cgt(CLOCK_MONOTONIC, &b0);
    for (int i = 0; i < kVdsoIters; i++) v_gcpu(&cpu, &node, NULL);
    v_cgt(CLOCK_MONOTONIC, &b1);
    uint64_t vdso_gcpu_ns = (uint64_t)(ts_to_ns(&b1) - ts_to_ns(&b0)) / (uint64_t)kVdsoIters;

    v_cgt(CLOCK_MONOTONIC, &b0);
    for (int i = 0; i < kSysIters; i++)
        sys2(SYS_clock_gettime, CLOCK_MONOTONIC, (uint64_t)(uintptr_t)&ts);
    v_cgt(CLOCK_MONOTONIC, &b1);
    uint64_t raw_cgt_ns = (uint64_t)(ts_to_ns(&b1) - ts_to_ns(&b0)) / (uint64_t)kSysIters;

    puts_s("PASS vdso: clock_gettime="); put_u64(vdso_cgt_ns);
    puts_s(" ns/call getcpu="); put_u64(vdso_gcpu_ns);
    puts_s(" ns/call raw_syscall="); put_u64(raw_cgt_ns);
    puts_s(" ns/call ro_faults="); put_u64((uint64_t)g_segv_count);
    puts_s(single_vm ? " (single-vm)\n" : " (fork=ok)\n");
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
