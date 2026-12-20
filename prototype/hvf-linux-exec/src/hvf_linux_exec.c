/*
 * hvf_linux_exec.c - Phase 1 PoC: Run unmodified x86-64 Linux ELF64 binaries
 * natively in Ring 3 via macOS Hypervisor.framework (AMDHV on AMD Ryzen/SVM),
 * trapping Linux SYSCALL into a macOS host dispatcher over zero-copy shared RAM.
 *
 * Supports three SYSCALL interception mechanisms for head-to-head benchmarking:
 *   1. lstar-hlt    : EFER.SCE=1, LSTAR Ring-0 trampoline (hlt; sysretq)     -> VMX_REASON_HLT
 *   2. lstar-vmcall : EFER.SCE=1, LSTAR Ring-0 trampoline (vmmcall; sysretq) -> VMX_REASON_VMCALL
 *   3. ud           : EFER.SCE=0, EXC_BITMAP bit 6 (#UD) directly in Ring 3  -> VMX_REASON_EXC_NMI
 */
#include <Hypervisor/Hypervisor.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---- Minimal ELF64 definitions (macOS has no <elf.h>) ---- */
#define EI_NIDENT 16
#define ET_EXEC   2
#define EM_X86_64 62
#define PT_LOAD   1
#define PF_X      0x1
#define PF_W      0x2
#define PF_R      0x4

