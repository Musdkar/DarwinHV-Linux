// SPDX-License-Identifier: MIT
// Guest Ring-3 vDSO machine code copied into the guest [vdso] page at offset 0x800.
// [vvar] (VdsoData) is always mapped immediately before [vdso] at (vdso_gva - 0x1000),
// which is (_amdhv_vdso_code_start - 0x1800) relative to RIP.
//
// Placed in __TEXT,__const so the host never executes it directly; every symbol
// reference is section-local, emitting zero Mach-O relocations.

.section __TEXT,__const
.p2align 4

.globl _amdhv_vdso_code_start
_amdhv_vdso_code_start:

// int __vdso_clock_gettime(int clk=%edi, struct timespec* ts=%rsi)
.p2align 4
.globl _amdhv_vdso_clock_gettime
_amdhv_vdso_clock_gettime:
    testq   %rsi, %rsi
    jz      .Lcg_syscall
    leaq    (_amdhv_vdso_code_start - 0x1800)(%rip), %r8
    cmpl    $0, 0x30(%r8)               // fallback_only?
    jne     .Lcg_syscall
    cmpl    $11, %edi
    ja      .Lcg_syscall                // negative or > CLOCK_TAI
    movl    $0x052, %eax                // {1, 4, 6}: MONOTONIC, MONOTONIC_RAW, MONOTONIC_COARSE
    btl     %edi, %eax
    jc      .Lcg_mono
    movl    $0x921, %eax                // {0, 5, 8, 11}: REALTIME, REALTIME_COARSE, REALTIME_ALARM, TAI
    btl     %edi, %eax
    jc      .Lcg_real
    movl    $0x280, %eax                // {7, 9}: BOOTTIME, BOOTTIME_ALARM
    btl     %edi, %eax
    jnc     .Lcg_syscall
    movl    $0x28, %r10d                // offsetof(VdsoData, boottime_offset_ns)
    jmp     .Lcg_with_off

.Lcg_mono_spin:
    pause
.Lcg_mono:
    movl    0x00(%r8), %r9d             // seq1
    testl   $1, %r9d
    jnz     .Lcg_mono_spin
    lfence
    rdtsc                               // edx:eax = TSC
    shlq    $32, %rdx
    orq     %rdx, %rax
    subq    0x08(%r8), %rax             // delta = tsc - tsc_base
    jb      .Lcg_syscall
    movl    0x04(%r8), %ecx             // shift
    shlq    %cl, %rax
    mulq    0x18(%r8)                   // rdx:rax = (delta << shift) * scale
    shrdq   $32, %rdx, %rax
    addq    0x10(%r8), %rax             // + ns_base
    lfence
    cmpl    0x00(%r8), %r9d             // seq2 == seq1?
    jne     .Lcg_mono
.Lcg_store_ts:
    testq   %rax, %rax
    js      .Lcg_syscall
    xorl    %edx, %edx
    movl    $1000000000, %ecx
    divq    %rcx                        // rax = tv_sec, rdx = tv_nsec
    movq    %rax, 0(%rsi)
    movq    %rdx, 8(%rsi)
    xorl    %eax, %eax
    ret

.Lcg_real:
    movl    $0x20, %r10d                // offsetof(VdsoData, realtime_offset_ns)
.Lcg_with_off:
    movl    0x00(%r8), %r9d             // seq1
    testl   $1, %r9d
    jnz     .Lcg_off_spin
    lfence
    rdtsc
    shlq    $32, %rdx
    orq     %rdx, %rax
    subq    0x08(%r8), %rax
    jb      .Lcg_syscall
    movl    0x04(%r8), %ecx
    shlq    %cl, %rax
    mulq    0x18(%r8)
    shrdq   $32, %rdx, %rax
    addq    0x10(%r8), %rax
    addq    (%r8,%r10,1), %rax          // + realtime_offset_ns or boottime_offset_ns
    lfence
    cmpl    0x00(%r8), %r9d
    jne     .Lcg_with_off
    jmp     .Lcg_store_ts
.Lcg_off_spin:
    pause
    jmp     .Lcg_with_off

.Lcg_syscall:
    movl    $228, %eax                  // SYS_clock_gettime
    syscall
    ret
.globl _amdhv_vdso_clock_gettime_end
_amdhv_vdso_clock_gettime_end:

// int __vdso_gettimeofday(struct timeval* tv=%rdi, struct timezone* tz=%rsi)
.p2align 4
.globl _amdhv_vdso_gettimeofday
_amdhv_vdso_gettimeofday:
    leaq    (_amdhv_vdso_code_start - 0x1800)(%rip), %r8
    cmpl    $0, 0x30(%r8)
    jne     .Lgtod_syscall
    testq   %rdi, %rdi
    jz      .Lgtod_tz
