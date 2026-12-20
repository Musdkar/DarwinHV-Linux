# 01 — HVF (`AMDHV`) Ring-3 x86-64 Linux ELF Execution Design & Phase 1 PoC

**Date**: 2026-12-20  
**Target Host**: macOS 26.7.2 (`25G332`, `x86_64`), AMD Ryzen 7 9800X3D (Zen 5, 8C/16T), 48 GiB RAM, AMD Radeon RX 6900 XT, `AMDHV.kext` v0.7.1 (Zen 5 lazy-AVX-512 patch active, `kern.hv_support=1`)  
**PoC Location**: [`prototype/hvf-linux-exec/`](../prototype/hvf-linux-exec/)

---

## 1. Goal & Executive Summary

In `voile-lkd` on Apple Silicon, unmodified x86-64 Linux ELF binaries (and Wine/Proton/DXMT) execute under `FEXCore` (software x86-64 -> ARM64 JIT), which traps Linux `SYSCALL` instructions into the macOS host Linux Kernel Daemon (`liblkd` + `wsd`).

On an **x86-64 AMD Hackintosh with `AMDHV.kext`**, the CPU is already native x86-64. Rather than paying binary-translation overhead, we replace `FEXCore` with a **thin `Hypervisor.framework` (`AMDHV`) Ring-3 execution backend**:

- Guest x86-64 Linux ELF code runs **unmodified at native Zen 5 Ring-3 speed** (full IPC, native branch prediction, SSE/AVX2/AVX-512, hardware `FS_BASE`/`GS_BASE` TLS).
- Linux `SYSCALL` instructions trigger a VM exit directly into the macOS host process (`LKD` syscall dispatcher).
- Guest memory is backed by host `mmap()` mapped through `hv_vm_map()`, providing **zero-copy shared memory**—and we empirically verified **full 47-bit 1:1 `GVA == GPA == HVA` addressing** (tested live at `0x0000700000000000`) through both 4-level guest paging and `AMDHV`'s 4-level NPT.

### Phase 1 PoC Verification Results (Ryzen 7 9800X3D, Live Run)

Running `make -C prototype/hvf-linux-exec run` executes a real statically linked x86-64 Linux ELF64 binary (`build/hello.elf`, compiled with `clang -target x86_64-unknown-linux-elf`) across three `SYSCALL` interception modes:

- `write(1, "Hello from x86_64 Linux ELF via AMDHV!\n", 39)` — **PASS** (zero-copy host read of guest pointer)
- `arch_prctl(ARCH_SET_FS, &g_tls)` + native Ring-3 `%fs:0`/`%fs:8`/`%fs:16` loads + `arch_prctl(ARCH_GET_FS, &got_fs)` — **PASS**
- `getpid()` — **PASS** (matches host macOS PID)
- Live 47-bit 1:1 `GVA == GPA == HVA` (`0x0000700000000000`) Ring-3 read-modify-write verified directly in macOS host memory — **PASS**
- `exit_group(0)` — **PASS**

#### Measured `SYSCALL` Round-Trip Latency (`getpid()` tight loop)

| Mode | Trap Path | 10,000 iters (ns/call) | 100,000 iters (ns/call) | Throughput (syscalls/s/core) | Avg TSC Cycles |
| :--- | :--- | ---: | ---: | ---: | ---: |
| **`ud-ring3`** | `EFER.SCE=0` -> `#UD` (`VMX_REASON_EXC_NMI`) | **2,693.1 ns** | 2,865.2 ns | 349k – 371k | ~12,657 – 13,466 |
| **`lstar-vmcall`** | `EFER.SCE=1` -> `LSTAR` `vmmcall; sysretq` | **2,724.1 ns** | **2,792.7 ns** | 358k – 367k | ~12,803 – 13,125 |
| **`lstar-hlt`** | `EFER.SCE=1` -> `LSTAR` `hlt; sysretq` | **2,763.2 ns** | 2,861.5 ns | 349k – 366k | ~12,987 – 13,448 |
| *Native macOS baseline* | *Raw XNU `SYSCALL` `SYS_getpid` (`0x2000014`)* | *—* | *388.3 ns* | *2,575k* | *~1,825* |