typedef struct {
    uint8_t  e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

/* ---- x86-64 architectural constants ---- */
#define GUEST_PAGE_SIZE  0x1000ULL
#define GUEST_RAM_SIZE   (16ULL * 1024 * 1024) /* 16 MiB zero-copy shared guest RAM */

#define GDT_GPA          0x00001000ULL
#define TSS_GPA          0x00001100ULL
#define TRAMP_GPA        0x00002000ULL
#define PT_POOL_START    0x00010000ULL
#define PT_POOL_END      0x00050000ULL /* 64 pages = 256 KiB for guest page tables */

#define STACK_BASE_GVA   0x00800000ULL
#define STACK_SIZE       0x00100000ULL /* 1 MiB stack */
#define STACK_TOP_GVA    (STACK_BASE_GVA + STACK_SIZE)

/* High canonical kernel-half address for supervisor-only Ring-0 LSTAR stub */
#define LSTAR_BASE_GVA   0xFFFF800000010000ULL
#define LSTAR_HLT_GVA    (LSTAR_BASE_GVA + 0x00ULL)
#define LSTAR_VMCALL_GVA (LSTAR_BASE_GVA + 0x10ULL)

/* Guest 4-level page table flags */
#define PTE_P   (1ULL << 0)
#define PTE_RW  (1ULL << 1)
#define PTE_US  (1ULL << 2)
#define PTE_NX  (1ULL << 63)

/* Control register & EFER bits */
#define CR0_PE  (1ULL << 0)
#define CR0_MP  (1ULL << 1)
#define CR0_ET  (1ULL << 4)
#define CR0_NE  (1ULL << 5)
#define CR0_WP  (1ULL << 16)
#define CR0_PG  (1ULL << 31)

#define CR4_PAE        (1ULL << 5)
#define CR4_OSFXSR     (1ULL << 9)
#define CR4_OSXMMEXCPT (1ULL << 10)

#define EFER_SCE (1ULL << 0)
#define EFER_LME (1ULL << 8)
#define EFER_LMA (1ULL << 10)
#define EFER_NXE (1ULL << 11)

/* MSRs */
#define MSR_STAR           0xC0000081U
#define MSR_LSTAR          0xC0000082U
#define MSR_CSTAR          0xC0000083U
#define MSR_SFMASK         0xC0000084U
#define MSR_FS_BASE        0xC0000100U
#define MSR_GS_BASE        0xC0000101U
#define MSR_KERNEL_GS_BASE 0xC0000102U

/* Linux x86-64 syscalls */
#define LINUX_SYS_write      1L
#define LINUX_SYS_getpid     39L
#define LINUX_SYS_exit       60L
#define LINUX_SYS_arch_prctl 158L
#define LINUX_SYS_exit_group 231L

#define LINUX_ARCH_SET_FS    0x1002ULL
#define LINUX_ARCH_GET_FS    0x1003ULL
#define LINUX_ENOSYS         38L
#define LINUX_EFAULT         14L
#define LINUX_EINVAL         22L
#define LINUX_EBADF          9L

typedef enum {
    TRAP_LSTAR_HLT = 0,
    TRAP_LSTAR_VMCALL,
    TRAP_UD_RING3,
} trap_mode_t;

static const char *trap_mode_name(trap_mode_t m)
{
    switch (m) {
    case TRAP_LSTAR_HLT:    return "lstar-hlt";
    case TRAP_LSTAR_VMCALL: return "lstar-vmcall";
    case TRAP_UD_RING3:     return "ud-ring3";
    }
    return "unknown";
}

typedef struct {
    uint64_t syscalls_total;
    uint64_t getpid_bench_count;
    uint64_t irq_exits;
    uint64_t bench_ns;
    int      exit_code;
    bool     ok;
} run_stats_t;

/* ---- HVF helpers ---- */
static uint64_t cap2ctrl(uint64_t cap, uint64_t ctrl)
{
    return (ctrl | (cap & 0xffffffffULL)) & (cap >> 32);
}

static uint64_t rvmcs(hv_vcpuid_t v, uint32_t f)
{
    uint64_t x = 0;
    hv_return_t r = hv_vmx_vcpu_read_vmcs(v, f, &x);
    if (r != HV_SUCCESS)
        fprintf(stderr, "error: hv_vmx_vcpu_read_vmcs(%#x) = %#x\n", f, (unsigned)r);
    return x;
}

static void wvmcs(hv_vcpuid_t v, uint32_t f, uint64_t x)
{
    hv_return_t r = hv_vmx_vcpu_write_vmcs(v, f, x);
    if (r != HV_SUCCESS)
        fprintf(stderr, "error: hv_vmx_vcpu_write_vmcs(%#x, %#" PRIx64 ") = %#x\n", f, x, (unsigned)r);
}

static uint64_t rreg(hv_vcpuid_t v, hv_x86_reg_t r)
{
    uint64_t x = 0;
    hv_return_t k = hv_vcpu_read_register(v, r, &x);
    if (k != HV_SUCCESS)
        fprintf(stderr, "error: hv_vcpu_read_register(%d) = %#x\n", (int)r, (unsigned)k);
    return x;
}

static void wreg(hv_vcpuid_t v, hv_x86_reg_t r, uint64_t x)
{
    hv_return_t k = hv_vcpu_write_register(v, r, x);
    if (k != HV_SUCCESS)
        fprintf(stderr, "error: hv_vcpu_write_register(%d) = %#x\n", (int)r, (unsigned)k);
}

/* ---- Guest 4-level page table builder ---- */
typedef struct {
    uint8_t *ram;
    uint64_t pml4_gpa;
    uint64_t next_pt_gpa;
} pt_builder_t;

static uint64_t pt_alloc_page(pt_builder_t *pt)
{
    if (pt->next_pt_gpa + GUEST_PAGE_SIZE > PT_POOL_END) {
        fprintf(stderr, "error: guest page-table pool exhausted\n");
        exit(1);
    }
    uint64_t gpa = pt->next_pt_gpa;
    pt->next_pt_gpa += GUEST_PAGE_SIZE;
    memset(pt->ram + gpa, 0, GUEST_PAGE_SIZE);
    return gpa;
}

static void pt_init(pt_builder_t *pt, uint8_t *ram)
{
    pt->ram = ram;
    pt->next_pt_gpa = PT_POOL_START;
    pt->pml4_gpa = pt_alloc_page(pt);
}

static void pt_map_4k(pt_builder_t *pt, uint64_t gva, uint64_t gpa, uint64_t leaf_flags)
{
    uint64_t *tbl = (uint64_t *)(pt->ram + pt->pml4_gpa);
    uint64_t upper_flags = PTE_P | PTE_RW | ((leaf_flags & PTE_US) ? PTE_US : 0);

    for (int level = 4; level >= 2; level--) {
        unsigned idx = (unsigned)((gva >> (12 + 9 * (level - 1))) & 0x1FFULL);
        if (!(tbl[idx] & PTE_P)) {
            uint64_t next = pt_alloc_page(pt);
            tbl[idx] = next | upper_flags;
        } else if (leaf_flags & PTE_US) {
            tbl[idx] |= PTE_US;
        }
        uint64_t next_gpa = tbl[idx] & 0x000FFFFFFFFFF000ULL;
        tbl = (uint64_t *)(pt->ram + next_gpa);
    }
    unsigned pte_idx = (unsigned)((gva >> 12) & 0x1FFULL);
    tbl[pte_idx] = (gpa & 0x000FFFFFFFFFF000ULL) | leaf_flags;
}

static void pt_map_range(pt_builder_t *pt, uint64_t gva, uint64_t gpa, uint64_t len, uint64_t leaf_flags)
{
    uint64_t start = gva & ~(GUEST_PAGE_SIZE - 1);
    uint64_t end   = (gva + len + GUEST_PAGE_SIZE - 1) & ~(GUEST_PAGE_SIZE - 1);
    for (uint64_t va = start; va < end; va += GUEST_PAGE_SIZE)
        pt_map_4k(pt, va, gpa + (va - start), leaf_flags);
}

/* ---- Zero-copy guest memory access (GVA == GPA within guest_ram) ---- */
static void *guest_ptr(uint8_t *ram, uint64_t gva, uint64_t len)
{
    if (gva >= GUEST_RAM_SIZE || len > GUEST_RAM_SIZE - gva)
        return NULL;
    return ram + gva;
}

/* ---- Load ELF64 static executable into zero-copy guest RAM ---- */
static int load_elf64(const char *path, uint8_t *ram, pt_builder_t *pt, uint64_t *out_entry)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "error: open(%s): %s\n", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        fprintf(stderr, "error: invalid ELF file %s\n", path);
        close(fd);
        return -1;
    }
    uint8_t *file = malloc((size_t)st.st_size);
    if (!file) {
        close(fd);
        return -1;
    }
    if (read(fd, file, (size_t)st.st_size) != st.st_size) {
        fprintf(stderr, "error: read(%s) failed\n", path);
        free(file);
        close(fd);
        return -1;
    }
    close(fd);

    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)file;
    if (memcmp(eh->e_ident, "\x7f""ELF", 4) != 0 || eh->e_ident[4] != 2 ||
        eh->e_type != ET_EXEC || eh->e_machine != EM_X86_64) {
        fprintf(stderr, "error: %s is not an x86-64 ELF64 ET_EXEC binary\n", path);
        free(file);
        return -1;
    }

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(file + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0)
            continue;
        if (ph->p_vaddr + ph->p_memsz > GUEST_RAM_SIZE) {
            fprintf(stderr, "error: PT_LOAD[%u] vaddr=%#" PRIx64 " memsz=%#" PRIx64 " exceeds guest RAM\n",
                    i, ph->p_vaddr, ph->p_memsz);
            free(file);
            return -1;
        }
        uint64_t seg_start = ph->p_vaddr & ~(GUEST_PAGE_SIZE - 1);
        uint64_t seg_end   = (ph->p_vaddr + ph->p_memsz + GUEST_PAGE_SIZE - 1) & ~(GUEST_PAGE_SIZE - 1);
        memset(ram + seg_start, 0, seg_end - seg_start);
        if (ph->p_filesz > 0)
            memcpy(ram + ph->p_vaddr, file + ph->p_offset, ph->p_filesz);

        uint64_t flags = PTE_P | PTE_US;
        if (ph->p_flags & PF_W)
            flags |= PTE_RW;
        if (!(ph->p_flags & PF_X))
            flags |= PTE_NX;
        pt_map_range(pt, seg_start, seg_start, seg_end - seg_start, flags);
    }

    *out_entry = eh->e_entry;
    free(file);
    return 0;
}

