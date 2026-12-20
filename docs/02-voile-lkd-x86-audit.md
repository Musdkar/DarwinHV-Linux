# `voile-lkd` (`LKD` + `wsd` + Engine Glue) x86_64 macOS Porting Audit

**Target Host**: macOS `26.7.2` (Build `25G332`, CLT SDK `26.5`, Apple clang `21.0.0`), `x86_64`, AMD Ryzen 7 9800X3D (Zen 5), AMD Radeon RX 6900 XT  
**Audited Upstream**: [`SpecialOperations/voile-lkd`](https://github.com/SpecialOperations/voile-lkd) at commit `34ac8da7358c7152a4cc3247990ba209f2b2edcc` (tag `v0.1.16-metalfx`), cloned shallowly at `upstream/voile-lkd/`  
**Goal**: Assess exact engineering work to replace `FEXCore` (arm64 JIT) with a native `AMDHV` / `Hypervisor.framework` x86_64 execution host (`hvf-linux-exec`) while reusing `liblkd`, `wsd`, `input`, and `guest`.

---

## 1. Executive Summary

The codebase is **exceptionally portable** to x86_64 macOS — far cleaner than expected:

1. **`liblkd` compiles 82/83 C files for `-arch x86_64` right now with zero warnings.** Only a single file — [`lkd/src/core/usermem.c`](../upstream/voile-lkd/lkd/src/core/usermem.c) (~85 lines of arm64 fault-recoverable copy/CAS asm + `ucontext_t` inspection) — fails to compile.
2. **`wsd` compiles and links cleanly for `-arch x86_64` after a 1-line SDK guard.** In [`wsd/wsd.m`](../upstream/voile-lkd/wsd/wsd.m#L1927), `desc.requiresPrevColorTexture = YES` is a macOS 27 SDK property that fails on CLT SDK 26.5. Guarding it with `respondsToSelector:` yields a zero-warning x86_64 Mach-O binary. Empirically on our discrete RX 6900 XT (`hasUnifiedMemory = 0`), `wsd`'s zero-copy `MTLResourceStorageModeShared` linear texture path **succeeds**, `MTLFXSpatialScaler` is **supported (`YES`)**, and `MTLFXFrameInterpolator` cleanly reports unsupported (`NO`).
3. **4 KiB host pages on x86_64 macOS eliminate an entire class of arm64 pain.** Because `getpagesize() == 4096 == LX_PAGE_SIZE`, LKD's `mm_hps = 4096` automatically neutralizes arm64's hardest workarounds: guarded host pages (`mm_page_guarded`), `memfd` phase shifting (`lkd_fs_map_phase`), `MAP_SHARED` vs private host-page collisions, and 16 KiB code/data SMC fault storms.
4. **Two real x86_64 + `AMDHV` architectural deltas exist and must be designed cleanly up front:**
   - **Host VA layout vs guest address space**: On x86_64 macOS, `libmalloc`'s nano zone occupies `0x6000_0000_0000` (capping the largest contiguous gap at 96 TiB unless `MallocNanoZone=0`, which restores a **127.5 TiB** contiguous gap). More importantly, `Hypervisor.framework` (`AMDHV`) requires `hv_vm_map(hva, gpa, len, flags)` + guest 4-level x86_64 page tables (`CR3`) rather than a raw 127 TiB `PROT_NONE` reservation, and `hv_vm_t` is **not inherited across POSIX `fork()`** (so `ops->fork_child` must recreate the VM and remap inherited VMAs).
   - **AMD Zen 5 CPUID & host clock**: `procfs`/`sysfs` query Intel CPUID leaf `0x4` (cache topology) and `0x15` (TSC frequency), whereas AMD Zen 5 populates `0x8000001D` and `sysctl hw.cpufrequency_max` / `machdep.tsc.frequency`. `DarwinCpuClock.c` queries Apple Silicon `IODeviceTree:/arm-io/pmgr` and must use `sysctlbyname("hw.cpufrequency_max", ...)` on x86_64.

---

## 2. Dry-Compile & Live Host Probe Results (`x86_64` macOS `26.7.2`)

Tested with Apple CLT `clang` (`Apple clang version 21.0.0`, target `x86_64-apple-darwin25.6.0`, macOS SDK `26.5`) into `/tmp/voile-lkd-x86-drybuild` (`upstream/voile-lkd` untouched).

### 2.1 Compilation Results

| Component | Target Flags | Result | Exact Diagnostics |
| :--- | :--- | :--- | :--- |
| `lkd/src/**/*.c` (83 files) | `-arch x86_64 -std=gnu11 -O2 -fno-omit-frame-pointer -D_DARWIN_C_SOURCE -Wall -Wextra -Wno-unused-parameter -Werror=implicit-function-declaration -Werror=incompatible-pointer-types -Werror=int-conversion` | **82 PASS / 1 FAIL** (0 warnings across all 82 passing files) | **Only failure**: `lkd/src/core/usermem.c` — `#error` at line 26 (`!defined(__aarch64__)`), `arm_thread_state64_get_pc`/`get_lr`/`set_pc_fptr`, `__es.__esr`, `__es.__far`, `__ss.__x[0]` (lines 93–113). |
| `wsd/wsd.m` (3,956 lines) | `-arch x86_64 -fobjc-arc -O2 -Wall -Wno-deprecated-declarations` + Cocoa/Metal/MetalFX/QuartzCore/Carbon/AudioToolbox/CoreAudio/IOKit | **1 error** (0 warnings) | `wsd/wsd.m:1927`: `error: property 'requiresPrevColorTexture' not found on object of type 'MTLFXFrameInterpolatorDescriptor *'` (macOS 27 SDK API inside `@available(macOS 27.0, *)`). Replacing with `respondsToSelector:` + KVC compiles and **links cleanly** to `Mach-O 64-bit executable x86_64` with 0 warnings. |
| `wsd/wsdctl.c` | `-arch x86_64 -O2 -Wall` | **PASS** (0 warnings) | Links cleanly to `x86_64` Mach-O executable. |
| `input/obelisk-input.c` | (Not built; requires SDL3 static build via cmake/ninja) | Ready to port | Pure C + SDL3 + CoreFoundation + IOKit HID/Power. Only `input/build.sh` lines 24 & 37 hardcode `arm64`. |
| `guest/*.c` (`steam-hostpid.so`, `xdg-open`) | Target is **Linux x86_64 ELF** (`zig cc -target x86_64-linux-gnu.2.36`) | Already x86_64 | Zero arch porting needed; only requires `zig` (or an x86_64 Linux cross-compiler / prebuilt binaries from Voile release). |

### 2.2 Live Host Measurements (`Ryzen 7 9800X3D` + `RX 6900 XT`, macOS `26.7.2`)

| Probe | Measured Value | Porting Implication |
| :--- | :--- | :--- |
| `getpagesize()` | `4096` | Matches `LX_PAGE_SIZE` (`4096`) 1:1. |
| `mach_timebase_info` | `1 / 1` | `lkd/src/task/time.c:mach_to_ns()` works identically on x86_64. |
| `hw.cpufrequency_max` / `machdep.tsc.frequency` | `4,700,000,000 Hz` / `4,699,996,254 Hz` | Direct replacement for `DarwinCpuClock.c` (`4,700,000 kHz`). |
| Default x86_64 VA map (`mach_vm_region`) | `libmalloc` at `0x6000_0000_0000`, stack at `0x7ff7_b107_9000`, dyld cache `0x7ff8_0000_0000..0x7fff_fe00_0000`; largest gap `[0x1_12df_8000, 0x6000_0000_0000)` = **96.00 TiB** | Flat 112 TiB reservation at `1 TiB` **fails** (`KERN_NO_SPACE = 3`) by default! |
| VA map with `MallocNanoZone=0` | Largest gap `[0x1_125f_b000, 0x7f81_8070_0000)` = **127.50 TiB**; 112 TiB single-entry `VM_PROT_NONE` reservation at `1 TiB` **succeeds** (`kr=0`) | Enables unmodified `lkd/src/mm` flat host window up to ~125 TiB if desired. |
| `MTLDevice` (`RX 6900 XT`) | `AMD Radeon HD GFX10 Family Unknown Prototype`, `hasUnifiedMemory = 0`, `minimumLinearTextureAlignmentForPixelFormat(BGRA8) = 256` | `wsd.m` already queries `minimumLinearTextureAlignmentForPixelFormat:` dynamically (line 2865). |
| `wsd.m` linear `Shared` `MTLBuffer` -> `MTLTexture` | `buf = OK`, `tex = OK` | Zero-copy `mmap` -> `newBufferWithBytesNoCopy:` -> `newTextureWithDescriptor:` (`MTLStorageModeShared`) succeeds on discrete RX 6900 XT! (Still benchmark/verify PCIe coherence & latency vs `Private` blit.) |
| MetalFX support on RX 6900 XT | `MTLFXSpatialScaler = 1`, `MTLFXFrameInterpolator = 0` | MetalFX Spatial upscaling works on RX 6900 XT; FrameGen gracefully disables via `supportsDevice:`. |

---

## 3. Exact `liblkd` <-> Host Engine C API Boundary

Defined in [`lkd/include/lkd/lkd.h`](../upstream/voile-lkd/lkd/include/lkd/lkd.h) and [`lkd/include/lkd/abi_x64.h`](../upstream/voile-lkd/lkd/include/lkd/abi_x64.h), implemented on the engine side by [`fexdarwin/src/LkdGlue.cpp`](../upstream/voile-lkd/fexdarwin/src/LkdGlue.cpp), [`fexdarwin/src/LkdShim.c`](../upstream/voile-lkd/fexdarwin/src/LkdShim.c), and [`fexdarwin/src/LkdLoader.cpp`](../upstream/voile-lkd/fexdarwin/src/LkdLoader.cpp).

> **Link Rule (`lkd.h:7-8`)**: `liblkd.a` uses weak default stubs in `core/` overridden by strong module definitions. The host MUST link with `-Wl,-force_load,liblkd.a` (or `-all_load`).

### 3.1 Register & Syscall Data Structures

- **`lkd_regs`** (`typedef struct lx_user_regs`, [`abi_x64.h:1264-1297`](../upstream/voile-lkd/lkd/include/lkd/abi_x64.h#L1264-L1297)): Exact 27-word (216-byte) Linux x86_64 `struct user_regs_struct` (`NT_PRSTATUS` order):
  `r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi, orig_rax, rip, cs, eflags, rsp, ss, fs_base, gs_base, ds, es, fs, gs`.
- **`lkd_sysreq`** ([`lkd.h:69-72`](../upstream/voile-lkd/lkd/include/lkd/lkd.h#L69-L72)): `{ uint64_t nr; uint64_t a[6]; }` (`rax`, then `rdi, rsi, rdx, r10, r8, r9`). Note: on entry to `lkd_syscall()`, guest `RIP` must already be advanced past the 2-byte `syscall` instruction (`rip += 2`), `rcx = next_rip`, `r11 = rflags`, and `orig_rax = nr` ([`LkdGlue.cpp:770-775`](../upstream/voile-lkd/fexdarwin/src/LkdGlue.cpp#L770-L775)).
- **`lkd_disp`** ([`lkd.h:74-84`](../upstream/voile-lkd/lkd/include/lkd/lkd.h#L74-L84)): Return disposition of `lkd_syscall()`:
  - `LKD_RETURN (0)`: Write `*rax` into guest `RAX`, continue.
  - `LKD_CONTEXT_REPLACED (1)`: Registers were replaced via `ops->set_regs` (`execve`, `rt_sigreturn`, `sud_shortcut`); do NOT overwrite `RAX`.
  - `LKD_EXIT_THREAD (2)` / `LKD_EXIT_GROUP (3)`: Unwind host thread and call `lkd_task_release()`.
  - `LKD_RESTART (4)`: Set `RIP -= 2`, `RAX = *rax` (original syscall nr or `LKD_NR_restart_syscall`), keep `a[0..5]`, then deliver pending signals.
- **`lkd_delivery`** ([`lkd.h:87-97`](../upstream/voile-lkd/lkd/include/lkd/lkd.h#L87-L97)): Signal delivery descriptor passed to `ops->frame_build`: `signo`, `struct lx_siginfo info` (128 B), `handler`, `flags`, `restorer`, `old_mask`, `new_mask`, `use_altstack`, `struct lx_stack_t altstack`.
- **FP kinds** ([`lkd.h:100-101`](../upstream/voile-lkd/lkd/include/lkd/lkd.h#L100-L101)): `LKD_FP_FXSAVE (1)` = 512-byte `struct lx_user_fpregs` (`NT_PRFPREG`); `LKD_FP_XSAVE (2)` = full XSAVE image (`NT_X86_XSTATE`, includes `struct _fpx_sw_bytes` at FXSAVE+464 with `FP_XSTATE_MAGIC1 = 0x46505853`, and `FP_XSTATE_MAGIC2 = 0x46505845` trailer).

### 3.2 All 14 Callbacks in `struct lkd_engine_ops` ([`lkd.h:110-172`](../upstream/voile-lkd/lkd/include/lkd/lkd.h#L110-L172))

| # | Callback | Mandatory | Threading | `AMDHV` / HVF Implementation Notes |
| :- | :--- | :-: | :--- | :--- |
| 1 | `get_regs(t, out)` | Yes | `[owner]` or `[any]` when stopped | Read vCPU GPRs/RIP/RFLAGS/CS/SS/DS/ES/FS/GS + `MSR_FS_BASE`/`MSR_GS_BASE` from in-memory `GuestThread` snapshot (synced on every VM exit). Return `-LX_ESRCH` if target is running on another thread. |
| 2 | `set_regs(t, in)` | Yes | `[owner]` or `[any]` when stopped | Write to `GuestThread` snapshot (flushed to `hv_vcpu_write_register` / `hv_vmx_vcpu_write_vmcs` before next `hv_vcpu_run()`). |
| 3 | `get_fp(t, kind, buf, len)` | Yes | `[owner]` or `[any]` when stopped | Copy from `hv_vcpu_read_fpstate()` (already native x86_64 XSAVE format on Zen 5! Inject `_fpx_sw_bytes` + `FP_XSTATE_MAGIC2` for Linux ABI). |
| 4 | `set_fp(t, kind, buf, len)` | Yes | `[owner]` or `[any]` when stopped | Merge into thread XSAVE buffer and load via `hv_vcpu_write_fpstate()`. |
| 5 | `kick(t)` | Yes | `[any]`, non-blocking | **Huge HVF win**: Set `t->kick_pending = 1`, call `hv_vcpu_interrupt(&t->vcpu, 1)` to immediately force a VM exit if running in guest, AND `pthread_kill(t->pthread, SIGUSR2)` to wake any host blocking syscall (`EINTR`). No JIT-trampoline or 1 ms retry polling loop needed! |
| 6 | `spawn_thread(child, start)` | Yes | `[owner]` of parent | Create host `pthread`, call `lkd_set_current(child)`, call `hv_vcpu_create()` in the new host thread (all threads of a guest process share one `hv_vm_t`!), load `start` regs (`rax=0`, `rsp`, `rip`, `fs_base`), enter `hv_vcpu_run()` loop. |
| 7 | `invalidate_code(gva, len)` | Yes | `[any]` | No JIT cache to flush! Under `AMDHV`, repurpose (or pair with an MM hook) for **guest TLB shootdown** across vCPUs when `mprotect`/`munmap`/`mremap` changes PTEs (`hv_vcpu_flush` / `hv_vcpu_interrupt`). Note: `ptrace POKEDATA` into read-only code writes coherent RAM directly; CPU I-cache snoops D-cache on x86_64! |
| 8 | `frame_build(t, d)` | Yes | `[owner]` | Build exact Linux `struct lx_rt_sigframe` (440 B) + 64-byte-aligned `XState` on guest stack (skipping 128-byte red zone or using `d->altstack`) via `lkd_user_write()`. Reuse logic directly from [`LkdGlue.cpp:489-555`](../upstream/voile-lkd/fexdarwin/src/LkdGlue.cpp#L489-L555) & [`GuestSignalAbi.h`](../upstream/voile-lkd/fexdarwin/include/GuestSignalAbi.h). Set `RIP=handler`, `RSP=FrameAddr`, `RDI=signo`, `RSI=&info`, `RDX=&uc`, `RAX=0`, `CS=0x33`, clear `DF`/`RF`/`TF`, reset FPU (`FCW=0x37f`, `MXCSR=0x1f80`). |
| 9 | `frame_restore(t, mask, stack)` | Yes | `[owner]` | Pop `RtSigFrame` at `RSP - 8` via `lkd_user_read()`, restore GPRs, `RIP`, `CS` (supporting 32-bit WoW64 return), `RFLAGS` (clearing `RF`), XSAVE state, and return `uc_sigmask` + `uc_stack`. Reuse from [`LkdGlue.cpp:557-584`](../upstream/voile-lkd/fexdarwin/src/LkdGlue.cpp#L557-L584). |
| 10 | `exec_image(t, img)` | Yes | `[owner]` | Tear down old guest page tables/NPT mappings (if reusing `hv_vm_t`), load ELF + `PT_INTERP` using [`LkdLoader.cpp`](../upstream/voile-lkd/fexdarwin/src/LkdLoader.cpp) (completely FEX-independent — uses only `lkd_dispatch` + `lkd_user_write`!), zero GPRs, set `RIP`/`RSP`, zero `FS`/`GS` bases and IA32 GDT TLS entries, `RFLAGS=0x202`, clean FPU. |
| 11 | `fork_prepare(t)` | Optional | `[owner]` | Lock host thread list & GPA/PT allocator mutex before `fork()`. (Verify `hv_vm_map` CoW interaction — see §4.2.) |
| 12 | `fork_parent(t, host_child)` | Optional | `[owner]` | Release locks in parent. |
| 13 | `fork_child(t)` | Optional | `[owner]` | **Critical for `AMDHV`**: `hv_vm_t` does NOT survive `fork()`. Create a new `hv_vm_create()` + `hv_vcpu_create()` in the child process, rebuild GPA/PT mappings from inherited `t->mm` VMAs (eagerly or lazily on `#PF`), reset single-thread list, restart supervisor watchdog. |
| 14 | `set_single_step(t, enable)` | Optional (`NULL`) | `[any]` / `[owner]` | Easy on x86_64 HVF! Toggle guest `RFLAGS.TF` (bit 8) and intercept `#DB` (exception bitmap bit 1) to report `SIGTRAP` (`TRAP_TRACE`) via `lkd_fault()`. Gives full `PTRACE_SINGLESTEP` support (arm64 FEX leaves this `NULL`). |
| 15 | `sud_shortcut(t, nr)` | Optional (`NULL`) | `[owner]` | Fast-path for Wine `PR_SET_SYSCALL_USER_DISPATCH` (`EAX = -1` packer spam, [`LkdGlue.cpp:672-697`](../upstream/voile-lkd/fexdarwin/src/LkdGlue.cpp#L672-L697)); reads `TEB+0x330` / `+0x378` via `gs_base` + `lkd_user_read()`. Portable as-is. |

### 3.3 Core Entry Points the Engine Calls into `liblkd`

1. **Setup**: `lkd_init_config(&cfg)` -> `lkd_init(&ops)` -> `lkd_task_create_main(&spec)` -> `lkd_set_current(task)` -> `lkd_task_set_engine_data(task, gt)`.
2. **Syscall loop**: `lkd_syscall(t, &rq, &rax)` (and `lkd_dispatch(t, &rq)` inside the ELF loader to avoid ptrace stops).
3. **Signals & faults**: `lkd_signal_pending(t)` (lock-free), `lkd_signal_next(t)` (loop until `0`; `< 0` means exit thread), `lkd_fault(t, signo, si_code, addr, err, trapno)` (on guest `#PF`, `#UD`, `#DE`, `#BP`/`INT3`, `#DB`, `#GP`), `lkd_task_release(t, &status)` (if returns `1`, `_exit(status)`).
4. **Private shim calls currently bridged by [`fexdarwin/src/LkdShim.c`](../upstream/voile-lkd/fexdarwin/src/LkdShim.c)** (18 tiny wrappers over `lkd/src/include/*.h`):
   - VMA inspection: `lkd_mm_window_size`, `lkd_mm_find`, `lkd_mm_find_nowait`
   - Bootstrapping: `lkd_fs_install_stdio`, `lkd_mm_set_brk_start`, `lkd_mm_set_stack_start`, `lkd_proc_set_layout`, `lkd_vfs_mount_bind`, `lkd_fs_set_root_ro`
   - CPUID/clock for `/proc/cpuinfo` & `/sys`: `lkd_procfs_set_cpuid`, `lkd_procfs_set_cpu_max_khz`
   - SMC/guard hooks (`lkd_mm_watch_code`, `lkd_mm_code_write_fault`, `lkd_mm_guard_*`): **obsolete / unused** on x86_64 native HVF!

### 3.4 How `liblkd` Implements Key Linux Subsystems & Guest Memory Access

- **Direct `lkd_g2h(gva)` dereferences**: `liblkd` assumes guest address `g` lives in the host process's VA space at `lkd_guest_base + g` ([`lkd.h:37-40`](../upstream/voile-lkd/lkd/include/lkd/lkd.h#L37-L40)). Exhaustive grep of `lkd/src/` shows **only 4 places** dereference host pointers derived from `gva`:
  1. [`lkd/src/core/usermem.c`](../upstream/voile-lkd/lkd/src/core/usermem.c#L163-L225): `lkd_user_read`, `lkd_user_write`, `lkd_user_zero`, `lkd_user_strn`, `lkd_user_cmpxchg32` (used by 98% of syscalls).
  2. [`lkd/src/fs/file.c:115-135`](../upstream/voile-lkd/lkd/src/fs/file.c#L115-L135): `fs_host_io()` validates via `lkd_mm_check_range()` then passes `lkd_g2h(gva)` directly to host `read`/`write`/`pread`/`pwrite`.
  3. [`lkd/src/net/sockmsg.c:61,177,263`](../upstream/voile-lkd/lkd/src/net/sockmsg.c#L46-L68): passes `lkd_g2h(gva)` directly in `struct iovec` to host `sendmsg`/`recvmsg`.
  4. [`lkd/src/mm/{window.c,mm.c,remap.c,remote.c}`](../upstream/voile-lkd/lkd/src/mm/mm.c): manages the host backing via `mmap(MAP_FIXED)`, `mprotect`, `mach_vm_map`, `mach_vm_remap`, `pread`/`memset`.
- **`mmap` / `brk` / `mprotect` / `munmap` / `mremap`**: Full AVL VMA tree (`vma.c`), `mm_rwlock` using `os_sync_wait_on_address` (avoids macOS `pthread_rwlock` signal freeze!), `mm_window_reserve()` reserves a single-entry `VM_PROT_NONE` region (`window.c:28-34`) to prevent XNU `ANON_CHUNK_SIZE` map-entry zone exhaustion panics.
- **`clone` / `fork` / `vfork` / `execve`** ([`task/clone.c`](../upstream/voile-lkd/lkd/src/task/clone.c), [`task/exec.c`](../upstream/voile-lkd/lkd/src/task/exec.c)):
  - `CLONE_THREAD` -> `ops->spawn_thread()` in same host process.
  - `CLONE_VM` without `CLONE_THREAD` (`vfork`, `posix_spawn`) -> "cohosted" host thread sharing parent's `mm`; migrates to a forked host process on `execve` (`clone_migrate_fork`).
  - No `CLONE_VM` (`fork`) -> `lkd_fork_host()` locks all modules in rank order, calls host `fork()`, resets child state, calls `ops->fork_child()`.
  - `execve` -> `lkd_exec_prepare()` resolves `#!` scripts & checks ELF64 `EM_X86_64`, `task_de_thread()` kills sibling threads, `lkd_exec_commit()` tears down old `mm` & `CLOEXEC` fds, `ops->exec_image()` maps new ELF in-place (no host re-exec needed!).
- **`futex` & `/dev/ntsync`** ([`sig/futex.c`](../upstream/voile-lkd/lkd/src/sig/futex.c), [`sig/ntsync.c`](../upstream/voile-lkd/lkd/src/sig/ntsync.c)):
  - Private futexes sleep on the task's per-thread wake pipe (`wake_rd`/`wake_wr`, polled in `block.c`); shared futexes and `/dev/ntsync` objects live in family-shared `MAP_SHARED` files (`futex.shm`, `ntsync.shm`) and wait via macOS `os_sync_wait_on_address(SHARED)`. Completely architecture-independent!
  - Uses `lkd_user_cmpxchg32()` (`usermem.c`) for atomic futex ops (`FUTEX_WAKE_OP`, PI futexes).
- **Signals** ([`sig/deliver.c`](../upstream/voile-lkd/lkd/src/sig/deliver.c), `queue.c`, `send.c`, `famsvc.c`): Software per-task/per-process queues + cross-process `famsvc` UNIX socket + per-task wake pipe + `ops->kick(t)`. Completely architecture-independent!
- **TLS (`fs_base`/`gs_base` & WoW64 `int $0x80`)**:
  - 64-bit `arch_prctl(ARCH_SET_FS/GS, ARCH_GET_FS/GS)` ([`task/sys.c:713-733`](../upstream/voile-lkd/lkd/src/task/sys.c#L713-L733)) and `CLONE_SETTLS` ([`task/clone.c:161`](../upstream/voile-lkd/lkd/src/task/clone.c#L161)) read/write `lkd_regs.fs_base`/`gs_base` directly via `ops->get_regs`/`set_regs`. Under `AMDHV`, this maps directly to hardware `VMCS_GUEST_FS_BASE`/`GS_BASE` (and `WRFSBASE`/`WRGSBASE` work natively at full speed!).
  - **WoW64 32-bit TLS**: Wine's new WoW64 executes `int $0x80` with `EAX = 243` (`IA32 set_thread_area`) / `244` (`get_thread_area`) to allocate GDT entries 12–14 for 32-bit `%fs` ([`fexdarwin/src/Ia32Syscall.cpp`](../upstream/voile-lkd/fexdarwin/src/Ia32Syscall.cpp)). On `AMDHV`, the guest's GDT is a real x86_64 GDT in guest memory and `int $0x80` triggers a real IDT `#GP` (or vector `0x80` gate) into the hypervisor — handling `IA32_NR_set_thread_area`/`get_thread_area` directly writes GDT entries 12–14 in guest RAM!
- **`ptrace`** ([`lkd/src/ptrace/*`](../upstream/voile-lkd/lkd/src/ptrace/)): Cooperative family-wide `MAP_SHARED` table (`LKD_PTRACE_FD`, 512 slots) locked with mutex + `fcntl(F_SETLKW)`, waking tracees/tracers over `famsvc`. Completely architecture-independent!

---

## 4. Complete Catalog of `arm64`-Specific Assumptions & x86_64 Fixes

### 4.1 `lkd/` Audit (Every Single Arch Dependency)

| # | File & Line | arm64 Assumption | x86_64 macOS Status & Exact Fix |
| :- | :--- | :--- | :--- |
| 1 | [`lkd/src/core/usermem.c:25-117`](../upstream/voile-lkd/lkd/src/core/usermem.c#L25-L117) | `#if !defined(__aarch64__) #error`; arm64 asm `_lkd_uc_copy` (`ldp`/`stp`/`ldrb`/`strb`) and `_lkd_uc_cas32` (`ldaxr`/`stlxr`); `ucontext_t` recovery reads `arm_thread_state64_get_pc/lr`, `__es.__esr`, `__es.__far`, sets `__ss.__x[0] = -1`. | **MUST PORT (~60 lines)**. Add `#elif defined(__x86_64__)` branch: leaf SysV asm `_lkd_uc_copy` (`rdi=dst, rsi=src, rdx=n`, `rep movsb` or 16B loop + tail, returns `rax=0`, does NOT touch `rsp`) and `_lkd_uc_cas32` (`rdi=p, rsi=expected, edx=desired`, `mov (%rsi), %eax; lock cmpxchg %edx, (%rdi); jne 2f; xor %eax,%eax; ret; 2: mov %eax,(%rsi); mov $1,%eax; ret`). In `lkd_fault_try_recover`: read `uc->uc_mcontext->__ss.__rip`; if in `[lkd_uc_copy_begin, lkd_uc_copy_end)`, set `__ss.__rip = *(uint64_t *)__ss.__rsp; __ss.__rsp += 8; __ss.__rax = (uint64_t)-1;` (on x86_64 `SIGSEGV`/`SIGBUS`, `__es.__err & 2` indicates write and `__es.__faultvaddr` is the faulting address if SMC/guard hooks are ever used). |
| 2 | [`lkd/CMakeLists.txt:7-9`](../upstream/voile-lkd/lkd/CMakeLists.txt#L7-L9) | `if(NOT APPLE OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64") message(WARNING ...)` | Allow `x86_64` in CMake warning check (and optionally add a standalone `Makefile` / build script so Apple CLT builds `liblkd.a` without needing CMake/Ninja). |
| 3 | [`lkd/src/mm/window.c:18,21,52,61`](../upstream/voile-lkd/lkd/src/mm/window.c#L18-L62) | Initializes `mm_hps = 16384` (overridden at runtime by `getpagesize()` at line 52 -> `4096`!). `MACOS_USER_TOP = 0x7ffffe000000ull`, default candidates `8 TiB`, `16 TiB`, `32 TiB`. | On x86_64 macOS without `MallocNanoZone=0`, `0x6000_0000_0000` (96 TiB) is occupied by `libmalloc`, so a 112–127 TiB window at `1 TiB` fails unless `MallocNanoZone=0` is set (which restores a 127.5 TiB hole) **or** `AMDHV` decouples GVA from host VA (see §4.2). Also verify `watch.c:73-74`: on 4 KiB pages, a 127 TiB window allocates a `4 GiB` `MAP_NORESERVE` watch bitmap (vs 1 GiB on 16 KiB) — bypass `mm_watch_init()` completely when running under `AMDHV` (no JIT SMC watching needed!). |
| 4 | [`lkd/src/mm/mm.c:372`](../upstream/voile-lkd/lkd/src/mm/mm.c#L372), [`remap.c`](../upstream/voile-lkd/lkd/src/mm/remap.c), [`fs/memfd.c:134`](../upstream/voile-lkd/lkd/src/fs/memfd.c#L134) | 16 KiB host-page workarounds (`mm_page_guarded`, `memfd` phase shift, `MAP_SHARED` congruence, `mm_host_conflict`). | **FREE WIN on x86_64!** Because `mm_hps == GP == 4096`, `HP_DOWN == 4K align`, `want_phase == 0` always, and `mm_page_guarded()` can NEVER return 1 (a single 4 KiB page has at most 1 VMA). Zero code changes required for correctness; `memfd.c:134` (`want >= 16384`) never triggers because `want` is always `0`. |
| 5 | [`lkd/src/procfs/global.c:170-221`](../upstream/voile-lkd/lkd/src/procfs/global.c#L170-L221), [`lkd/src/procfs/sysfs.c:199`](../upstream/voile-lkd/lkd/src/procfs/sysfs.c#L199) | Queries Intel CPUID leaf `0x4` for cache topology (`/proc/cpuinfo` `cache size` + `/sys/devices/system/cpu/cpuN/cache`) and leaf `0x15` for TSC frequency (`bogomips` / `cpu MHz`). | **AMD Zen 5 fix**: On AMD (`AuthenticAMD`), deterministic cache parameters live in CPUID leaf **`0x8000001D`** (identical bit layout to Intel leaf 4!), not leaf `0x4` (which returns 0 on AMD). Fall back to `0x8000001D` when leaf `0x4` returns type `0` (or synthesize leaf `0x4` in the engine's CPUID provider), and supply `machdep.tsc.frequency` / `hw.cpufrequency_max` via `lkd_procfs_set_cpu_max_khz()`. |
| 6 | [`lkd/src/task/time.c:108`](../upstream/voile-lkd/lkd/src/task/time.c#L108) | Comment: `/* proc_taskinfo times are in mach absolute time units on arm64 */`, converts via `mach_to_ns()`. | **Already works on x86_64!** `mach_timebase_info` returns `1/1`, and `pti_total_user`/`pti_total_system` are in Mach absolute time (ns) on x86_64 too. |
| 7 | [`lkd/src/core/fdrec.c:16`](../upstream/voile-lkd/lkd/src/core/fdrec.c#L16), [`lkd/src/net/eventfd.c:24`](../upstream/voile-lkd/lkd/src/net/eventfd.c#L24), [`lkd/src/core/stubs_task.c:30`](../upstream/voile-lkd/lkd/src/core/stubs_task.c#L30) | `16384`-byte POSIX shm regions (`REC_SIZE`, `EFD_REGION`). | **Already works on x86_64!** `16384` is a multiple of `4096`, so `mmap(16384)` works cleanly on 4 KiB pages. |

### 4.2 Architectural Bridge: Pairing `liblkd` Memory Model with `AMDHV` (`Hypervisor.framework`)

This is the single most important design decision for the x86_64 port:

- **How `liblkd` works today**: Guest virtual address `g` maps to host pointer `hva = lkd_guest_base + g`. `mmap`/`mprotect`/`munmap`/`mremap` directly call host `mmap`/`mprotect`/`mach_vm_remap`, and `fork()` uses XNU copy-on-write on the host process address space.
- **Recommended `AMDHV` Integration (Hybrid Flat-Host + Dynamic GPA/CR3 Shadowing)**:
  1. Launch `hvf-linux-exec` with `MallocNanoZone=0` (or `setenv` + self-exec if unset) so `liblkd` reserves a contiguous ~125 TiB host window at `lkd_guest_base = 0x100_0000_0000` (giving guest addresses `0 .. ~0x7d00_0000_0000`, covering EAC's `0x7001_0000_0000` fixed mappings!).
  2. **All of `liblkd` (`usermem.c`, `fs/file.c`, `net/sockmsg.c`, `mm/*`, `futex.c`, `ntsync.c`, `ptrace/*`) keeps working with ZERO changes to how guest pointers are accessed!**
  3. Add a thin `mm` shadow-sync hook (3 callbacks in `lkd_engine_ops` or direct hooks in `mm.c`: `on_map(gva, len, prot)`, `on_protect(gva, len, prot)`, `on_unmap(gva, len)`):
     - Allocate compact Guest Physical Address (GPA) ranges from a GPA allocator (e.g., `[0x0010_0000, 0x20_0000_0000)` = 128 GiB GPA space).
     - Call `hv_vm_map(lkd_g2h(gva), gpa, len, hv_flags)` to back those GPAs with the **exact same host RAM pages** `liblkd` just mapped!
     - Wire 4-level x86_64 guest page tables (`CR3` -> PML4/PDPT/PD/PT, 4 KiB pages!) mapping `gva -> gpa` with exact Linux `R/W/X` + `U` bits (`NX` enforced natively in hardware!).
     - On `on_unmap` / `on_protect`: update guest PTEs, shoot down TLBs on other vCPUs (`hv_vcpu_interrupt`), and `hv_vm_unmap(gpa, len)` on unmap.
     - *(Lazy alternative)*: Only map VMAs into GPA + guest CR3 on first guest `#PF` (or NPT fault) by querying `lkd_mm_find(t->mm, cr2, ...)`, and only eagerly unmap/downgrade on `munmap`/`mprotect`/`mremap`! Lazy population avoids ever calling `hv_vm_map` on Wine's multi-gigabyte `PROT_NONE` reservations!
  4. **Crucial `fork()` verification item**: Because `hv_vm_t` is owned by the Mach task and does **not** survive `fork()`:
     - In `ops->fork_child(t)`: call `hv_vm_create()`, allocate a fresh CR3 page table + vCPU, and let lazy `#PF` (or an eager VMA walk of `t->mm`) map inherited VMAs into the child's new VM!
     - **Empirical check needed in `prototype/hvf-linux-exec`**: Verify whether XNU/AMDHV `hv_vm_map()`'d `MAP_PRIVATE` pages in the parent remain copy-on-write safe across `fork()` (or if `fork_prepare` must mark parent GPA mappings read-only / unmap private ranges before `fork()` so a guest store after `fork()` cannot bypass XNU CoW via pinned NPT pages).

### 4.3 `fexdarwin/` Glue: What Is Replaced vs Reused

| File(s) in `fexdarwin/` | Disposition for `hvf-linux-exec` |
| :--- | :--- |
| `DarwinHostFeatures.*`, `DarwinSignalDelegator.*`, `DarwinSyscallHandler.*`, `CodeValidation.*`, `GuardAlias.*`, `GuardedLoadPatch.*`, `GuardedStore.*`, `GuestMemory.*`, `ElfLoader.*` | **Delete / Replace entirely** — all FEXCore/arm64-specific JIT, 16 KiB guard-page, and non-LKD legacy code! |
| `LkdLoader.cpp`, `LkdLoader.h` | **Reuse almost verbatim!** Pure C++ ELF64 + `PT_INTERP` + stack/auxv builder calling only `lkd_dispatch` & `lkd_user_write`. Only replace `G->CTX->RunCPUIDFunction(1, 0).edx` (line 336/603) with native `__cpuid(1, ...)`. |
| `GuestSignalAbi.h`, `LkdGlue.cpp` (`FrameBuild`, `FrameRestore`, `SudShortcut`, `DumpThreads`, `SupervisorWatchThread`) | **Reuse logic**, replacing `FEXCore::Core::CPUState` reads/writes with `AMDHV` `GuestThread` register/XSAVE structs. Note: expand `Linux::XState` if exposing AVX-512, or mask `XCR0 = 0x7` (x87+SSE+AVX, 832 B) for clean `GuestSignalAbi.h` compatibility! |
| `LkdGlue.cpp` (`fexdarwin_kick_trampoline` arm64 asm lines 39–50, `pthread_jit_write_protect_np` line 643) | **Delete!** Not needed under `Hypervisor.framework` (`hv_vcpu_interrupt` replaces signal-trampoline JIT kicks; no `MAP_JIT` exists). |
| `DarwinCpuClock.c` | **Replace** `IODeviceTree:/arm-io/pmgr` with `sysctlbyname("hw.cpufrequency_max", ...)` / 1000. |
| `Ia32Syscall.cpp` | **Adapt** for `AMDHV` guest GDT (entries 12–14) to support Wine WoW64 `int $0x80` (`set_thread_area`/`get_thread_area`). |

### 4.4 `wsd/`, `input/`, and `guest/` Audit

- **`wsd/`** ([`wsd/build.sh`](../upstream/voile-lkd/wsd/build.sh), [`wsd/wsd.m`](../upstream/voile-lkd/wsd/wsd.m), [`wsd/wsdctl.c`](../upstream/voile-lkd/wsd/wsdctl.c)):
  - `wsd/build.sh:6` & `build.sh:14`: Change `-arch arm64` -> `-arch x86_64` (or `$(uname -m)`).
  - `wsd/wsd.m:1927`: Guard `desc.requiresPrevColorTexture = YES;` with `#if defined(__MAC_27_0)` or `[desc respondsToSelector:@selector(setRequiresPrevColorTexture:)]` so CLT SDK 26.5 compiles cleanly.
  - **Discrete GPU (`RX 6900 XT`) runtime notes**:
    - `wsd.m:2865` already queries `[g_dev minimumLinearTextureAlignmentForPixelFormat:pf]` (returns `256` on RX 6900 XT). Ensure Neptune's client/server stride alignment respects 256-byte rows (or `wsd`'s `WSD_EV_HELLO` / buffer negotiation stays aligned to 256 B; typical resolutions like 1920x4=7680, 1280x4=5120, 2560x4=10240 are already multiples of 256!).
    - `wsd.m:2882-2889` (`newBufferWithBytesNoCopy:... MTLResourceStorageModeShared` -> `newTextureWithDescriptor:` `MTLStorageModeShared`) **verified working** at API level on RX 6900 XT. Still verify live frame visual correctness & PCIe read throughput (if GPU sampling a `Shared` linear texture over PCIe bottlenecks FPS, optionally blit to a `MTLStorageModePrivate` texture on `!g_dev.hasUnifiedMemory`).
    - MetalFX Spatial (`MTLFXSpatialScaler`) is supported on RX 6900 XT; MetalFX FrameGen (`MTLFXFrameInterpolator`) cleanly self-disables.
    - Audio (`CoreAudio` / `VoiceProcessingIO`) uses `getpagesize()` dynamically (`wsd.m:2693`) and has zero arch-specific code.
- **`input/`** ([`input/build.sh`](../upstream/voile-lkd/input/build.sh), [`input/obelisk-input.c`](../upstream/voile-lkd/input/obelisk-input.c)):
  - Change `arm64` -> `x86_64` in `input/build.sh:24` (`-DCMAKE_OSX_ARCHITECTURES=x86_64`) and line 37 (`clang -arch x86_64`). Zero arch-specific code in `obelisk-input.c`.
- **`guest/`** ([`guest/steam-hostpid.c`](../upstream/voile-lkd/guest/steam-hostpid.c), [`guest/xdg-open.c`](../upstream/voile-lkd/guest/xdg-open.c)):
  - Already x86_64 Linux userland code! `steam-hostpid.so` is essential for Steam games like VRChat (makes `steamclient.so`'s `getpid()` read `/proc/self/lkd_host_pid` while keeping Wine's guest PIDs intact, and intentionally compiles with `-fno-stack-protector` so `%fs:0x28` is never read during Wine signal handlers).

---

## 5. How `voile-lkd` Handles Linux EAC & VRChat Requirements

Audited from [`docs/V1.md`](../upstream/voile-lkd/docs/V1.md), [`docs/journal/eac-controls-digest.md`](../upstream/voile-lkd/docs/journal/eac-controls-digest.md), [`docs/journal/eac-probes-digest.md`](../upstream/voile-lkd/docs/journal/eac-probes-digest.md), [`lkd/docs/status/ptrace.md`](../upstream/voile-lkd/lkd/docs/status/ptrace.md), and [`fexdarwin/src/main.cpp:129-145`](../upstream/voile-lkd/fexdarwin/src/main.cpp#L129-L145).

### 5.1 EOS Linux EAC Bootstrapper & Runtime Contract (Already Implemented in `liblkd`)

Modern EOS EAC (used by Rocket League, ELDEN RING, and VRChat) selects `linux64` under Linux Wine and exercises a very specific kernel surface — **all of which `liblkd` already implements and passes**:

1. **PE Bootstrapper -> Native Linux ELF Handoff**:
   - Issues raw Linux `syscall`s (`getpid`, `memfd_create(name, MFD_ALLOW_SEALING=2)`, `write` of decoded ~13.8 MB ELF, `openat`/`read` of `/proc/<pid>/maps`).
   - Parses `/proc/self/maps` for the **first** line matching `/libc-` or `libc.so`, validates `ELF64`, `e_machine == 62 (EM_X86_64)`, `ET_DYN`, `e_phentsize == 56`, and calls `dlopen("/proc/self/fd/N")` + `dlsym`.
   - **High fixed address requirement**: The EAC bootstrapper maps fixed addresses at **`0x7001_0000_0000`+** (`main.cpp:233-234`), so guest `TASK_SIZE` MUST exceed `2^46` (`64 TiB`) — at least ~`120+ TiB` (`0x7e00_0000_0000`+).
2. **Process Tree & `/proc` Metadata**:
   - Wine **must not be PID 1** (`pid == 1` -> EAC `502 / Launch Error: 256` in 39 ms!). `liblkd` defaults `first_pid = 2` with a live parent readable in `/proc/<ppid>/{comm,exe,cmdline,status}`.
   - Must run as non-root UID (e.g., `1000`), with loopback `127.0.0.1` TCP working before DNS/TLS.
   - Reads `/proc/self/exe`, `/proc/<child>/maps` (cross-process!), `/proc/mounts`, `/proc/cpuinfo`, `/sys/devices/system/clocksource/clocksource0/*`.
   - Probes `/sys/devices/virtual/dmi/id/{board_name,product_name}`, `/sys/class/dmi/id/*`, `/proc/bus/pci/devices`, container markers (`/.dockerenv`, `/.flatpak-info`, `/run/.containerenv`) — `liblkd` cleanly returns `ENOENT` (which EAC accepts!).
3. **29-Step Cross-Process `ptrace` Injection Sequence** ([`eac-probes-digest.md:220-280`](../upstream/voile-lkd/docs/journal/eac-probes-digest.md#L220-L280), [`ptrace.md:30`](../upstream/voile-lkd/lkd/docs/status/ptrace.md#L30)):
   - Worker thread `clone(0x1200011)` (`fork`) creates a child; child runs `prctl(PR_SET_DUMPABLE, 0)`, `PTRACE_TRACEME`, `tgkill(self, self, SIGSTOP)` -> parent `wait4` sees `0x137f`.
   - Tracer sets `PTRACE_SETOPTIONS(0x11)` (`PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXEC`) and traces syscalls (`PTRACE_SYSCALL`, wait status `0x857f`).
   - Child creates a second ~7.76 MB `memfd` (without `FD_CLOEXEC`), seals it (`fcntl(F_ADD_SEALS, 0xf)`), verifies the game `.exe`, and `execve`s the Wine loader -> tracer gets `0x4057f` (`PTRACE_EVENT_EXEC`), calls `PTRACE_GETSIGINFO`, then traces execve exit (`orig_rax=59, rax=0, eflags=0x202, fs_base=0`).
   - Tracer reads `/proc/<child>/maps`, uses `PTRACE_PEEKDATA` + `PTRACE_POKEDATA` (forced write into read-only code!) to plant `0xcc` (`INT3`) at `_start`.
   - On `SIGTRAP` (`0x57f`, `si_code = 128 = SI_KERNEL`, `rip = int3 + 1`, `orig_rax = -1`, `cs = 0x33`, `ss = 0x2b`), tracer restores the original bytes (`POKEDATA`), rewinds `RIP - 1` (`SETREGSET NT_PRSTATUS`, exact 216 bytes), saves `NT_PRFPREG` (512-byte FXSAVE), pokes `"/proc/self/fd/N"` and return address **`9`** onto the tracee stack, sets `RDI/RSI=1/RDX=0/RIP=dlopen/RSP`, and `CONT`s.
   - When `dlopen` returns to address **`9`**, the guest page-faults (`#PF` -> `SIGSEGV`, status `0xb7f`, `si_addr = 9`). Tracer reads `RAX`, restores saved GPRs + FXSAVE, and `CONT(0)`s the game process!
4. **Critical Note for `AMDHV` CPUID & VM Detection**:
   - In [`eac-controls-digest.md`](../upstream/voile-lkd/docs/journal/eac-controls-digest.md#L23-L24), EAC explicitly returned `502 / Cannot run under Virtual Machine.` on WSL2 and ARM HVF+FEX, while **accepting** QEMU TCG and `voile-lkd` (which exposes no DMI/PCI hypervisor devices in `/sys` or `/proc`).
   - Under `AMDHV`, the guest executes CPUID natively (intercepted by `AMDHV` / our host VM exit handler). Keep `/sys` and `/proc` free of VM/DMI/PCI artifacts (already true in `liblkd`), and make sure our `AMDHV` CPUID handler presents consistent host Zen 5 CPUID leaves (and test both with and without CPUID leaf `1` ECX bit 31 `hypervisor` bit; note `voile-lkd` warns against spoofing, and FEX's hypervisor bit alone did NOT trigger VM refusal in `voile-lkd`).
5. **VRChat / Proton EAC & Fork Additions**:
   - Note that VRChat uses **both** the EOS EAC bootstrapper (`start_protected_game.exe`) and optionally `PROTON_EAC_RUNTIME` (`easyanticheat_x64.so`) depending on launch mode; because `liblkd` provides a full x86_64 Linux ABI (including `steam-hostpid.so` for Steam IPC, `/dev/ntsync` for Unity/Wine threading, and `512 MiB` Neptune upload cap in `tools/patches/neptune-512mib-resource-update-cap.patch`), both paths work cleanly inside the Linux x86_64 guest.
   - SpecialOperations' fork also added a `questvrbridge` check in `fexdarwin/src/main.cpp:131-145` (auto-setting `NPT_FEX_VR=1` when `openvrpaths.vrpath` references `questvrbridge`), MetalFX Spatial/FrameGen, and `VoiceProcessingIO` mic AEC in `wsd.m` (highly relevant for VRChat voice chat!).

---

## 6. Concrete x86_64 Porting Roadmap

### Phase 1: Build Native x86_64 `liblkd.a` + `wsd` (0.5–1 day)
1. Port [`lkd/src/core/usermem.c`](../upstream/voile-lkd/lkd/src/core/usermem.c) to x86_64 (~60 lines: `_lkd_uc_copy`, `_lkd_uc_cas32`, `lkd_fault_try_recover` using `__ss.__rip`/`__rsp`/`__rax`).
2. Add AMD `0x8000001D` cache fallback in `lkd/src/procfs/global.c` & `sysfs.c` so `/proc/cpuinfo` and `/sys/devices/system/cpu/cpuN/cache` populate accurately on Zen 5.
3. Add a simple Apple CLT `Makefile` (or update `CMakeLists.txt`) to build `liblkd.a` and run `lkd/tests/test_*.c` natively on x86_64 macOS!
4. Patch `wsd/wsd.m:1927` (`requiresPrevColorTexture` SDK 26.5 guard) and `wsd/build.sh` (`-arch x86_64`) -> build working native x86_64 `wsd` and `wsdctl`.

### Phase 2: `AMDHV` Execution Host (`hvf-linux-exec`) <-> `liblkd` Glue (2–4 days)
1. Implement `lkd_engine_ops` over `Hypervisor.framework` (`AMDHV`):
   - **Guest execution environment**: Minimal ring-3 / ring-0 trampoline or direct ring-3 execution in long mode (`CS=0x33`, `SS=0x2b`, `EFER.LME|LMA|SCE|NXE`, `CR0.PE|PG|WP|NE|MP`, `CR4.PAE|OSFXSR|OSXMMEXCPT|OSXSAVE|FSGSBASE`, `XCR0=0x7`).
   - **Syscall & exception interception**: Either configure `IA32_LSTAR` / IDT to jump to a 1-page ring-0 guest stub containing `HLT` / `VMMCALL` (causing a clean VM exit back to `hvf-linux-exec` with full guest GPRs, `RCX=next_rip`, `R11=rflags`, `CR2`, error code, vector!) — **this gives 100% hardware-exact `#PF`, `#GP`, `#UD`, `#DE`, `#BP` (`INT3`), `#DB`, `SYSCALL`, and `int $0x80` semantics!**
   - **Memory bridge**: Set `MallocNanoZone=0` so `liblkd` keeps its 125 TiB flat host window at `1 TiB`; add `hv_vm_map(lkd_g2h(gva), gpa, len, perms)` + 4-level guest CR3 page tables synced lazily on `#PF` and eagerly unmapped/downgraded via `mm` hooks on `munmap`/`mprotect`/`mremap`.
   - **Fork bridge**: Implement `ops->fork_child` to create a fresh `hv_vm_create()` + vCPU in the child process and remap inherited VMAs; verify parent `MAP_PRIVATE` CoW safety across `fork()`.
   - **Reuse** `LkdLoader.cpp`, `GuestSignalAbi.h`, `FrameBuild`/`FrameRestore`, `SudShortcut`, and `Ia32Syscall.cpp` (writing real guest GDT entries 12–14).
2. Replace `DarwinCpuClock.c` with `sysctlbyname("hw.cpufrequency_max", ...)`.
3. Validate against `voile-lkd`'s existing x86_64 ELF witnesses (`tests/elf-x86_64/src/w01..w39`) and `test_ptrace_eac`!

### Phase 3: End-to-End Wine + Neptune + `wsd` + VRChat/EAC Bring-up
1. Port `input/build.sh` (`x86_64` SDL3) if gamepad support is needed.
2. Verify `wsd` zero-copy `Shared` texture presentation with Neptune on RX 6900 XT (check 256-byte row alignment and PCIe bandwidth/coherence).
3. Test Linux Wine + `steam-hostpid.so` + EAC bootstrapper (`301` target) + VRChat desktop/VR launch.
