/*
 * Standalone freestanding x86-64 Linux ELF64 witness exercising the EOS EAC
 * bootstrapper kernel contract under AMDHV + liblkd:
 *   1. Non-PID-1 check (getpid() > 1)
 *   2. Fixed mmap at 0x7001_0000_0000 (> 2^46 VA space + lazy NPT at 47-bit GVA)
 *   3. memfd_create(MFD_ALLOW_SEALING) + write + fcntl(F_ADD_SEALS, 0xf)
 *   4. /proc/self/maps verification (confirms 700100000000 mapping visible)
 *   5. Cross-process fork + PTRACE_TRACEME + SIGSTOP (0x137f) + PTRACE_SETOPTIONS
 *      + PTRACE_SYSCALL (0x857f) + PTRACE_PEEKDATA/POKEDATA (0xCC INT3 into RX code!)
 *      + SIGTRAP (0x57f, SI_KERNEL=0x80, rip==int3+1, cs==0x33, ss==0x2b)
 *      + NT_PRSTATUS & NT_PRFPREG GETREGSET/SETREGSET + PTRACE_SINGLESTEP (#DB)
 *      + register injection & clean tracee continuation to exit(42).
 */
#include <stdint.h>
#include <stddef.h>

/* Linux x86-64 syscall numbers */
#define SYS_read          0L
#define SYS_write         1L
#define SYS_close         3L
#define SYS_mmap          9L
#define SYS_munmap        11L
#define SYS_getpid        39L
#define SYS_fork          57L
#define SYS_wait4         61L
#define SYS_fcntl         72L
#define SYS_ptrace        101L
#define SYS_prctl         157L
#define SYS_tgkill        234L
#define SYS_exit_group    231L
#define SYS_openat        257L
#define SYS_memfd_create  319L

#define AT_FDCWD          (-100L)
#define O_RDONLY          0L
#define PROT_READ         1L
#define PROT_WRITE        2L
#define MAP_PRIVATE       0x02L
#define MAP_FIXED         0x10L
#define MAP_ANONYMOUS     0x20L
#define MFD_ALLOW_SEALING 0x0002L
#define F_ADD_SEALS       1033L
#define PR_SET_DUMPABLE   4L

#define SIGTRAP           5L
#define SIGSTOP           19L
#define SI_KERNEL         0x80

#define PTRACE_TRACEME    0L
#define PTRACE_PEEKDATA   2L
#define PTRACE_POKEDATA   5L
#define PTRACE_CONT       7L
#define PTRACE_SINGLESTEP 9L
#define PTRACE_SETOPTIONS 0x4200L
#define PTRACE_GETSIGINFO 0x4202L
#define PTRACE_GETREGSET  0x4204L
#define PTRACE_SETREGSET  0x4205L
#define PTRACE_SYSCALL    24L

#define PTRACE_O_TRACESYSGOOD 0x01L
#define PTRACE_O_TRACEEXEC    0x10L

#define NT_PRSTATUS       1L
#define NT_PRFPREG        2L
#define NT_X86_XSTATE     0x202L

struct iovec {
    void   *iov_base;
    size_t  iov_len;
};

struct user_regs_struct {
    uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10;
    uint64_t r9, r8, rax, rcx, rdx, rsi, rdi, orig_rax;
    uint64_t rip, cs, eflags, rsp, ss;
    uint64_t fs_base, gs_base, ds, es, fs, gs;
};

struct siginfo_min {
    int32_t  si_signo;
    int32_t  si_errno;
    int32_t  si_code;
    int32_t  pad;
    uint64_t si_addr;
    uint8_t  rest[128 - 24];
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
    __asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10) : "rcx", "r11", "memory");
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

static void put_hex(uint64_t v) {
    static const char h[] = "0123456789abcdef";
    char b[19];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) b[2 + i] = h[(v >> (60 - 4 * i)) & 0xF];
    b[18] = '\0';
    puts_s(b);
}

static void fail(const char *msg, uint64_t val) {
    puts_s("FAIL: ");
    puts_s(msg);
    puts_s(" val=");
    put_hex(val);
    puts_s("\n");
    sys1(SYS_exit_group, 1);
}