/* ---- Initialize GDT, TSS64, and Ring-0 LSTAR trampolines ---- */
static void setup_system_structures(uint8_t *ram, pt_builder_t *pt)
{
    /* GDT matching SYSCALL/SYSRET STAR layout:
     *   0x00: null
     *   0x08: Ring-0 64-bit code  (STAR[47:32] = 0x08)
     *   0x10: Ring-0 data         (STAR[47:32] + 8 = 0x10)
     *   0x18: Ring-3 32-bit code  (STAR[63:48] = 0x18)
     *   0x20: Ring-3 data         (STAR[63:48] + 8  | 3 = 0x23)
     *   0x28: Ring-3 64-bit code  (STAR[63:48] + 16 | 3 = 0x2B)
     *   0x30: 64-bit TSS (16 bytes)
     */
    uint64_t *gdt = (uint64_t *)(ram + GDT_GPA);
    gdt[0] = 0x0000000000000000ULL;
    gdt[1] = 0x00AF9A000000FFFFULL; /* 0x08: R0 CS64 */
    gdt[2] = 0x00CF92000000FFFFULL; /* 0x10: R0 DS   */
    gdt[3] = 0x00CFFA000000FFFFULL; /* 0x18: R3 CS32 */
    gdt[4] = 0x00CFF2000000FFFFULL; /* 0x20: R3 DS   */
    gdt[5] = 0x00AFFA000000FFFFULL; /* 0x28: R3 CS64 */

    uint64_t tss_base = TSS_GPA;
    uint64_t tss_lim  = 0x67ULL;
    gdt[6] = (tss_lim & 0xFFFFULL) |
             ((tss_base & 0xFFFFFFULL) << 16) |
             (0x8BULL << 40) | /* Present, DPL=0, 64-bit busy TSS */
             (((tss_base >> 24) & 0xFFULL) << 56);
    gdt[7] = (tss_base >> 32) & 0xFFFFFFFFULL;

    /* Map GDT/TSS page supervisor-only */
    pt_map_4k(pt, GDT_GPA, GDT_GPA, PTE_P | PTE_RW | PTE_NX);

    /* Supervisor-only Ring-0 LSTAR trampoline stubs */
    uint8_t *tramp = ram + TRAMP_GPA;
    memset(tramp, 0xCC, GUEST_PAGE_SIZE); /* int3 fill for safety */

    /* +0x00: hlt; sysretq */
    static const uint8_t kStubHlt[] = { 0xF4, 0x48, 0x0F, 0x07 };
    memcpy(tramp + 0x00, kStubHlt, sizeof(kStubHlt));

    /* +0x10: vmmcall; sysretq */
    static const uint8_t kStubVmmcall[] = { 0x0F, 0x01, 0xD9, 0x48, 0x0F, 0x07 };
    memcpy(tramp + 0x10, kStubVmmcall, sizeof(kStubVmmcall));

    /* Map LSTAR page supervisor-only executable (US=0, RW=0, NX=0) */
    pt_map_4k(pt, LSTAR_BASE_GVA, TRAMP_GPA, PTE_P);
}

/* ---- Build initial Linux x86-64 SysV ABI stack (argc, argv, envp, auxv) ---- */
static uint64_t setup_linux_stack(uint8_t *ram, pt_builder_t *pt, const char *elf_path,
                                  const char *bench_iters_arg, const char *shared_va_arg)
{
    pt_map_range(pt, STACK_BASE_GVA, STACK_BASE_GVA, STACK_SIZE, PTE_P | PTE_RW | PTE_US | PTE_NX);

    uint64_t sp = STACK_TOP_GVA - 0x100;

    /* Place argument strings near top of stack */
    size_t len0 = strlen(elf_path) + 1;
    sp -= len0;
    uint64_t argv0_gva = sp;
    memcpy(ram + argv0_gva, elf_path, len0);

    uint64_t argv1_gva = 0, argv2_gva = 0;
    uint64_t argc = 1;
    if (bench_iters_arg) {
        size_t len1 = strlen(bench_iters_arg) + 1;
        sp -= len1;
        argv1_gva = sp;
        memcpy(ram + argv1_gva, bench_iters_arg, len1);
        argc = 2;
        if (shared_va_arg) {
            size_t len2 = strlen(shared_va_arg) + 1;
            sp -= len2;
            argv2_gva = sp;
            memcpy(ram + argv2_gva, shared_va_arg, len2);
            argc = 3;
        }
    }

    /* Align down and push auxv, envp, argv, argc so final RSP is 16-byte aligned */
    uint64_t words[16];
    int nw = 0;
    words[nw++] = argc;
    words[nw++] = argv0_gva;
    if (argc >= 2)
        words[nw++] = argv1_gva;
    if (argc >= 3)
        words[nw++] = argv2_gva;
    words[nw++] = 0;      /* argv NULL */
    words[nw++] = 0;      /* envp NULL */
    words[nw++] = 6;      /* AT_PAGESZ */
    words[nw++] = GUEST_PAGE_SIZE;
    words[nw++] = 0;      /* AT_NULL */
    words[nw++] = 0;

    sp &= ~0xFULL;
    sp -= (uint64_t)nw * 8;
    sp &= ~0xFULL;
    memcpy(ram + sp, words, (size_t)nw * 8);
    return sp;
}