**Key takeaway**: All three VM-exit syscall trap mechanisms perform identically within ~2% (~2.7–2.8 µs/syscall, ~350k–371k syscalls/s per vCPU core, zero IRQ exit noise during 100k loops). The incremental HVF+`AMDHV` overhead above a bare XNU syscall is **~2.34 µs**.

---

## 2. PoC Architecture

```text
┌─────────────────────────────────────────────────────────────────────────┐
│ macOS Host Process (hvf-linux-exec / future LKD host runtime)           │
│                                                                         │
│  1. hv_vm_create()                                                      │
│  2. mmap(16 MiB) -> hv_vm_map(ram, GPA=0x0, R|W|X)    [zero-copy RAM]   │
│  3. mmap(0x700000000000) -> hv_vm_map(hva, GPA=hva)   [47-bit 1:1 page] │
│  4. Load ELF64 PT_LOAD segments with per-page W^X + NX in guest CR3     │
│  5. Build Linux SysV initial stack (argc, argv, envp, auxv AT_PAGESZ)   │
│  6. hv_vcpu_create() -> configure 64-bit Long Mode Ring 3 (CPL=3)       │
│  7. Loop: hv_vcpu_run(vcpu) -> inspect VMCS_RO_EXIT_REASON              │
│       ├─ SYSCALL exit -> read RAX/RDI/RSI/RDX/R10/R8/R9 (shared page)   │
│       │               -> dispatch Linux syscall over zero-copy pointers │
│       │               -> write RAX, advance RIP                         │
│       └─ VMX_REASON_IRQ -> re-enter guest transparently                 │
└───────────────────────────────────┬─────────────────────────────────────┘
                                    │ XNU _hv_vcpu_run -> AMDHV.kext -> VMRUN
                                    ▼
┌─────────────────────────────────────────────────────────────────────────┐
│ Guest vCPU (AMD Ryzen 7 9800X3D, Native x86-64 Long Mode Ring 3)        │
│                                                                         │
│  CR0 = PE|MP|ET|NE|WP|PG    CR4 = PAE|OSFXSR|OSXMMEXCPT                 │
│  EFER = LME|LMA|NXE|(SCE)   CS = 0x2B (64-bit, DPL=3)   SS = 0x23       │
│  PML4 (CR3):                                                            │
│    0x0000_0000_0040_0000  ELF PT_LOAD[0] (P|US, RX)                     │
│    0x0000_0000_0040_1000  ELF PT_LOAD[1] (P|RW|US|NX, RW)               │
│    0x0000_0000_0080_0000  Guest Stack    (P|RW|US|NX, 1 MiB)            │
│    0x0000_7000_0000_0000  1:1 HVA==GPA==GVA shared page (P|RW|US|NX)    │
│    0xFFFF_8000_0001_0000  LSTAR Ring-0 trampoline (P only, US=0)        │
└─────────────────────────────────────────────────────────────────────────┘
```

### Critical `AMDHV` / AMD SVM Setup Invariants

