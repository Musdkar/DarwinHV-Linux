# Phase 2 Build & Verification Report: `liblkd.a` + `wsd` (`x86_64` macOS)

**Host**: macOS `26.7.2` (Build `25G332`, CLT SDK `26.5`, Apple clang `21.0.0`), `x86_64`, AMD Ryzen 7 9800X3D (Zen 5), AMD Radeon RX 6900 XT  
**Upstream Base**: `upstream/voile-lkd` (`SpecialOperations/voile-lkd` `34ac8da` / `v0.1.16-metalfx`)  
**Reproducible Build & Patch**: [`scripts/build-lkd-wsd.sh`](../scripts/build-lkd-wsd.sh), [`scripts/voile-lkd-x86_64.patch`](../scripts/voile-lkd-x86_64.patch)

---

## 1. Built Native `x86_64` Artifacts

| Artifact | Path | Size | Notes |
| :--- | :--- | ---: | :--- |
| LKD Static Library | `build/liblkd.a` | 969 KiB | All 83 `lkd/src/**/*.c` compiled with `-arch x86_64 -O2`, **0 warnings**. Link with `-Wl,-force_load,build/liblkd.a`. |
| Host CPU Clock Helper | `build/obj/lkd/fexdarwin_DarwinCpuClock.c.o` | — | `fexdarwin_cpu_max_khz()` via `sysctlbyname("hw.cpufrequency_max")` (`4,700,000 kHz` on 9800X3D). |
| Window Server | `build/wsd` | 253 KiB | Native `x86_64` Cocoa/Metal/MetalFX/CoreAudio binary, ad-hoc signed, **0 warnings**. |
| Input Test CLI | `build/wsdctl` | 27 KiB | Native `x86_64` Mach-O binary, ad-hoc signed, **0 warnings**. |

---

## 2. Summary of `x86_64` macOS & `AMDHV` Changes (`scripts/voile-lkd-x86_64.patch`)

1. **Fault-safe guest memory copies & atomic CAS (`lkd/src/core/usermem.c`)**:
   - Added `#elif defined(__x86_64__)` leaf SysV assembly for `_lkd_uc_copy` (`rep movsq` + `rep movsb`, never touches `%rsp`) and `_lkd_uc_cas32` (`lock cmpxchgl`).
   - Implemented Darwin x86_64 `ucontext_t` recovery in `lkd_fault_try_recover()`: checks `uc_mcontext->__ss.__rip` in `[lkd_uc_copy_begin, lkd_uc_copy_end)`, handles `#PF` (`__es.__trapno == 14`, write bit `__es.__err & 2`, faulting VA `__es.__faultvaddr`), and unwinds via `rip = *(uint64_t *)rsp; rsp += 8; rax = -1`.