static int contains_str(const char *hay, size_t hay_len, const char *needle) {
    size_t nlen = slen(needle);
    if (nlen == 0 || hay_len < nlen) return 0;
    for (size_t i = 0; i + nlen <= hay_len; i++) {
        size_t j = 0;
        while (j < nlen && hay[i + j] == needle[j]) j++;
        if (j == nlen) return 1;
    }
    return 0;
}

/* Target function where tracer plants 0xCC (INT3) at entry and injects rdi=100 */
__attribute__((noinline))
static int target_fn(int x) {
    __asm__ volatile("nop\n\tnop\n\tnop\n\t" ::: "memory");
    return x - 58; /* when tracer injects rdi=100, returns 42! */
}

static char g_maps_buf[16384];

void guest_main(void) {
    /* 1. PID > 1 */
    int64_t pid = sys0(SYS_getpid);
    if (pid <= 1) fail("getpid must be > 1 for EAC", (uint64_t)pid);
    puts_s("[PASS 1/5] getpid() > 1: pid="); put_hex((uint64_t)pid); puts_s("\n");

    /* 2. Fixed mmap at 0x7001_0000_0000 (EAC bootstrapper high fixed address) */
    uint64_t hi_addr = 0x700100000000ULL;
    int64_t m = sys6(SYS_mmap, hi_addr, 65536, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, (uint64_t)-1, 0);
    if ((uint64_t)m != hi_addr) fail("mmap(0x700100000000, MAP_FIXED)", (uint64_t)m);
    volatile uint64_t *hi_ptr = (volatile uint64_t *)(uintptr_t)hi_addr;
    hi_ptr[0] = 0xEAC0BEEF12345678ULL;
    hi_ptr[1024] = 0x55AA33CC996600FFULL;
    if (hi_ptr[0] != 0xEAC0BEEF12345678ULL || hi_ptr[1024] != 0x55AA33CC996600FFULL)
        fail("0x700100000000 readback mismatch", hi_ptr[0]);
    puts_s("[PASS 2/5] fixed mmap @ 0x700100000000 (64 KiB) read/write OK\n");

    /* 3. memfd_create(MFD_ALLOW_SEALING) + write + fcntl(F_ADD_SEALS, 0xf) */
    int64_t mfd = sys2(SYS_memfd_create, (uint64_t)(uintptr_t)"eac_test", MFD_ALLOW_SEALING);
    if (mfd < 0) fail("memfd_create", (uint64_t)mfd);
    static const char payload[] = "EAC_PAYLOAD_1234";
    if (sys3(SYS_write, (uint64_t)mfd, (uint64_t)(uintptr_t)payload, 16) != 16)
        fail("memfd write", (uint64_t)mfd);
    int64_t seal_rc = sys3(SYS_fcntl, (uint64_t)mfd, F_ADD_SEALS, 0xF);
    if (seal_rc != 0) fail("fcntl(F_ADD_SEALS, 0xf)", (uint64_t)seal_rc);
    sys1(SYS_close, (uint64_t)mfd);
    puts_s("[PASS 3/5] memfd_create + write + F_ADD_SEALS(0xf) OK\n");

    /* 4. /proc/self/maps lists 700100000000 */
    int64_t maps_fd = sys4(SYS_openat, (uint64_t)AT_FDCWD, (uint64_t)(uintptr_t)"/proc/self/maps", O_RDONLY, 0);
    if (maps_fd < 0) fail("open /proc/self/maps", (uint64_t)maps_fd);
    int64_t nread = sys3(SYS_read, (uint64_t)maps_fd, (uint64_t)(uintptr_t)g_maps_buf, sizeof(g_maps_buf) - 1);
    sys1(SYS_close, (uint64_t)maps_fd);
    if (nread <= 0 || !contains_str(g_maps_buf, (size_t)nread, "700100000000"))
        fail("/proc/self/maps missing 700100000000", (uint64_t)nread);
    sys2(SYS_munmap, hi_addr, 65536);
    puts_s("[PASS 4/5] /proc/self/maps verified 700100000000 VMA OK\n");

    /* 5. Cross-process fork + ptrace + SYSCALL stop + POKEDATA(INT3) + SIGTRAP + SETREGSET + SINGLESTEP */
    uint64_t target_addr = (uint64_t)(uintptr_t)&target_fn;
    int64_t child = sys0(SYS_fork);
    if (child < 0) fail("fork", (uint64_t)child);

    if (child == 0) {
        int64_t mypid = sys0(SYS_getpid);
        sys2(SYS_prctl, PR_SET_DUMPABLE, 0);
        if (sys4(SYS_ptrace, PTRACE_TRACEME, 0, 0, 0) != 0)
            sys1(SYS_exit_group, 10);
        sys3(SYS_tgkill, (uint64_t)mypid, (uint64_t)mypid, SIGSTOP);
        /* Trigger one syscall for PTRACE_SYSCALL verification */
        (void)sys0(SYS_getpid);
        /* Tracer plants INT3 at target_fn entry, injects rdi=100 -> returns 42 */
        int res = target_fn(1);
        sys1(SYS_exit_group, (uint64_t)res);
    }

    /* Tracer parent */
    int32_t status = 0;
    int64_t w = sys4(SYS_wait4, (uint64_t)child, (uint64_t)(uintptr_t)&status, 0, 0);
    if (w != child || status != 0x137f) fail("wait4 initial SIGSTOP (expected 0x137f)", (uint64_t)status);

    if (sys4(SYS_ptrace, PTRACE_SETOPTIONS, (uint64_t)child, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXEC) != 0)
        fail("PTRACE_SETOPTIONS", 0);

    /* Syscall entry stop (getpid) -> 0x857f */
    if (sys4(SYS_ptrace, PTRACE_SYSCALL, (uint64_t)child, 0, 0) != 0)
        fail("PTRACE_SYSCALL", 0);
    w = sys4(SYS_wait4, (uint64_t)child, (uint64_t)(uintptr_t)&status, 0, 0);
    if (w != child || status != 0x857f) fail("wait4 PTRACE_SYSCALL (expected 0x857f)", (uint64_t)status);

    struct user_regs_struct regs;
    struct iovec riov = { &regs, sizeof(regs) };
    if (sys4(SYS_ptrace, PTRACE_GETREGSET, (uint64_t)child, NT_PRSTATUS, (uint64_t)(uintptr_t)&riov) != 0)
        fail("PTRACE_GETREGSET(NT_PRSTATUS) at syscall", 0);
    if (regs.orig_rax != SYS_getpid || regs.cs != 0x33 || regs.ss != 0x2b)
        fail("syscall regs mismatch (orig_rax/cs/ss)", regs.orig_rax);

    /* PEEKDATA + POKEDATA 0xCC (INT3) into child's RX code page */
    uint64_t orig_word = 0;
    if (sys4(SYS_ptrace, PTRACE_PEEKDATA, (uint64_t)child, target_addr, (uint64_t)(uintptr_t)&orig_word) != 0)
        fail("PTRACE_PEEKDATA(target_fn)", target_addr);
    uint64_t patched = (orig_word & ~0xFFULL) | 0xCCULL;
    if (sys4(SYS_ptrace, PTRACE_POKEDATA, (uint64_t)child, target_addr, patched) != 0)
        fail("PTRACE_POKEDATA(INT3)", target_addr);

    /* Continue until child hits INT3 -> SIGTRAP (0x57f) */
    if (sys4(SYS_ptrace, PTRACE_CONT, (uint64_t)child, 0, 0) != 0)
        fail("PTRACE_CONT to INT3", 0);
    w = sys4(SYS_wait4, (uint64_t)child, (uint64_t)(uintptr_t)&status, 0, 0);
    if (w != child || status != 0x57f) fail("wait4 INT3 SIGTRAP (expected 0x57f)", (uint64_t)status);

    struct siginfo_min si;
    if (sys4(SYS_ptrace, PTRACE_GETSIGINFO, (uint64_t)child, 0, (uint64_t)(uintptr_t)&si) != 0)
        fail("PTRACE_GETSIGINFO", 0);
    if (si.si_signo != SIGTRAP || si.si_code != SI_KERNEL)
        fail("INT3 siginfo mismatch (expected signo=5 code=0x80)", (uint64_t)si.si_code);

    if (sys4(SYS_ptrace, PTRACE_GETREGSET, (uint64_t)child, NT_PRSTATUS, (uint64_t)(uintptr_t)&riov) != 0)
        fail("PTRACE_GETREGSET at INT3", 0);
    if (regs.rip != target_addr + 1 || regs.cs != 0x33 || regs.ss != 0x2b)
        fail("INT3 RIP mismatch (expected target_addr+1)", regs.rip);

    /* Check NT_PRFPREG (512-byte FXSAVE) readback */
    uint8_t fpbuf[512];
    struct iovec fpiov = { fpbuf, sizeof(fpbuf) };
    if (sys4(SYS_ptrace, PTRACE_GETREGSET, (uint64_t)child, NT_PRFPREG, (uint64_t)(uintptr_t)&fpiov) != 0)
        fail("PTRACE_GETREGSET(NT_PRFPREG)", 0);
    uint32_t mxcsr = *(uint32_t *)(fpbuf + 24);
    if (mxcsr != 0x1F80) fail("FXSAVE MXCSR mismatch", mxcsr);

    /* Edit both halves of YMM15 in the stopped thread's 832-byte XSAVE.
     * A single NOP must preserve the edit through a full worker handoff. */
    uint8_t xs[840];
    struct iovec xiov = { xs, sizeof(xs) };
    if (sys4(SYS_ptrace, PTRACE_GETREGSET, child, NT_X86_XSTATE, (uintptr_t)&xiov) ||
        xiov.iov_len != 832)
        fail("PTRACE_GETREGSET(NT_X86_XSTATE)", xiov.iov_len);
    xs[512] |= 6;
    xs[160 + 15 * 16] = 0x37;
    xs[576 + 15 * 16] = 0xa9;
    if (sys4(SYS_ptrace, PTRACE_SETREGSET, child, NT_X86_XSTATE, (uintptr_t)&xiov))
        fail("PTRACE_SETREGSET(NT_X86_XSTATE)", 0);

    /* Restore original instruction byte, rewind RIP, inject rdi = 100 */
    if (sys4(SYS_ptrace, PTRACE_POKEDATA, (uint64_t)child, target_addr, orig_word) != 0)
        fail("PTRACE_POKEDATA(restore)", target_addr);
    regs.rip = target_addr;
    regs.rdi = 100;
    if (sys4(SYS_ptrace, PTRACE_SETREGSET, (uint64_t)child, NT_PRSTATUS, (uint64_t)(uintptr_t)&riov) != 0)
        fail("PTRACE_SETREGSET", 0);

    /* Test hardware PTRACE_SINGLESTEP (RFLAGS.TF -> #DB -> SIGTRAP) */
    if (sys4(SYS_ptrace, PTRACE_SINGLESTEP, (uint64_t)child, 0, 0) != 0)
        fail("PTRACE_SINGLESTEP", 0);
    w = sys4(SYS_wait4, (uint64_t)child, (uint64_t)(uintptr_t)&status, 0, 0);
    if (w != child || status != 0x57f) fail("wait4 SINGLESTEP (expected 0x57f)", (uint64_t)status);
    if (sys4(SYS_ptrace, PTRACE_GETREGSET, (uint64_t)child, NT_PRSTATUS, (uint64_t)(uintptr_t)&riov) != 0)
        fail("PTRACE_GETREGSET after SINGLESTEP", 0);
    if (regs.rip <= target_addr) fail("SINGLESTEP did not advance RIP", regs.rip);
    xs[160 + 15 * 16] = xs[576 + 15 * 16] = 0;
    if (sys4(SYS_ptrace, PTRACE_GETREGSET, child, NT_X86_XSTATE, (uintptr_t)&xiov) ||
        xs[160 + 15 * 16] != 0x37 || xs[576 + 15 * 16] != 0xa9)
        fail("YMM15 after SINGLESTEP", 0);

    /* Continue child to exit(42) */
    if (sys4(SYS_ptrace, PTRACE_CONT, (uint64_t)child, 0, 0) != 0)
        fail("PTRACE_CONT to exit", 0);
    w = sys4(SYS_wait4, (uint64_t)child, (uint64_t)(uintptr_t)&status, 0, 0);
    if (w != child || status != (42 << 8)) fail("child exit status (expected 42<<8)", (uint64_t)status);

    puts_s("[PASS 5/5] ptrace EAC contract (SIGSTOP/TRACESYSGOOD/POKEDATA INT3/SIGTRAP/FXSAVE/SETREGSET/SINGLESTEP/exit=42) OK!\n");
    puts_s("ALL EAC PTRACE READINESS CHECKS PASSED!\n");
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