1. **CPL derivation order**: On Intel VMX, guest CPL is derived from `SS.DPL` when `CR0.PE=1`. `AMDHV`'s `VmcsState::write()` mirrors this into `VMCB.save.cpl` when `VMCS_GUEST_SS_AR` is written (`CR0.PE` must already be `1`). Therefore `VMCS_GUEST_CR0` **must** be written before `VMCS_GUEST_SS_AR` (`0xC0F3`), ensuring `VMCB.save.cpl == 3` on first `VMRUN`.
2. **64-bit Ring-3 segment ARs**: `CS` must have `L=1, D=0, DPL=3, P=1, S=1, Type=0xB, G=1` (`0xA0FB`, selector `0x2B`); `SS/DS/ES/FS/GS` use `0xC0F3` (selector `0x23`); `TR` is a 64-bit busy TSS (`0x008B`, selector `0x30`); `LDTR` is unusable (`0x10000`).
3. **VMCS entry controls**: `VMCS_CTRL_VMENTRY_CONTROLS` must set `VMENTRY_GUEST_IA32E` (`1 << 9`).
4. **Native MSRs**: Enabling `STAR (0xC0000081)`, `LSTAR (0xC0000082)`, `CSTAR (0xC0000083)`, `SFMASK (0xC0000084)`, `FS_BASE (0xC0000100)`, `GS_BASE (0xC0000101)`, and `KERNEL_GS_BASE (0xC0000102)` via `hv_vcpu_enable_native_msr()` lets `AMDHV` keep them directly in the VMCB save area without MSR-exit overhead.
5. **Diagnostic exception bitmap**: Intercepting `#DF (8)`, `#GP (13)`, and `#PF (14)` via `VMCS_CTRL_EXC_BITMAP` surfaces any guest fault immediately to the host VMM with exact `RIP`, `CR2`, and error code (which is also how `LKD` delivers synchronous `SIGSEGV` / `SIGBUS` / `SIGILL` signals).

---

## 3. `SYSCALL` Trap Mechanisms: `LSTAR` Trampoline vs `#UD`

### Option A: `EFER.SCE = 1` + `LSTAR` Ring-0 Trampoline (`HLT`, `VMMCALL`, or `OUT`)

- `STAR = (0x18ULL << 48) | (0x08ULL << 32)` matches the GDT layout (`0x08` Ring-0 CS64, `0x10` Ring-0 DS, `0x18` Ring-3 CS32, `0x20` Ring-3 DS -> `0x23`, `0x28` Ring-3 CS64 -> `0x2B`).
- `LSTAR` points to a **supervisor-only** (`US=0`) executable page at `0xFFFF800000010000` containing a 2-instruction stub:
  - **`lstar-hlt`**: `hlt; sysretq` (`F4 48 0F 07`) -> exits with `VMX_REASON_HLT` (1-byte RIP advance).
  - **`lstar-vmcall`**: `vmmcall; sysretq` (`0F 01 D9 48 0F 07`) -> exits with `VMX_REASON_VMCALL` (3-byte RIP advance).
  - *(`lstar-out`)*: `out %al, $0x80; sysretq` (`E6 80 48 0F 07`) -> exits with `VMX_REASON_IO`, requires I/O qualification decoding; offers no advantage over `HLT` or `VMMCALL`.
- Because `HLT` and `VMMCALL` touch **neither GPRs nor `RSP`**, the trampoline does not even need a Ring-0 kernel stack! Guest `RSP`, `RDI`, `RSI`, `RDX`, `R10`, `R8`, `R9`, and `RAX` remain untouched, while hardware automatically saves return `RIP -> RCX` and `RFLAGS -> R11` and masks flags via `SFMASK (0x4700)`.
- **Pros**:
  - Zero overlap with genuine guest `#UD` faults.
  - Does not need to read guest instruction bytes at `RIP` (works even on execute-only `PROT_EXEC` pages).
  - Hardware handles `RCX`/`R11`/`SFMASK` semantics automatically.
- **Cons / Care required**:
  - Performs Ring 3 -> Ring 0 (`SYSCALL`) and Ring 0 -> Ring 3 (`SYSRETQ`) transitions per syscall.
  - **Canonical `RCX` hazard**: If a signal handler / `rt_sigreturn` / `ptrace` modifies the return address while stopped at `LSTAR`, the host VMM **must** either validate that `RCX` is canonical before executing `SYSRETQ`, or switch directly back to Ring 3 via VMCS (`CS=0x2B`, `SS=0x23`, `RIP=new_rip`, `RFLAGS=new_rflags`).

### Option B: `EFER.SCE = 0` + Direct Ring-3 `#UD` Intercept (`EXC_BITMAP |= (1 << 6)`)