/* ---- Configure vCPU in 64-bit Long Mode Ring 3 ---- */
static void configure_vcpu_long_mode_ring3(hv_vcpuid_t v, uint64_t pml4_gpa,
                                           uint64_t entry_rip, uint64_t initial_rsp,
                                           trap_mode_t mode)
{
    uint64_t cap_pin = 0, cap_proc = 0, cap_proc2 = 0, cap_entry = 0, cap_exit = 0;
    hv_vmx_read_capability(HV_VMX_CAP_PINBASED, &cap_pin);
    hv_vmx_read_capability(HV_VMX_CAP_PROCBASED, &cap_proc);
    hv_vmx_read_capability(HV_VMX_CAP_PROCBASED2, &cap_proc2);
    hv_vmx_read_capability(HV_VMX_CAP_ENTRY, &cap_entry);
    hv_vmx_read_capability(HV_VMX_CAP_EXIT, &cap_exit);

    wvmcs(v, VMCS_CTRL_PIN_BASED, cap2ctrl(cap_pin, 0));
    wvmcs(v, VMCS_CTRL_CPU_BASED, cap2ctrl(cap_proc, CPU_BASED_HLT) | CPU_BASED_SECONDARY_CTLS);
    wvmcs(v, VMCS_CTRL_CPU_BASED2, cap2ctrl(cap_proc2, 0));
    wvmcs(v, VMCS_CTRL_VMENTRY_CONTROLS, cap2ctrl(cap_entry, VMENTRY_GUEST_IA32E));
    wvmcs(v, VMCS_CTRL_VMEXIT_CONTROLS, cap2ctrl(cap_exit, 0));

    /* Intercept #DF(8), #GP(13), #PF(14) for diagnostics, plus #UD(6) in ud-ring3 mode */
    uint32_t exc_bitmap = (1u << 8) | (1u << 13) | (1u << 14);
    if (mode == TRAP_UD_RING3)
        exc_bitmap |= (1u << 6);
    wvmcs(v, VMCS_CTRL_EXC_BITMAP, exc_bitmap);

    /* Enable native syscall/TLS MSRs */
    static const uint32_t kNativeMsrs[] = {
        MSR_STAR, MSR_LSTAR, MSR_CSTAR, MSR_SFMASK,
        MSR_FS_BASE, MSR_GS_BASE, MSR_KERNEL_GS_BASE
    };
    for (size_t i = 0; i < sizeof(kNativeMsrs) / sizeof(kNativeMsrs[0]); i++)
        hv_vcpu_enable_native_msr(v, kNativeMsrs[i], true);

    bool use_lstar = (mode == TRAP_LSTAR_HLT || mode == TRAP_LSTAR_VMCALL);
    uint64_t efer = EFER_LME | EFER_LMA | EFER_NXE | (use_lstar ? EFER_SCE : 0);
    uint64_t cr0  = CR0_PE | CR0_MP | CR0_ET | CR0_NE | CR0_WP | CR0_PG;
    uint64_t cr4  = CR4_PAE | CR4_OSFXSR | CR4_OSXMMEXCPT;

    wvmcs(v, VMCS_GUEST_IA32_EFER, efer);
    wvmcs(v, VMCS_GUEST_CR4, cr4);
    wvmcs(v, VMCS_CTRL_CR4_MASK, 0);
    wvmcs(v, VMCS_CTRL_CR4_SHADOW, cr4);
    wvmcs(v, VMCS_GUEST_CR3, pml4_gpa);
    /* Write CR0 (with PE=1) BEFORE SS_AR so AMDHV derives VMCB.save.cpl = SS.DPL = 3 */
    wvmcs(v, VMCS_GUEST_CR0, cr0);
    wvmcs(v, VMCS_CTRL_CR0_MASK, 0);
    wvmcs(v, VMCS_CTRL_CR0_SHADOW, cr0);

    /* Ring-3 64-bit CS (0x2B): L=1, D=0, DPL=3, P=1, S=1, Type=0xB, G=1 -> 0xA0FB */
    wvmcs(v, VMCS_GUEST_CS, 0x2B);
    wvmcs(v, VMCS_GUEST_CS_BASE, 0);
    wvmcs(v, VMCS_GUEST_CS_LIMIT, 0xFFFFFFFFU);
    wvmcs(v, VMCS_GUEST_CS_AR, 0xA0FB);

    /* Ring-3 Data SS/DS/ES/FS/GS (0x23): D=1, DPL=3, P=1, S=1, Type=0x3, G=1 -> 0xC0F3 */
    static const struct { uint32_t sel, base, lim, ar; } kDataSegs[] = {
        { VMCS_GUEST_SS, VMCS_GUEST_SS_BASE, VMCS_GUEST_SS_LIMIT, VMCS_GUEST_SS_AR },
        { VMCS_GUEST_DS, VMCS_GUEST_DS_BASE, VMCS_GUEST_DS_LIMIT, VMCS_GUEST_DS_AR },
        { VMCS_GUEST_ES, VMCS_GUEST_ES_BASE, VMCS_GUEST_ES_LIMIT, VMCS_GUEST_ES_AR },
        { VMCS_GUEST_FS, VMCS_GUEST_FS_BASE, VMCS_GUEST_FS_LIMIT, VMCS_GUEST_FS_AR },
        { VMCS_GUEST_GS, VMCS_GUEST_GS_BASE, VMCS_GUEST_GS_LIMIT, VMCS_GUEST_GS_AR },
    };
    for (size_t i = 0; i < sizeof(kDataSegs) / sizeof(kDataSegs[0]); i++) {
        wvmcs(v, kDataSegs[i].sel, 0x23);
        wvmcs(v, kDataSegs[i].base, 0);
        wvmcs(v, kDataSegs[i].lim, 0xFFFFFFFFU);
        wvmcs(v, kDataSegs[i].ar, 0xC0F3);
    }

    /* 64-bit TSS & unusable LDTR */
    wvmcs(v, VMCS_GUEST_TR, 0x30);
    wvmcs(v, VMCS_GUEST_TR_BASE, TSS_GPA);
    wvmcs(v, VMCS_GUEST_TR_LIMIT, 0x67);
    wvmcs(v, VMCS_GUEST_TR_AR, 0x008B);

    wvmcs(v, VMCS_GUEST_LDTR, 0);
    wvmcs(v, VMCS_GUEST_LDTR_BASE, 0);
    wvmcs(v, VMCS_GUEST_LDTR_LIMIT, 0);
    wvmcs(v, VMCS_GUEST_LDTR_AR, 0x10000);

    wvmcs(v, VMCS_GUEST_GDTR_BASE, GDT_GPA);
    wvmcs(v, VMCS_GUEST_GDTR_LIMIT, 0x3F);
    wvmcs(v, VMCS_GUEST_IDTR_BASE, 0);
    wvmcs(v, VMCS_GUEST_IDTR_LIMIT, 0);

    /* Configure SYSCALL/SYSRET MSRs */
    uint64_t star = (0x18ULL << 48) | (0x08ULL << 32);
    uint64_t lstar = (mode == TRAP_LSTAR_VMCALL) ? LSTAR_VMCALL_GVA : LSTAR_HLT_GVA;
    hv_vcpu_write_msr(v, MSR_STAR, star);
    hv_vcpu_write_msr(v, MSR_LSTAR, lstar);
    hv_vcpu_write_msr(v, MSR_CSTAR, 0);
    hv_vcpu_write_msr(v, MSR_SFMASK, 0x4700ULL);
    hv_vcpu_write_msr(v, MSR_FS_BASE, 0);
    hv_vcpu_write_msr(v, MSR_GS_BASE, 0);
    hv_vcpu_write_msr(v, MSR_KERNEL_GS_BASE, 0);

    wreg(v, HV_X86_RFLAGS, 0x202ULL);
    wreg(v, HV_X86_RSP, initial_rsp);
    wreg(v, HV_X86_RIP, entry_rip);
}