2. **Hypervisor / `AMDHV` NPT Shadow Callbacks & VMA Helpers (`lkd/include/lkd/lkd.h`, `lkd/src/core/stubs_mm.c`, `lkd/src/mm/{mm.c,mm_priv.h,remap.c,sys.c}`)**:
   - Added public `lkd_mm_shadow_ops` (`on_map`, `on_protect`, `on_unmap`) registered via `lkd_mm_set_shadow_ops()`.
   - Serialized under `mm->lock` (never holding `vlock` or `watch_lock`), suppressed during `lkd_mm_fork_child()` before `ops->fork_child()` creates the child's VM.
   - `on_unmap(gva, len)` fires **before** `mm_host_reset()` for every actually-removed/overwritten/discarded VMA (including `munmap`, `MAP_FIXED` overwrite, `brk` shrink, `mremap` move/shrink, `MADV_DONTNEED`, `MREMAP_DONTUNMAP`, `shmdt`, `exec`, `mm_destroy`).
   - `on_map(gva, hva, len, prot)` and `on_protect(gva, len, prot)` fire **after** `mm_host_refresh()`.
   - Added public `lkd_mm_query_vma(t, gva, &start, &end, &prot)` (for lazy `VMX_REASON_EPT_VIOLATION` faults) and `lkd_mm_for_each_vma(t, cb, ctx)` (for `ops->fork_child()` VMA replay into the child's fresh `hv_vm_create()`).
3. **AMD Zen 5 CPUID & Host Clock (`lkd/src/procfs/{procfs_priv.h,global.c,sysfs.c}`, `fexdarwin/src/DarwinCpuClock.c`)**:
   - Added `pf_cpuid_cache()` falling back from Intel CPUID leaf `0x4` to AMD TOPOEXT leaf `0x8000001D` so `/proc/cpuinfo` `cache size` and `/sys/devices/system/cpu/cpuN/cache/index*` populate on Ryzen 7 9800X3D.
   - Added `bogomips` fallback from `max_khz / 500.0` when Intel leaf `0x15` is absent.
   - Ported `DarwinCpuClock.c` to `sysctlbyname("hw.cpufrequency_max")` (with `hw.cpufrequency` and `machdep.tsc.frequency` fallbacks) on `__x86_64__`.
4. **macOS 26 SDK & `x86_64` Build Portability (`wsd/wsd.m`, `wsd/build.sh`, `lkd/CMakeLists.txt`, `lkd/tests/test_mm_watch.c`)**:
   - Guarded macOS 27 `desc.requiresPrevColorTexture = YES` at `wsd/wsd.m:1927` using `#if defined(__MAC_27_0)` / `respondsToSelector:` so Apple CLT SDK 26.5 builds cleanly.
   - Updated `wsd/build.sh` to `-arch $(uname -m)` and `lkd/CMakeLists.txt` to accept `x86_64`.
   - Ported `lkd/tests/test_mm_watch.c` fault handler to `__x86_64__` (`__es.__trapno`/`__err`/`__faultvaddr`).

---

## 3. LKD Host Unit Test Results (47 Total Test Suites)

Executed with `MallocNanoZone=0` on live `x86_64` macOS `26.7.2` (Ryzen 7 9800X3D):

- **36 / 47 test binaries PASS completely** (0 failures), including EVERY core, ptrace, signal, futex, ntsync, task, socket, and new x86_64/AMD test:
  - **Core**: `test_core_contract`, `test_core_dispatch`, **`test_core_usermem`** (x86_64 asm copy, CAS32, SIGSEGV/SIGBUS recovery), `test_core_xlate`
  - **New x86_64/AMD**: **`test_x86_shadow_amd`** (60/60 assertions — `lkd_mm_shadow_ops` across `mmap`/`mprotect`/`MADV_DONTNEED`/`mremap` grow & move/`munmap`, `lkd_mm_query_vma`, `lkd_mm_for_each_vma`, AMD `0x8000001D` cache & `hw.cpufrequency_max` in `/proc/cpuinfo` & `/sys`)
  - **Ptrace (EAC contract)**: **`test_ptrace_eac`**, `test_ptrace_life`, `test_ptrace_requests`, `test_ptrace_transport`
  - **Signals / Sync**: `test_sig_basic`, `test_sig_famsvc`, **`test_sig_futex`**, `test_sig_more`, **`test_sig_ntsync`**, `test_sig_sem`
  - **Tasks / Fork / Exec**: `test_task_bigwin`, `test_task_exec`, `test_task_ids`, `test_task_proc`, `test_task_time`
  - **MM / Net / FS / Procfs**: `test_mm_fork`, `test_mm_remote`, `test_mm_vma`, `test_mm_window`, `test_net_epoll`, `test_net_events`, `test_net_ifaces`, `test_net_inet`, `test_net_scm`, `test_net_unix`, `test_fs_fd`, `test_fs_io`, `test_fs_pipe`, `test_fs_vfs`, `test_procfs_global`, `test_procfs_other`
- **11 / 47 upstream arm64-specific test expectations (0 `liblkd` regressions)**:
  - **9 tests hardcode 16 KiB arm64 host-page limitations** (expecting `-EINVAL`/`-ENOMEM`/sub-page union access/16 KiB watch stride where 4 KiB x86_64 pages behave like native Linux x86_64!): `test_fs_memfd` (12/13 pass; `phased_shared_mapping`), `test_mm_file`, `test_mm_guard`, `test_mm_map` (`mprotect_semantics` expects 16 KiB host union to allow reading a `PROT_NONE` sub-page), `test_mm_misc` (13/14 pass; `mincore_semantics` expects touching page 0 to fault pages 1–3), `test_mm_shm` (expects 4 KiB-aligned `shmat` to return `EINVAL`), `test_mm_shpart`, `test_mm_watch` (9/11 pass; expects `0x4000` invalidation length), `test_net_host` (expects `& 0x3fff == 0x1000`).
  - **1 test hardcodes a 20-CPU Mac Studio mask**: `test_procfs_self` (16/17 pass; `Cpus_allowed` `"0005"` for 16 logical CPUs vs hardcoded `"00005"`).
  - **1 test skips without Debian sysroot**: `test_fs_glibc` (`sysroot absent, skipping`).

---

## 4. Live `build/wsd` + `build/wsdctl` Smoke Test (`AMD RX 6900 XT`)

Started `build/wsd --dir /tmp/wsd-smoke-... --metalfx-spatial --metalfx-framegen`, performed a full binary `WSD_HELLO` + `WSD_PING` socket handshake and `build/wsdctl` invocation, then terminated cleanly with `SIGTERM`:

```text
WSD_EV_HELLO: proto=1 caps=0x3922 display=2560x1440 ...
WSD_EV_PONG: seq=0x12345678 ts=3148976407660
Socket handshake PASS
wsdctl PASS
wsd: MetalFX Spatial enabled for upscaled presentation
wsd: MetalFX FrameGen unsupported on this OS/GPU
wsd: listening on /tmp/wsd-smoke-.../wsd.sock (device AMD Radeon HD GFX10 Family Unknown Prototype, max 200 Hz)
wsd: render percent: requested none, applied 100; the screen's scale 1.000 reaches the clients as 1.000 (desktop 2560x1440 px)
wsd: client pid ... uid 501 accepted
wsd: client ... hello version 1
wsd: signal 15, restoring input state and exiting
```