- With `EFER.SCE = 0`, executing `SYSCALL` (`0F 05`) in Ring 3 immediately raises `#UD` (vector 6), which AMD SVM intercepts directly into the host VMM (`VMX_REASON_EXC_NMI`, `vec == 6`) **without ever leaving Ring 3**.
- The host VMM reads the 2 bytes at guest `RIP`:
  - If `0F 05`: dispatches the Linux syscall, writes return value to `RAX`, sets `RCX = RIP + 2`, `R11 = RFLAGS`, `RIP = RIP + 2`, and re-enters Ring 3 directly.
  - Otherwise: delivers Linux `SIGILL` to the guest thread.
- **Pros**:
  - Zero Ring-0 transitions, no `LSTAR`/`STAR`/Ring-0 GDT dependency, immune to `SYSRET` non-canonical `RCX` bugs, `CPL` stays `3` continuously.
  - Trivial to redirect `RIP`/`RSP`/`RFLAGS` for signals (`rt_sigreturn`, `sigaltstack`) because all Ring-3 state is directly in the VMCS!
  - Easily extends to 32-bit x86 / WoW64 Wine: `INT 0x80` with an empty IDT raises `#GP` (vector 13, error code `(0x80 << 3) | 2`), intercepted by the exact same `VMX_REASON_EXC_NMI` path!
- **Cons**:
  - Requires reading 2 instruction bytes at guest `RIP` on `#UD` (trivial and L1-cached under 1:1 `HVA == GPA`, ~2 ns; only needs care if a guest maps a page `PROT_EXEC`-only on host, which we map `PROT_READ` on host while setting guest PTE/NPT permissions as needed).

### Recommendation for Production `LKD`

Because all three modes measure identically at **~2.7–2.8 µs/syscall** (latency is 98% XNU `_hv_vcpu_run` + `AMDHV` FPU/XSAVE + `VMRUN`/`VMEXIT`), **`ud-ring3` (`EFER.SCE=0` + `#UD`)** is the cleanest primary choice for user-mode Linux/Wine emulation:
1. It eliminates all Ring-0 transitions and `SYSRET` canonical-address hazards.
2. Signal frame setup (`rt_sigframe`) and `rt_sigreturn` mutate Ring-3 `RIP`/`RSP`/`RFLAGS` directly without juggling `LSTAR`/`RCX`/`R11`/`CPL`.
3. It unifies 64-bit `SYSCALL` (`#UD` on `0F 05`) and 32-bit WoW64 `INT 0x80` (`#GP` on `CD 80`) / `SYSENTER` (`#UD` when `SYSENTER_CS=0`) in one Ring-3 exception handler.

(`lstar-hlt` remains an equally fast drop-in fallback if strict Intel/AMD `#UD`-free separation is ever preferred.)

---

## 4. Shared Memory Model (`hv_vm_map`) for `liblkd`

A major design advantage of `voile-lkd` is that host syscall handlers (`liblkd`) directly read/write guest memory pointers (e.g., `read`/`write` buffers, `stat` structs, `futex` words, `epoll_event` arrays, `iovec` chains) with **zero copying**.

### Empirical Findings on macOS 26.7.2 + `AMDHV` v0.7.1

1. **Full 47-bit 1:1 `GVA == GPA == HVA` works end-to-end**:
   - `AMDHV`'s NPT (`Npt.hpp`) uses a full 4-level walk (`kGpaLimit = 1ULL << 48`).
   - Apple's `Hypervisor.framework` passes 47-bit GPAs cleanly to `AMDHV`.
   - Our PoC allocated a host page via `mmap((void*)0x0000700000000000, 4096, ...)`, mapped it with `hv_vm_map(hva, (hv_gpaddr_t)hva, 4096, R|W)`, mapped `GVA = hva -> GPA = hva` in guest CR3, and verified Ring-3 guest loads/stores directly observed by the host pointer with zero copies.
