/*
 * Minimal freestanding x86-64 Linux ELF64 guest test & syscall benchmark.
 *
 * Exercises the core Linux x86-64 ABI primitives needed for userland Linux / Wine:
 *   1. write(1, ...)                 - Linux SYSCALL ABI + zero-copy host read of guest memory
 *   2. arch_prctl(ARCH_SET_FS/GET_FS)- TLS base setup + native Ring-3 %fs:offset loads + host writeback
 *   3. getpid()                      - Return-value propagation + 10,000-iter SYSCALL round-trip benchmark
 *   4. exit_group(0)                 - Clean process termination
 */
#include <stdint.h>
#include <stddef.h>

#define SYS_write       1L
#define SYS_getpid      39L
#define SYS_arch_prctl  158L
#define SYS_exit_group  231L

#define ARCH_SET_FS     0x1002UL
#define ARCH_GET_FS     0x1003UL

static inline int64_t syscall0(int64_t nr)
{
    int64_t ret;
    __asm__ volatile(
        "syscall"
        : "=a"(ret)
        : "a"(nr)
        : "rcx", "r11", "memory"
    );
    return ret;
}

static inline int64_t syscall1(int64_t nr, uint64_t a1)
{
    int64_t ret;
    __asm__ volatile(
        "syscall"
        : "=a"(ret)
        : "a"(nr), "D"(a1)
        : "rcx", "r11", "memory"
    );
    return ret;
}

static inline int64_t syscall2(int64_t nr, uint64_t a1, uint64_t a2)
{
    int64_t ret;
    __asm__ volatile(
        "syscall"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2)
        : "rcx", "r11", "memory"
    );
    return ret;
}

static inline int64_t syscall3(int64_t nr, uint64_t a1, uint64_t a2, uint64_t a3)
{
    int64_t ret;
    __asm__ volatile(
        "syscall"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3)
        : "rcx", "r11", "memory"
    );
    return ret;
}