/* ---- Dispatch a trapped Linux x86-64 SYSCALL ---- */
static bool handle_linux_syscall(hv_vcpuid_t v, uint8_t *ram, pid_t host_pid,
                                 uint64_t expected_bench_iters,
                                 uint64_t *bench_start_ns, uint64_t *bench_end_ns,
                                 run_stats_t *st)
{
    int64_t  nr = (int64_t)rreg(v, HV_X86_RAX);
    uint64_t a1 = rreg(v, HV_X86_RDI);
    uint64_t a2 = rreg(v, HV_X86_RSI);
    uint64_t a3 = rreg(v, HV_X86_RDX);
    int64_t  ret = -LINUX_ENOSYS;

    st->syscalls_total++;

    switch (nr) {
    case LINUX_SYS_write: {
        int fd = (int)a1;
        if (fd != 1 && fd != 2) {
            ret = -LINUX_EBADF;
            break;
        }
        void *buf = guest_ptr(ram, a2, a3);
        if (!buf) {
            ret = -LINUX_EFAULT;
            break;
        }
        ssize_t w = write(fd, buf, (size_t)a3);
        ret = (w < 0) ? -(int64_t)errno : (int64_t)w;
        break;
    }
    case LINUX_SYS_getpid: {
        /* Call #1 is the functional test; calls #2..(expected_bench_iters+1) are the tight loop */
        st->getpid_bench_count++;
        if (st->getpid_bench_count == 2)
            *bench_start_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (st->getpid_bench_count == expected_bench_iters + 1)
            *bench_end_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        ret = (int64_t)host_pid;
        break;
    }
    case LINUX_SYS_arch_prctl: {
        if (a1 == LINUX_ARCH_SET_FS) {
            wvmcs(v, VMCS_GUEST_FS_BASE, a2);
            ret = 0;
        } else if (a1 == LINUX_ARCH_GET_FS) {
            uint64_t *dst = (uint64_t *)guest_ptr(ram, a2, sizeof(uint64_t));
            if (!dst) {
                ret = -LINUX_EFAULT;
            } else {
                *dst = rvmcs(v, VMCS_GUEST_FS_BASE);
                ret = 0;
            }
        } else {
            ret = -LINUX_EINVAL;
        }
        break;
    }
    case LINUX_SYS_exit:
    case LINUX_SYS_exit_group:
        st->exit_code = (int)a1;
        st->ok = true;
        return false; /* stop vCPU loop */
    default:
        fprintf(stderr, "warn: unhandled Linux syscall nr=%" PRId64 "\n", nr);
        ret = -LINUX_ENOSYS;
        break;
    }

    wreg(v, HV_X86_RAX, (uint64_t)ret);
    return true;
}