2. **Low 4 GiB (`< 0x1_0000_0000`) & macOS `__PAGEZERO`**:
   - Default macOS PIE binaries reserve `[0x0, 0x100000000)` as `__PAGEZERO`, so host `mmap(0x400000, ...)` fails with `ENOMEM`.
   - Linking the host VMM binary with `-Wl,-no_pie -Wl,-pagezero_size,0x1000` (and relocating the host VMM Mach-O `__TEXT` high, e.g., above `0x7000_0000_0000` or `0x1_8000_0000`, just as Wine-on-macOS does) allows host `mmap(0x400000)` to return **exact `0x400000`**—we verified this empirically on macOS 26.7.2!

### Recommended `liblkd` Memory Architecture

| Layer | Design |
| :--- | :--- |
| **Address space** | **1:1 `GVA == GPA == HVA`** across the entire Linux user address space (`0x0001_0000` .. `0x0000_7EFF_FFFF_FFFF`). Link the VMM host binary with small `__PAGEZERO` (`0x1000`) and high `__TEXT` so both non-PIE Linux ELFs (`0x400000`), Wine 32-bit/64-bit PE images (`0x400000`, `0x140000000`), and high `mmap()` allocations share identical guest and host virtual addresses. |
| **Guest CR3 (Paging)** | **Static 1 GiB identity huge-page map** (`PS=1`, `P|RW|US`) covering the entire 128 TiB canonical user half (`PML4[0..255]` -> 256 PDPTs of 512 × 1 GiB entries = 1 MiB of static guest page tables, or demand-allocated per 512 GiB PML4 slot). Because guest CR3 is a flat identity map (`GVA == GPA`), **guest `mmap`/`munmap`/`mprotect` never needs to edit guest CR3 or shoot down guest TLBs**! |
| **Per-page permissions & isolation** | Enforced exclusively by **`AMDHV` NPT** via `hv_vm_map()`, `hv_vm_protect()`, and `hv_vm_unmap()`. Host-private memory (host stack, `liblkd` heap, Metal/AppKit structures, dyld shared cache) is **never** passed to `hv_vm_map()`, so any rogue guest access immediately triggers `VMX_REASON_EPT_VIOLATION` -> Linux `SIGSEGV`, completely isolating host memory even inside a shared 1:1 VA space! |
| **Pointer safety in `LKD`** | Every guest `mmap()` range is tracked in `LKD`'s VMA tree; `LKD` validates `[ptr, ptr+len)` against guest VMAs and dereferences `(void *)gva` directly—zero translation, zero copies. |

---

## 5. Multi-Threading (`clone`), TLS (`FS_BASE`/`GS_BASE`), Signals & AVX-512

### 5.1 Shared vCPU workers

Each Linux task has an LKD pthread. Each VM starts up to 16 persistent workers on demand. Every worker creates, configures, runs and retires its own HVF vCPU.

1. A runnable task hands its snapshot directly to the most recently idle worker. When all workers are busy, tasks queue in FIFO order. A finishing worker takes queued work first. The pool mutex protects assignment and the fork barrier. Each job has a separate completion word, so a returning task can resume without reacquiring the pool mutex. Both ends use a bounded PAUSE loop for immediate handoffs, then park with `os_sync_wait_on_address`.
2. The worker owns the snapshot exclusively until completion. It restores the task’s registers, FP state and TLS descriptors on every assignment. CPUID, lazy NPT faults and selected SYSCALL exits can resume on the same worker. All entries share the original 2 ms absolute deadline and check pending signals and kicks. If HVF reports unsupported deadlines, AMDHV’s ordinary 10 ms slice still returns control.
3. For an untraced task with TF clear, the worker verifies the SYSCALL instruction and invokes the normal `lkd_syscall` entry for identity queries, wall and monotonic time, signal mask changes, private futex wake and an uncontended scheduler yield. LKD still checks syscall user dispatch. The worker updates RIP, RAX, RCX and R11 in place. An oversubscribed yield returns to the task pthread. CPU clocks, potentially blocking operations and traced calls take the full snapshot path. CPL3 cannot set XCR0 or write DRs. Only a debug exception requires a DR6 refresh.
4. Signal delivery and ptrace stops run on the task pthread. A task waiting on a futex, poll, ntsync or ptrace holds no worker. LKD captures the tracee’s registers on that pthread and applies edits there before resuming.
5. A clone receives the LKD start registers, parent FP image and TLS descriptors. Each worker has a separate supervisor GDT. Fork pauses dispatch and drains assigned work, including worker startup. The engine drops NPT mappings for copy-on-write before LKD takes its fork locks. The parent resumes the FIFO and the child recreates its VM, synchronization objects and empty pool. On normal process exit the engine drains the pool, destroys vCPUs on their owner threads and explicitly releases the VM before `_exit`.