static inline uint64_t rdtsc_ordered(void)
{
    uint32_t lo, hi;
    __asm__ volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static size_t cstrlen(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

static void write_str(const char *s)
{
    (void)syscall3(SYS_write, 1, (uint64_t)(uintptr_t)s, cstrlen(s));
}

static void write_u64(uint64_t v)
{
    char buf[32];
    int i = 31;
    buf[i] = '\0';
    if (v == 0) {
        buf[--i] = '0';
    } else {
        while (v > 0) {
            buf[--i] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    write_str(&buf[i]);
}

static void write_hex64(uint64_t v)
{
    static const char hex[] = "0123456789abcdef";
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++)
        buf[2 + i] = hex[(v >> (60 - 4 * i)) & 0xF];
    buf[18] = '\0';
    write_str(buf);
}

struct tls_tcb {
    uint64_t self_ptr;
    uint64_t canary;
    uint64_t magic;
};

static struct tls_tcb g_tls;

static uint64_t parse_u64(const char *s)
{
    uint64_t v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        while (*s) {
            uint64_t d;
            if (*s >= '0' && *s <= '9')      d = (uint64_t)(*s - '0');
            else if (*s >= 'a' && *s <= 'f') d = (uint64_t)(*s - 'a' + 10);
            else if (*s >= 'A' && *s <= 'F') d = (uint64_t)(*s - 'A' + 10);
            else break;
            v = (v << 4) | d;
            s++;
        }
        return v;
    }
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (uint64_t)(*s - '0');
        s++;
    }
    return v;
}

void guest_main(uint64_t *sp)
{
    uint64_t argc = sp[0];
    const char **argv = (const char **)&sp[1];
    uint64_t bench_iters = 10000;
    uint64_t shared_hva_va = 0;
    if (argc >= 2 && argv[1] != NULL && argv[1][0] != '\0')
        bench_iters = parse_u64(argv[1]);
    if (argc >= 3 && argv[2] != NULL && argv[2][0] != '\0')
        shared_hva_va = parse_u64(argv[2]);

    /* 1. Standard Linux write(1, ...) */
    write_str("Hello from x86_64 Linux ELF via AMDHV!\n");

    /* 2. TLS test: arch_prctl(ARCH_SET_FS) + hardware %fs:offset loads + ARCH_GET_FS */
    g_tls.self_ptr = (uint64_t)(uintptr_t)&g_tls;
    g_tls.canary   = 0xDEADBEEFCAFEBABEULL;
    g_tls.magic    = 0x1337C0DE55AA9900ULL;

    int64_t rc = syscall2(SYS_arch_prctl, ARCH_SET_FS, g_tls.self_ptr);
    if (rc != 0) {
        write_str("FAIL: arch_prctl(ARCH_SET_FS) returned non-zero\n");
        syscall1(SYS_exit_group, 1);
    }

    uint64_t fs0 = 0, fs8 = 0, fs16 = 0;
    __asm__ volatile("movq %%fs:0, %0"  : "=r"(fs0));
    __asm__ volatile("movq %%fs:8, %0"  : "=r"(fs8));
    __asm__ volatile("movq %%fs:16, %0" : "=r"(fs16));

    uint64_t got_fs = 0;
    rc = syscall2(SYS_arch_prctl, ARCH_GET_FS, (uint64_t)(uintptr_t)&got_fs);
    if (rc != 0 || fs0 != g_tls.self_ptr || fs8 != g_tls.canary ||
        fs16 != g_tls.magic || got_fs != g_tls.self_ptr) {
        write_str("FAIL: TLS verification mismatch! fs0=");
        write_hex64(fs0);
        write_str(" got_fs=");
        write_hex64(got_fs);
        write_str("\n");
        syscall1(SYS_exit_group, 2);
    }

    write_str("  [guest] TLS verified: FS_BASE=");
    write_hex64(fs0);
    write_str(" canary=");
    write_hex64(fs8);
    write_str(" magic=");
    write_hex64(fs16);
    write_str("\n");

    /* 3. getpid() check */
    int64_t pid = syscall0(SYS_getpid);
    if (pid <= 0) {
        write_str("FAIL: getpid() returned invalid pid\n");
        syscall1(SYS_exit_group, 3);
    }
    write_str("  [guest] getpid() = ");
    write_u64((uint64_t)pid);
    write_str("\n");

    /* 3b. Direct 47-bit 1:1 GVA == GPA == HVA zero-copy shared page test */
    if (shared_hva_va != 0) {
        volatile uint64_t *slot = (volatile uint64_t *)(uintptr_t)shared_hva_va;
        uint64_t before = *slot;
        if (before != 0xCAFE000000000001ULL) {
            write_str("FAIL: 1:1 HVA==GPA==GVA shared page magic mismatch\n");
            syscall1(SYS_exit_group, 5);
        }
        *slot = before + 1;
        write_str("  [guest] 1:1 GVA==GPA==HVA @ ");
        write_hex64(shared_hva_va);
        write_str(": read ");
        write_hex64(before);
        write_str(" -> wrote ");
        write_hex64(before + 1);
        write_str("\n");
    }

    /* 4. Raw SYSCALL round-trip benchmark: N tight getpid() syscalls */
    uint64_t t0 = rdtsc_ordered();
    int64_t acc = 0;
    for (uint64_t i = 0; i < bench_iters; i++)
        acc ^= syscall0(SYS_getpid);
    uint64_t t1 = rdtsc_ordered();

    uint64_t cycles = t1 - t0;
    uint64_t avg_cycles = bench_iters ? (cycles / bench_iters) : 0;

    /* Sanity check: even N -> acc == 0, odd N -> acc == pid */
    int64_t expected_acc = (bench_iters & 1ULL) ? pid : 0;
    if (acc != expected_acc) {
        write_str("FAIL: getpid() benchmark accumulator mismatch\n");
        syscall1(SYS_exit_group, 4);
    }

    write_str("  [guest] bench: ");
    write_u64(bench_iters);
    write_str(" x getpid() in ");
    write_u64(cycles);
    write_str(" TSC cycles (~");
    write_u64(avg_cycles);
    write_str(" cyc/syscall)\n");

    /* 5. Clean Linux exit_group(0) */
    syscall1(SYS_exit_group, 0);
    for (;;)
        __asm__ volatile("ud2");
}

__attribute__((naked, section(".text.start")))
void _start(void)
{
    /* Standard Linux x86-64 entry ABI: RSP points to argc (16-byte aligned).
     * Pass original RSP as arg1 (RDI), align RSP to 16-byte boundary before call. */
    __asm__ volatile(
        "movq %rsp, %rdi\n\t"
        "andq $-16, %rsp\n\t"
        "call guest_main\n\t"
        "ud2\n\t"
    );
}