/* ---- Probe direct 1:1 HVA == GPA zero-copy mapping on macOS + AMDHV ---- */
static void probe_hva_eq_gpa(void)
{
    printf("\n=== Probe: 1:1 HVA == GPA zero-copy hv_vm_map() ===\n");
    void *hva = mmap(NULL, GUEST_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (hva == MAP_FAILED) {
        perror("  mmap");
        return;
    }
    memset(hva, 0xA5, GUEST_PAGE_SIZE);
    hv_gpaddr_t gpa = (hv_gpaddr_t)(uintptr_t)hva;
    hv_return_t r = hv_vm_map(hva, gpa, GUEST_PAGE_SIZE, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    printf("  mmap() returned HVA = 0x%016" PRIx64 "\n", (uint64_t)gpa);
    printf("  hv_vm_map(HVA, GPA=HVA, 4 KiB) -> %s (0x%x)\n",
           r == HV_SUCCESS ? "HV_SUCCESS (1:1 HVA==GPA WORKS!)" : "FAILED", (unsigned)r);
    if (r == HV_SUCCESS)
        hv_vm_unmap(gpa, GUEST_PAGE_SIZE);

    /* Also test a high canonical 47-bit-adjacent user hint (e.g. 0x0000700000000000) */
    void *hint = (void *)0x0000700000000000ULL;
    void *hi = mmap(hint, GUEST_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (hi != MAP_FAILED) {
        hv_gpaddr_t hi_gpa = (hv_gpaddr_t)(uintptr_t)hi;
        hv_return_t r2 = hv_vm_map(hi, hi_gpa, GUEST_PAGE_SIZE, HV_MEMORY_READ | HV_MEMORY_WRITE);
        printf("  high mmap(hint=0x700000000000) -> HVA = 0x%016" PRIx64 ", hv_vm_map(GPA=HVA) -> %s (0x%x)\n",
               (uint64_t)hi_gpa, r2 == HV_SUCCESS ? "HV_SUCCESS" : "FAILED", (unsigned)r2);
        if (r2 == HV_SUCCESS)
            hv_vm_unmap(hi_gpa, GUEST_PAGE_SIZE);
        munmap(hi, GUEST_PAGE_SIZE);
    }

    /* Check if low 0x400000 is available on default macOS __PAGEZERO (expected to fail unless -pagezero_size) */
    void *low = mmap((void *)0x400000ULL, GUEST_PAGE_SIZE, PROT_READ | PROT_WRITE,
                     MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
    if (low == MAP_FAILED) {
        printf("  host mmap(0x400000, MAP_FIXED) -> %s (expected under default 4 GiB __PAGEZERO)\n",
               strerror(errno));
    } else {
        printf("  host mmap(0x400000, MAP_FIXED) -> SUCCEEDED (low __PAGEZERO active!)\n");
        munmap(low, GUEST_PAGE_SIZE);
    }

    munmap(hva, GUEST_PAGE_SIZE);
}

/* ---- Execute one full ELF run in the selected trap mode ---- */
static run_stats_t run_guest(const char *elf_path, uint8_t *ram, uint64_t pml4_gpa,
                             uint64_t entry_rip, uint64_t initial_rsp,
                             uint64_t bench_iters, trap_mode_t mode)
{
    run_stats_t st;
    memset(&st, 0, sizeof(st));
    st.exit_code = -1;

    hv_vcpuid_t v = 0;
    hv_return_t r = hv_vcpu_create(&v, HV_VCPU_DEFAULT);
    if (r != HV_SUCCESS) {
        fprintf(stderr, "error: hv_vcpu_create failed: %#x\n", (unsigned)r);
        return st;
    }

    configure_vcpu_long_mode_ring3(v, pml4_gpa, entry_rip, initial_rsp, mode);

    pid_t host_pid = getpid();
    uint64_t bench_start_ns = 0, bench_end_ns = 0;
    bool running = true;

    printf("\n--- Running %s [mode=%s, bench_iters=%" PRIu64 "] ---\n",
           elf_path, trap_mode_name(mode), bench_iters);

    while (running) {
        r = hv_vcpu_run(v);
        if (r != HV_SUCCESS) {
            fprintf(stderr, "error: hv_vcpu_run failed: %#x\n", (unsigned)r);
            break;
        }
        uint64_t reason = rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFFULL;

        switch (reason) {
        case VMX_REASON_IRQ:
            st.irq_exits++;
            break;

        case VMX_REASON_HLT: {
            uint64_t rip = rreg(v, HV_X86_RIP);
            if (mode == TRAP_LSTAR_HLT && rip == LSTAR_HLT_GVA) {
                running = handle_linux_syscall(v, ram, host_pid, bench_iters,
                                               &bench_start_ns, &bench_end_ns, &st);
                if (running)
                    wreg(v, HV_X86_RIP, rip + 1); /* advance past 1-byte HLT to SYSRETQ */
            } else {
                fprintf(stderr, "error: unexpected HLT at RIP=%#" PRIx64 "\n", rip);
                running = false;
            }
            break;
        }

        case VMX_REASON_VMCALL: {
            uint64_t rip = rreg(v, HV_X86_RIP);
            if (mode == TRAP_LSTAR_VMCALL && rip == LSTAR_VMCALL_GVA) {
                running = handle_linux_syscall(v, ram, host_pid, bench_iters,
                                               &bench_start_ns, &bench_end_ns, &st);
                if (running)
                    wreg(v, HV_X86_RIP, rip + 3); /* advance past 3-byte VMMCALL to SYSRETQ */
            } else {
                fprintf(stderr, "error: unexpected VMCALL at RIP=%#" PRIx64 "\n", rip);
                running = false;
            }
            break;
        }

        case VMX_REASON_EXC_NMI: {
            uint64_t intr_info = rvmcs(v, VMCS_RO_VMEXIT_IRQ_INFO);
            uint32_t vec = (uint32_t)(intr_info & 0xFFU);
            uint64_t rip = rreg(v, HV_X86_RIP);
            if (mode == TRAP_UD_RING3 && vec == 6) {
                const uint8_t *insn = (const uint8_t *)guest_ptr(ram, rip, 2);
                if (insn && insn[0] == 0x0F && insn[1] == 0x05) {
                    /* Direct Ring-3 SYSCALL (0F 05) trapped via EFER.SCE=0 -> #UD */
                    uint64_t next_rip = rip + 2;
                    uint64_t rflags   = rreg(v, HV_X86_RFLAGS);
                    running = handle_linux_syscall(v, ram, host_pid, bench_iters,
                                                   &bench_start_ns, &bench_end_ns, &st);
                    if (running) {
                        /* Match architectural SYSCALL register clobbers (RCX=next_rip, R11=rflags) */
                        wreg(v, HV_X86_RCX, next_rip);
                        wreg(v, HV_X86_R11, rflags);
                        wreg(v, HV_X86_RIP, next_rip);
                    }
                    break;
                }
            }
            uint64_t err = rvmcs(v, VMCS_RO_VMEXIT_IRQ_ERROR);
            uint64_t cr2 = rreg(v, HV_X86_CR2);
            fprintf(stderr, "error: guest exception vec=%u err=%#" PRIx64 " rip=%#" PRIx64 " cr2=%#" PRIx64 " rsp=%#" PRIx64 "\n",
                    vec, err, rip, cr2, rreg(v, HV_X86_RSP));
            running = false;
            break;
        }

        case VMX_REASON_EPT_VIOLATION:
            fprintf(stderr, "error: EPT/NPT violation gpa=%#" PRIx64 " rip=%#" PRIx64 " qual=%#" PRIx64 "\n",
                    rvmcs(v, VMCS_GUEST_PHYSICAL_ADDRESS), rreg(v, HV_X86_RIP),
                    rvmcs(v, VMCS_RO_EXIT_QUALIFIC));
            running = false;
            break;

        default:
            fprintf(stderr, "error: unexpected VM exit reason=%" PRIu64 " rip=%#" PRIx64 " qual=%#" PRIx64 "\n",
                    reason, rreg(v, HV_X86_RIP), rvmcs(v, VMCS_RO_EXIT_QUALIFIC));
            running = false;
            break;
        }
    }

    if (bench_end_ns > bench_start_ns)
        st.bench_ns = bench_end_ns - bench_start_ns;

    hv_vcpu_destroy(v);

    if (st.ok && bench_iters > 1 && st.bench_ns > 0) {
        /* bench_start_ns was recorded at call #2, bench_end_ns at call #(N+1) => (N-1) intervals */
        double ns_per_call = (double)st.bench_ns / (double)(bench_iters - 1);
        double calls_per_sec = 1e9 / ns_per_call;
        printf("  [host]  exit_code=%d syscalls=%" PRIu64 " irq_exits=%" PRIu64
               " | wall=%.3f ms -> %.1f ns/syscall (%.0f syscalls/s)\n",
               st.exit_code, st.syscalls_total, st.irq_exits,
               (double)st.bench_ns / 1e6, ns_per_call, calls_per_sec);
    } else {
        printf("  [host]  ok=%d exit_code=%d syscalls=%" PRIu64 " irq_exits=%" PRIu64 "\n",
               st.ok, st.exit_code, st.syscalls_total, st.irq_exits);
    }

    return st;
}

int main(int argc, char **argv)
{
    const char *mode_arg = "all";
    const char *elf_path = NULL;
    const char *bench_arg = "10000";
    bool do_probe = true;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            mode_arg = argv[++i];
        } else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            bench_arg = argv[++i];
        } else if (strcmp(argv[i], "--no-probe") == 0) {
            do_probe = false;
        } else if (!elf_path) {
            elf_path = argv[i];
        }
    }

    if (!elf_path) {
        fprintf(stderr, "usage: %s [--mode lstar-hlt|lstar-vmcall|ud|all] [--iters N] <linux-x86_64.elf>\n",
                argv[0]);
        return 2;
    }

    uint64_t bench_iters = strtoull(bench_arg, NULL, 10);
    if (bench_iters < 2)
        bench_iters = 2;

    hv_return_t r = hv_vm_create(HV_VM_DEFAULT);
    if (r != HV_SUCCESS) {
        fprintf(stderr, "error: hv_vm_create failed: %#x (is AMDHV active and binary entitled?)\n", (unsigned)r);
        return 1;
    }

    uint8_t *ram = mmap(NULL, GUEST_RAM_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (ram == MAP_FAILED) {
        perror("mmap");
        hv_vm_destroy();
        return 1;
    }
    memset(ram, 0, GUEST_RAM_SIZE);

    r = hv_vm_map(ram, 0, GUEST_RAM_SIZE, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    if (r != HV_SUCCESS) {
        fprintf(stderr, "error: hv_vm_map(ram, 0, 16 MiB) failed: %#x\n", (unsigned)r);
        munmap(ram, GUEST_RAM_SIZE);
        hv_vm_destroy();
        return 1;
    }

    printf("hvf-linux-exec: VM created, 16 MiB zero-copy shared RAM mapped (HVA=%p -> GPA=0x0), host_pid=%d\n",
           (void *)ram, (int)getpid());

    if (do_probe)
        probe_hva_eq_gpa();

    /* Allocate a 47-bit high host page and map it 1:1 (GVA == GPA == HVA) for live Ring-3 verification */
    void *shared_hi = mmap((void *)0x0000700000000000ULL, GUEST_PAGE_SIZE,
                           PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    uint64_t shared_hi_va = 0;
    char shared_va_str[32] = { 0 };
    if (shared_hi != MAP_FAILED) {
        hv_gpaddr_t gpa = (hv_gpaddr_t)(uintptr_t)shared_hi;
        if (hv_vm_map(shared_hi, gpa, GUEST_PAGE_SIZE, HV_MEMORY_READ | HV_MEMORY_WRITE) == HV_SUCCESS) {
            shared_hi_va = (uint64_t)gpa;
            snprintf(shared_va_str, sizeof(shared_va_str), "0x%" PRIx64, shared_hi_va);
        }
    }

    pt_builder_t pt;
    pt_init(&pt, ram);
    setup_system_structures(ram, &pt);

    uint64_t entry_rip = 0;
    if (load_elf64(elf_path, ram, &pt, &entry_rip) != 0) {
        if (shared_hi_va)
            hv_vm_unmap(shared_hi_va, GUEST_PAGE_SIZE);
        if (shared_hi != MAP_FAILED)
            munmap(shared_hi, GUEST_PAGE_SIZE);
        hv_vm_unmap(0, GUEST_RAM_SIZE);
        munmap(ram, GUEST_RAM_SIZE);
        hv_vm_destroy();
        return 1;
    }
    if (shared_hi_va) {
        *(volatile uint64_t *)shared_hi = 0xCAFE000000000001ULL;
        pt_map_4k(&pt, shared_hi_va, shared_hi_va, PTE_P | PTE_RW | PTE_US | PTE_NX);
    }

    uint64_t initial_rsp = setup_linux_stack(ram, &pt, elf_path, bench_arg,
                                             shared_hi_va ? shared_va_str : NULL);

    trap_mode_t modes[3];
    int nmodes = 0;
    if (strcmp(mode_arg, "all") == 0) {
        modes[nmodes++] = TRAP_LSTAR_HLT;
        modes[nmodes++] = TRAP_LSTAR_VMCALL;
        modes[nmodes++] = TRAP_UD_RING3;
    } else if (strcmp(mode_arg, "lstar-hlt") == 0) {
        modes[nmodes++] = TRAP_LSTAR_HLT;
    } else if (strcmp(mode_arg, "lstar-vmcall") == 0) {
        modes[nmodes++] = TRAP_LSTAR_VMCALL;
    } else if (strcmp(mode_arg, "ud") == 0) {
        modes[nmodes++] = TRAP_UD_RING3;
    } else {
        fprintf(stderr, "error: unknown --mode %s\n", mode_arg);
        return 2;
    }

    run_stats_t results[3];
    bool all_ok = true;
    for (int i = 0; i < nmodes; i++) {
        /* Reset writable ELF BSS/data cleanly between runs by reloading ELF + stack */
        if (i > 0) {
            pt_init(&pt, ram);
            setup_system_structures(ram, &pt);
            load_elf64(elf_path, ram, &pt, &entry_rip);
            if (shared_hi_va) {
                *(volatile uint64_t *)shared_hi = 0xCAFE000000000001ULL;
                pt_map_4k(&pt, shared_hi_va, shared_hi_va, PTE_P | PTE_RW | PTE_US | PTE_NX);
            }
            initial_rsp = setup_linux_stack(ram, &pt, elf_path, bench_arg,
                                            shared_hi_va ? shared_va_str : NULL);
        }
        results[i] = run_guest(elf_path, ram, pt.pml4_gpa, entry_rip, initial_rsp, bench_iters, modes[i]);
        if (shared_hi_va) {
            uint64_t after = *(volatile uint64_t *)shared_hi;
            if (after != 0xCAFE000000000002ULL) {
                fprintf(stderr, "error: host zero-copy verify failed on 1:1 page (got %#" PRIx64 ")\n", after);
                results[i].ok = false;
            } else {
                printf("  [host]  zero-copy verified @ HVA==GPA==GVA 0x%" PRIx64 ": 0x%" PRIx64 " OK\n",
                       shared_hi_va, after);
            }
        }
        if (!results[i].ok || results[i].exit_code != 0)
            all_ok = false;
    }

    if (nmodes > 1) {
        printf("\n=== Summary (%s, %" PRIu64 " getpid() syscalls/mode) ===\n", elf_path, bench_iters);
        printf("%-14s  %-6s  %-10s  %-14s  %-14s\n", "Mode", "Status", "Wall (ms)", "ns / syscall", "syscalls / s");
        for (int i = 0; i < nmodes; i++) {
            double ns = results[i].bench_ns ? (double)results[i].bench_ns / (double)(bench_iters - 1) : 0.0;
            double rate = ns > 0.0 ? 1e9 / ns : 0.0;
            printf("%-14s  %-6s  %10.3f  %14.1f  %14.0f\n",
                   trap_mode_name(modes[i]),
                   (results[i].ok && results[i].exit_code == 0) ? "PASS" : "FAIL",
                   (double)results[i].bench_ns / 1e6, ns, rate);
        }
    }

    if (shared_hi_va)
        hv_vm_unmap(shared_hi_va, GUEST_PAGE_SIZE);
    if (shared_hi != MAP_FAILED)
        munmap(shared_hi, GUEST_PAGE_SIZE);
    hv_vm_unmap(0, GUEST_RAM_SIZE);
    munmap(ram, GUEST_RAM_SIZE);
    hv_vm_destroy();

    return all_ok ? 0 : 1;
}