AMDHV charges one descriptor per registration of up to 2 MiB, with 32,768 descriptors per VM. The engine maps up to 2 MiB per fault, bounded by the VMA and existing mappings. If HVF returns `HV_NO_RESOURCES`, it releases a batch of guest NPT mappings and retries. The Linux VMA and data remain intact.

### 5.2 TLS (`FS_BASE` / `GS_BASE`) & Wine TEB

- Linux x86-64 glibc/musl uses `FS_BASE` (`arch_prctl(ARCH_SET_FS)`), while 64-bit Windows/Wine uses `GS_BASE` for the Thread Environment Block (TEB).
- Under HVF (`AMDHV`), both `VMCS_GUEST_FS_BASE` and `VMCS_GUEST_GS_BASE` are hardware-virtualized in the VMCB save area—completely independent of macOS XNU's own `GS_BASE` (`pthread` TSD)!
- Enabling `CR4.FSGSBASE` (bit 16) additionally lets Wine/glibc execute `rdfsbase`/`wrfsbase`/`rdgsbase`/`wrgsbase` natively in Ring 3 with zero VM exits.

### 5.3 Signals & Faults

- **Synchronous exceptions**: `VMX_REASON_EPT_VIOLATION` (unmapped or write-protected guest page) -> check COW / lazy-zero / guard page -> otherwise deliver `SIGSEGV`; `#GP` -> `SIGSEGV`; `#UD` (non-`SYSCALL`) -> `SIGILL`; `#DE` -> `SIGFPE`.
- **Asynchronous signals** (`tgkill`, `kill`, `SIGALRM`, Wine thread suspend/APC):
  1. Host sets the pending signal bit in the target thread's `LKD` struct.
  2. A kick sets the task's flag, interrupts its active vCPU if any, and sends host `SIGUSR2` to the LKD pthread to interrupt blocking calls. Workers check pending signals before entry, including after a queue wait.
  3. The worker saves the task snapshot before the owning pthread calls `lkd_signal_next`. The latter can park in a ptrace stop or build a Linux `rt_sigframe` on the guest stack or alternate stack.
  4. When the signal handler returns, `rt_sigreturn` (`nr=15`) restores all GPRs, `RIP`, `RSP`, `RFLAGS`, and FPU/XSAVE state from the guest `ucontext_t`.

### 5.4 Floating-Point / SIMD / AVX-512

- `AMDHV` v0.7.1 on this host already carries the Zen 5 lazy-AVX-512 fix (`fFpuSize = 2440 B`, `XCR0 = 0xe7` allowed).
- The current Linux guest uses `XCR0=0x7` (x87, SSE, AVX). The ptrace XSAVE image is 832 bytes. A signal frame appends the four-byte Linux trailer. The HVF buffer accommodates the larger host state.

---

## 6. Feasibility Analysis & Performance Optimizations

At **~2.73 µs/syscall** (~365,000 syscalls/s per core, >2.5M syscalls/s across 8 cores):
- **CPU-bound game logic, Unity IL2CPP/Mono, shaders, audio DSP, physics**: **0% overhead** (native Zen 5 execution).
- **Graphics draw calls (Wine -> DXMT / Neptune -> Metal)**: Batched in user-space command lists / shared ring buffers—only frame present / `vkQueueSubmit` / fence wait crosses into host `LKD`/`wsd`, totaling a few dozen to a few hundred syscalls per frame (~0.1–0.8 ms out of an 11.1 ms 90 FPS budget).
- **High-frequency time/CPU syscalls (`clock_gettime`, `gettimeofday`, `getcpu`)**: Map a tiny **guest vDSO ELF shared object** (`AT_SYSINFO_EHDR` in `auxv`) backed by a shared host-updated timekeeping page + Ring-3 `RDTSC` (`~15 ns`, **zero VM exits**). This eliminates the single hottest syscall class in Unity/Wine!
- **Future optional `AMDHV` optimization**: Profiling shows most of the ~2.34 µs incremental cost is `AMDHV::run()` eagerly saving/restoring full 2440-byte XSAVE state on every `hv_vcpu_run()` round-trip. Even without touching `AMDHV`, 2.73 µs is already fast enough for VRChat; lazy host-FPU reload inside `AMDHV` could later cut syscall latency roughly in half (~1.2–1.5 µs) if ever needed.

---

## 7. Alternative Comparison: HVF Ring-3 vs Userspace Binary Rewriting vs `mach_exception` Traps

| Dimension | **HVF Ring-3 (`AMDHV`)** *(Chosen)* | **Userspace Binary Rewriting** (patch `0F 05` -> `call`) | **macOS `mach_exception` / `SIGILL` Trap** |
| :--- | :--- | :--- | :--- |
| **Unmodified binaries & JITs** (Mono, V8, Wine, anti-tamper, self-modifying code) | **100% native** — never modifies guest code bytes; works with arbitrary JITs and runtime codegen | Fragile — must intercept every `mmap(PROT_EXEC)`/`mprotect` and disassemble/patch dynamic code; breaks checksum/integrity checks and short basic blocks | Cannot trap `0F 05` directly! Executing raw Linux `SYSCALL` on x86-64 macOS enters **XNU's** `SYSCALL` handler with wrong syscall numbers (causing `ENOSYS`/`SIGSYS` or silently invoking the wrong BSD/Mach trap!) |
| **`SYSCALL` latency** | **~2.7 µs** (~365k/s/core); ~15 ns for vDSO | ~50–150 ns (direct function call) | ~5–15 µs (`SIGSYS`/Mach exception IPC round-trip) — **and cannot distinguish colliding syscall numbers** without binary patching |
| **`FS_BASE` / `GS_BASE` (Linux TLS & Wine TEB)** | **Hardware isolated** in VMCB; zero conflict with macOS XNU/dyld `GS_BASE` | **Major conflict**: macOS x86-64 XNU overwrites/owns `GS_BASE` (and `arch_prctl` does not exist; `thread_fast_set_cthread_self64` only sets one base and clashes with macOS libc/Metal threads) | Same macOS `GS_BASE`/`FS_BASE` conflict with host AppKit/Metal threads |
| **32-bit x86 / WoW64 (`INT 0x80`, CS=0x23)** | **Fully supported** via native x86-64 compatibility mode + `#GP` trap | Extremely complex (32-bit compatibility mode was removed from macOS 10.15+ XNU!) | Impossible (macOS XNU dropped 32-bit user-mode segment/LDT support in Catalina) |
| **Memory isolation** | Hardware NPT protects host macOS/Metal memory from guest faults | None (shared process memory; guest bug corrupts host `LKD`/Metal) | None |
| **Engineering complexity** | **Low** (~500 LOC VMM core already proven in Phase 1 PoC) | High (x86-64 decoder, trampoline injector, JIT hook, TLS rewriter) | Medium-High + fundamentally broken for overlapping BSD/Linux syscall numbers |

**Conclusion**: On x86-64 macOS with live `AMDHV`, **HVF Ring-3 execution** is strictly superior to both binary rewriting and `mach_exception` traps. It avoids every XNU x86-64 limitation (removed 32-bit compat mode, `GS_BASE` ownership, XNU `SYSCALL` collisions), preserves 100% byte-for-byte binary & JIT compatibility, provides hardware-isolated zero-copy 47-bit `GVA == GPA == HVA` memory for `liblkd`, and delivers ~2.7 µs syscall latency with zero CPU translation overhead.