.Lgtod_retry:
    movl    0x00(%r8), %r9d
    testl   $1, %r9d
    jnz     .Lgtod_spin
    lfence
    rdtsc
    shlq    $32, %rdx
    orq     %rdx, %rax
    subq    0x08(%r8), %rax
    jb      .Lgtod_syscall
    movl    0x04(%r8), %ecx
    shlq    %cl, %rax
    mulq    0x18(%r8)
    shrdq   $32, %rdx, %rax
    addq    0x10(%r8), %rax
    addq    0x20(%r8), %rax             // + realtime_offset_ns
    lfence
    cmpl    0x00(%r8), %r9d
    jne     .Lgtod_retry
    testq   %rax, %rax
    js      .Lgtod_syscall
    xorl    %edx, %edx
    movl    $1000000000, %ecx
    divq    %rcx                        // rax = tv_sec, rdx = tv_nsec
    movq    %rax, 0(%rdi)
    movq    %rdx, %rax
    xorl    %edx, %edx
    movl    $1000, %ecx
    divq    %rcx                        // rax = tv_usec
    movq    %rax, 8(%rdi)
.Lgtod_tz:
    testq   %rsi, %rsi
    jz      .Lgtod_done
    movq    $0, 0(%rsi)                 // tz_minuteswest = 0, tz_dsttime = 0
.Lgtod_done:
    xorl    %eax, %eax
    ret
.Lgtod_spin:
    pause
    jmp     .Lgtod_retry
.Lgtod_syscall:
    movl    $96, %eax                   // SYS_gettimeofday
    syscall
    ret
.globl _amdhv_vdso_gettimeofday_end
_amdhv_vdso_gettimeofday_end:

// long __vdso_time(long* tloc=%rdi)
.p2align 4
.globl _amdhv_vdso_time
_amdhv_vdso_time:
    leaq    (_amdhv_vdso_code_start - 0x1800)(%rip), %r8
    cmpl    $0, 0x30(%r8)
    jne     .Ltime_syscall
.Ltime_retry:
    movl    0x00(%r8), %r9d
    testl   $1, %r9d
    jnz     .Ltime_spin
    lfence
    rdtsc
    shlq    $32, %rdx
    orq     %rdx, %rax
    subq    0x08(%r8), %rax
    jb      .Ltime_syscall
    movl    0x04(%r8), %ecx
    shlq    %cl, %rax
    mulq    0x18(%r8)
    shrdq   $32, %rdx, %rax
    addq    0x10(%r8), %rax
    addq    0x20(%r8), %rax             // + realtime_offset_ns
    lfence
    cmpl    0x00(%r8), %r9d
    jne     .Ltime_retry
    testq   %rax, %rax
    js      .Ltime_syscall
    xorl    %edx, %edx
    movl    $1000000000, %ecx
    divq    %rcx                        // rax = sec
    testq   %rdi, %rdi
    jz      .Ltime_done
    movq    %rax, 0(%rdi)
.Ltime_done:
    ret
.Ltime_spin:
    pause
    jmp     .Ltime_retry
.Ltime_syscall:
    movl    $201, %eax                  // SYS_time
    syscall
    ret
.globl _amdhv_vdso_time_end
_amdhv_vdso_time_end:

// int __vdso_getcpu(unsigned* cpu=%rdi, unsigned* node=%rsi, void* tcache=%rdx)
.p2align 4
.globl _amdhv_vdso_getcpu
_amdhv_vdso_getcpu:
    movl    $0x7B, %ecx                 // GDT entry 15 (per-vCPU slot), RPL 3
    xorl    %eax, %eax
    lsl     %ecx, %eax                  // eax = (node << 12) | cpu (unchanged 0 on failure)
    movl    %eax, %ecx
    andl    $0xFFF, %ecx
    shrl    $12, %eax
    testq   %rdi, %rdi
    jz      .Lgc_node
    movl    %ecx, 0(%rdi)
.Lgc_node:
    testq   %rsi, %rsi
    jz      .Lgc_done
    movl    %eax, 0(%rsi)
.Lgc_done:
    xorl    %eax, %eax
    ret
.globl _amdhv_vdso_getcpu_end
_amdhv_vdso_getcpu_end:

// int __vdso_clock_getres(int clk=%edi, struct timespec* res=%rsi)
.p2align 4
.globl _amdhv_vdso_clock_getres
_amdhv_vdso_clock_getres:
    leaq    (_amdhv_vdso_code_start - 0x1800)(%rip), %r8
    cmpl    $0, 0x30(%r8)
    jne     .Lres_syscall
    cmpl    $11, %edi
    ja      .Lres_syscall
    movl    $0x2D2, %eax                // {1, 4, 6, 7, 9}: MONOTONIC* / BOOTTIME*
    btl     %edi, %eax
    jc      .Lres_mono
    movl    $0x921, %eax                // {0, 5, 8, 11}: REALTIME* / TAI
    btl     %edi, %eax
    jnc     .Lres_syscall
    movq    0x40(%r8), %rax             // real_res_ns
    jmp     .Lres_store
.Lres_mono:
    movq    0x38(%r8), %rax             // mono_res_ns
.Lres_store:
    testq   %rsi, %rsi
    jz      .Lres_done
    movq    $0, 0(%rsi)
    movq    %rax, 8(%rsi)
.Lres_done:
    xorl    %eax, %eax
    ret
.Lres_syscall:
    movl    $229, %eax                  // SYS_clock_getres
    syscall
    ret
.globl _amdhv_vdso_clock_getres_end
_amdhv_vdso_clock_getres_end:

.globl _amdhv_vdso_code_end
_amdhv_vdso_code_end:
