# DarwinHV-Linux

**Hardware-virtualized x86-64 Linux ELF, Wine/Proton, and Direct3D 11-on-Metal runtime for x86-64 macOS.**

DarwinHV-Linux runs unmodified x86-64 Linux ELF binaries—and full Linux Wine/Proton Windows applications including Direct3D 11 games with Linux Easy Anti-Cheat (EOS EAC)—on **x86-64 macOS** (AMD Ryzen with `AMDHV.kext` or Intel with Apple `Hypervisor.framework`) **without a full Linux guest kernel VM and without software binary translation**.

Guest Ring-3 code executes natively on the x86-64 CPU inside a lightweight `Hypervisor.framework` user-mode execution engine (`src/amdhv-run/`), while Linux syscalls trap directly into a macOS host Linux Kernel Daemon (`liblkd`), a native Cocoa/Metal/CoreAudio display & audio server (`wsd`), and a native Direct3D 11-on-Metal translation pipeline (`Neptune` + `DXMT` with VRAM-resident `IOSurface` zero-copy presentation).

---

## Architecture Overview

```text
+-----------------------------------------------------------------------------+
|  Unmodified x86-64 Linux Userland (Ring 3 inside Hypervisor.framework)      |
|  glibc / musl / Linux Wine 11.0 / Windows PE (Unity, D3D11, EOS EAC)        |
|  - Native x86-64 execution (0% JIT overhead, AVX/SSE, hardware FS/GS TLS)   |
|  - Guest Ring-3 vDSO (AT_SYSINFO_EHDR): ~19 ns clock_gettime, 0 VM exits    |
|  - Shared worker pool (up to 16 HVF vCPUs/VM) + direct-on-vCPU short wait   |
+-------------------------------------+---------------------------------------+
                                      |  Linux SYSCALL (0F 05 -> #UD exit)
                                      |  Zero-copy 1:1 GVA == GPA == HVA RAM
                                      v
+-----------------------------------------------------------------------------+
|  macOS Host Runtime: amdhv-run (HVF VMM + liblkd)                           |
|  - Translates Linux syscalls: VFS, mmap/NPT, clone/fork/exec, signals,      |
|    ulock-backed futex & /dev/ntsync, epoll/kqueue, sockets, Linux ptrace    |
|  - Lazy NPT 2 MiB demand-mapping & lazy fork-child VM creation              |
+-----------------------+-----------------------------------+-----------------+
                        | AF_UNIX vtest + SHM ring          | AF_UNIX wsd.sock
                        v                                   v
+---------------------------------------+   +---------------------------------+
|  Neptune Render Server (x86-64 macOS) |   |  wsd (Cocoa + Metal + CoreAudio)|
|  virgl_test_server -> render_server   |   |  - NSWindow + CAMetalLayer      |
|  -> libdxmt-native.dylib (D3D11->AIR) |   |  - MetalFX Spatial upscaling    |
|  -> Metal 3 (VRAM IOSurface export)   +-->|  - CoreAudio / VoiceProcessing  |
+---------------------------------------+   +---------------------------------+
```

### Why This Architecture?

- **No software JIT**: Unlike `FEXCore` on Apple Silicon, x86-64 macOS executes guest x86-64 instructions directly on silicon via AMD-V / SVM (`AMDHV.kext`) or Intel VT-x (`Hypervisor.framework`).
- **Real Linux x86-64 ABI without a heavy VM**: Hardware VMCB isolates Linux `FS_BASE` (glibc TLS), Windows `GS_BASE` (Wine TEB), and 32-bit WoW64 segments from macOS XNU, while `liblkd` provides `/proc`, `memfd_create`, `ntsync`, and cross-process Linux `ptrace`—enabling Linux EOS Easy Anti-Cheat (`301`) without exposing a guest kernel, PCI bus, or DMI VM devices.
- **Native macOS graphics & desktop integration**: Direct3D 11 renders natively via `DXMT` on Metal 3 with VRAM-resident `IOSurface` zero-copy swapchain sharing into `wsd` (Cocoa windowing, MetalFX Spatial upscaling, CoreAudio + mic AEC, clipboard sync).

---

## Verified Workloads & Performance Progression

### 1. Flagship Verified Workload — VRChat (Unity IL2CPP D3D11 + Linux EOS EAC)

Tested on **AMD Ryzen 7 9800X3D (Zen 5, 8C/16T) + AMD Radeon RX 6900 XT (16 GiB) + macOS 26.7.2 (`25G332`, `AMDHV.kext` v0.7.1)**, VRChat Home world (single player, MetalFX Spatial 75%, `1025×768 → 1367×1024`, 3,600-frame matched blocks, EOS EAC `301` verified):

| Milestone | `wsd` Display FPS | Frame Time | Neptune Submits | `submit → shown` | Key Architectural Changes |
| :--- | ---: | ---: | ---: | ---: | :--- |
| Initial vCPU pool (`before-close`) | 31.03 FPS | 32.22 ms | 31.00 FPS | 12.07 ms | `std::mutex`/`cv` pool, no inline syscalls |
| Lock-free pool + inline syscalls (`after-home`) | 62.06 FPS | 16.11 ms | 71.13 FPS | 12.44 ms | `PoolEvent` ulock handoff + initial inline syscalls |
| **Tier A1** (`after-tier-a1`) | **115.83 FPS** | **8.63 ms** | **115.78 FPS** | **7.29 ms** | Ring-3 vDSO, ulock private futex, vCPU state cache, VMA cache, `NPT_MAX_FRAME_LATENCY=2`, immediate `wsd` present |
| **Tier A2** (`after-tier-a2`) | **129.36 FPS** | **7.73 ms** | **128.98 FPS** | 9.28 ms | Direct-on-vCPU bounded futex short-wait, VRAM `IOSurface` swapchain (`MetalFX GPU 0.08 ms`), lazy fork VM creation (0 `0xfae94005` errors) |

### 2. Linux Guest Microbenchmarks (`pool_bench` & `vdso_test`, Idle Host 3-Run Medians)

| Operation | Pre-Swarm | Tier A1 | Tier A2 | Speedup vs Pre-Swarm |
| :--- | ---: | ---: | ---: | ---: |
| `clock_gettime` (Ring-3 vDSO) | 2,749 ns (syscall) | **19 ns** | **19 ns** | **145× (-99.3%)** |
| `futex_miss` (raw syscall) | 6.866 µs | 2.637 µs | **2.692 µs** | **2.55× (-60.8%)** |
| `pool_bench` tight `pingpong` | 8.979 µs/rt | 3.460 µs/rt | **3.369 µs/rt** | **2.67× (-62.5%)** |
| True-sleep 2-thread futex (`sleep_sync_ovh`) | — | 22.120 µs/rt | **14.978 µs/rt** | **-32.3% vs A1** |

### 3. Generic Workloads

- **Arbitrary 64-bit Linux ELFs** (static or dynamic glibc/musl, multithreaded pthreads, futex, signals, `fork`/`exec`, `ptrace`): run directly via `build/amdhv-run`.
- **Generic Windows x86-64 / WoW64 Applications & D3D11 Games**: run via `scripts/run-wine-x86.sh` (verified with freestanding Win64 D3D11 triangle witness at 200 FPS VSync, `cmd.exe`, `wineboot`, and Unity IL2CPP D3D11).

---

## Hardware & Software Requirements

- **OS**: x86-64 macOS (verified on macOS `26.7.2` / SDK `26.5`) with **`kern.hv_support=1`**.
- **CPU**:
  - AMD Ryzen (Zen 5 tested on Ryzen 7 9800X3D) with [`AMDHV.kext`](THIRD_PARTY_NOTICES.md#5-amdhvkext-amd-v--svm-hypervisorframework-backend-for-macos) (`v0.7.1+` with Zen 5 AVX-512 support), **or**
  - Intel x86-64 Mac with Apple's built-in `Hypervisor.framework` (untested, uses standard `hv_vmx_*` APIs).
- **GPU**: Metal 3 capable GPU (verified on discrete AMD Radeon RX 6900 XT, `MTLGPUFamilyMetal3` + `MTLGPUFamilyMac2` + `MTLFXSpatialScaler`).
- **Build Tools**: Apple Command Line Tools (`clang`, `clang++`, `codesign`, `python3`, `git`); optional Docker only for rebuilding static Alpine pthread guest tests (`scripts/build-pthread-guest.sh`).

---

## Repository Layout

| Path | Purpose |
| :--- | :--- |
| `src/amdhv-run/` | Native x86-64 `Hypervisor.framework` Ring-3 execution engine (`AmdhvEngine.cpp`, `VmMem.cpp`, `LkdLoader.cpp`, `Vdso.*`, `LkdShim.c`, guest regression/benchmark tests) |
| `scripts/` | Reproducible build scripts, upstream patches (`voile-lkd-x86_64.patch`, `neptune-x86_64-opt.patch`, `dxmt-x86_64-opt.patch`), generic Wine launcher (`run-wine-x86.sh`), VRChat launcher (`launch-vrchat-x86.sh`), test/benchmark runners |
| `prototype/` | Standalone Phase 1 HVF Linux ELF PoC (`hvf-linux-exec/`) and RX 6900 XT Metal/DXMT/vtest probes (`metal-probe/`) |
| `docs/` | Full technical design, audits, build guides, and architecture bottleneck analysis (`01`–`07`) |
| `upstream/`, `runtime/`, `.tools/`, `build/` | Gitignored local directories for upstream clones, staged Linux/Wine runtimes, local LLVM/Meson toolchain, and build outputs |

---

## Reproducible Build From Source

### 1. Clone and Stage Upstream Repositories

Clone this repository and the pinned upstream base commits into `upstream/`, then apply our reproducible patches:

```bash
git clone https://github.com/Musdkar/DarwinHV-Linux.git
cd DarwinHV-Linux
mkdir -p upstream

git clone https://github.com/SpecialOperations/voile-lkd.git upstream/voile-lkd
git -C upstream/voile-lkd checkout 34ac8da
git -C upstream/voile-lkd apply "$PWD/scripts/voile-lkd-x86_64.patch"

git clone https://github.com/SpecialOperations/neptune.git upstream/neptune
git -C upstream/neptune checkout b4c7d5a

git clone https://github.com/Zagrios/dxmt.git upstream/dxmt
git -C upstream/dxmt checkout d4002d6
```

*(Note: `scripts/build-neptune-dxmt.sh` automatically applies `scripts/neptune-x86_64-opt.patch` and `scripts/dxmt-x86_64-opt.patch` idempotently before building.)*

### 2. Build Host Runtime Components

```bash
# 1. Build liblkd.a, wsd, and wsdctl (and run LKD host unit tests)
scripts/build-lkd-wsd.sh --test

# 2. Build and ad-hoc sign build/amdhv-run (with com.apple.security.hypervisor entitlement)
make -C src/amdhv-run

# 3. Build native x86-64 Neptune render server + libdxmt-native.dylib into build/graphics/
scripts/build-neptune-dxmt.sh --smoke
```

### 3. Run Guest Regression & Benchmark Suites

```bash
# Full guest suite (1 and 16 workers; requires 2 free HVF VM slots, or pass --single-vm)
scripts/test-vcpu-pool.sh

# Syscall, vDSO, and futex latency benchmarks
scripts/bench-vcpu-pool.sh
AMDHV_INLINE_SYSCALLS=0 scripts/bench-vcpu-pool.sh
```

---

## Quick Start

### Run a Generic x86-64 Linux ELF Binary

```bash
# Phase 1 standalone PoC
make -C prototype/hvf-linux-exec run

# Run any Linux ELF inside a Debian/rootfs directory via amdhv-run
build/amdhv-run --root /path/to/linux-rootfs --root-ro -- /bin/sh -c 'uname -a && date'
```

### Run Any Windows x86-64 Application or D3D11 App (Linux Wine + DXMT + `wsd`)

With the x86-64 Linux rootfs & `voile-wine` runtime staged under `runtime/voile-v26.3.0-28/` (and optional overlays under `runtime/overlays/`):

```bash
scripts/run-wine-x86.sh --metalfx --render-percent 75 \
  --bind "/opt/app=/path/to/windows/app" \
  --cwd "/opt/app" \
  --log-dir build/wine-logs \
  -- /opt/app/App.exe
```

### Run VRChat Desktop Mode (EOS EAC)

```bash
scripts/launch-vrchat-x86.sh "$PWD/runtime/VRChat" \
  --metalfx --render-percent 75 --log-dir build/vrchat-logs

# Measure matched display & Neptune submission FPS from logs
scripts/report-vrchat-fps.py --blocks 30 build/vrchat-logs
```

> **Privacy Reminder**: Unity writes `output_log_*.txt` inside the Wine prefix (`AppData/LocalLow/VRChat/VRChat/`). Always redact account, instance, and room identifiers before sharing logs.

---

## Environment Tuning Knobs

| Variable | Default | Effect |
| :--- | :--- | :--- |
| `AMDHV_VCPUS` | `16` (`1..16`) | Per-VM HVF worker count (started on demand) |
| `AMDHV_VDSO` | `1` (`0` disables) | Guest Ring-3 `AT_SYSINFO_EHDR` vDSO (`clock_gettime`/`gettimeofday`/`time`/`getcpu`) |
| `AMDHV_INLINE_SYSCALLS` | `1` (`0` disables) | Execute non-blocking syscalls directly on the vCPU worker |
| `AMDHV_SHORT_WAIT_US` | `250` (`0` disables) | Bounded direct-on-vCPU private-futex short-wait budget (µs) |
| `AMDHV_PROFILE` | `0` (`1` enables) | Log per-process syscall count histograms (no args/memory recorded) |
| `DXMT_SHARED_IOSURFACE` | `1` in `run-wine-x86.sh` | VRAM-resident `IOSurface` swapchain (`0` falls back to POSIX SHM) |
| `NPT_MAX_FRAME_LATENCY` | `2` in `run-wine-x86.sh` | Swapchain frame runahead cap (`1` for lowest latency, `2` for throughput) |

---

## Documentation Index

- [`docs/01-hvf-user-elf-design.md`](docs/01-hvf-user-elf-design.md) — HVF Ring-3 execution model, `SYSCALL` trapping, 47-bit 1:1 shared memory, and vCPU worker pool design
- [`docs/02-voile-lkd-x86-audit.md`](docs/02-voile-lkd-x86-audit.md) — Porting audit of `voile-lkd` (`liblkd` + `wsd`) to x86-64 macOS
- [`docs/03-rx6900xt-metal-neptune-audit.md`](docs/03-rx6900xt-metal-neptune-audit.md) — RX 6900 XT Metal 3 / MetalFX / IOSurface hardware capability probe and graphics stack audit
- [`docs/04-phase2-lkd-wsd-build.md`](docs/04-phase2-lkd-wsd-build.md) — Native x86-64 `liblkd.a` + `wsd` build & host unit test report
- [`docs/05-phase2-neptune-dxmt-build.md`](docs/05-phase2-neptune-dxmt-build.md) — Native x86-64 Neptune + `libdxmt-native.dylib` build & live D3D11 verification
- [`docs/06-vrchat-launch-blueprint.md`](docs/06-vrchat-launch-blueprint.md) — VRChat + EOS EAC launch blueprint, overlays, and troubleshooting matrix
- [`docs/07-architecture-bottleneck-analysis.md`](docs/07-architecture-bottleneck-analysis.md) — Quantitative bottleneck analysis, CrossOver/VM/DBI architectural comparison, and Tier A1/A2/Phase 3 roadmap

---

## Known Limitations & Roadmap

- **64-bit Linux ELF only**: Guest Linux userland must be `x86_64` ELF64 (Wine's new WoW64 supports 32-bit Windows PE apps inside 64-bit Wine, but 32-bit Linux ELF binaries such as Linux `steamcmd` are not supported).
- **VM slot budget**: Each concurrent Linux process creates its own `Hypervisor.framework` VM (`AMDHV` has finite system-wide VM slots; lazy fork-child creation mitigates helper spikes).
- **Next architectural steps** (see `docs/07-architecture-bottleneck-analysis.md`):
  1. Periodic frame-pacing stability & `submit → shown` tail-latency hardening.
  2. Optional `AMDHV.kext` lazy host FPU/XSAVE reload to halve the ~2.34 µs hardware VM-exit floor.
  3. On-demand hypercall direct-thunk to `libdxmt-native.dylib` for extreme draw-call scenes.

---

## License & Credits

Original code in this repository is licensed under the **MIT License** ([`LICENSE`](LICENSE)). Upstream patches (`scripts/*.patch`) and linked binaries are subject to their respective upstream licenses (**GPL-3.0** for `voile-lkd` / `liblkd` / `wsd` / `Neptune`, **LGPL-2.1+** for `DXMT` and `Wine`, **Apache-2.0** for `HyperLinux` and `LLVM`). See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) for complete attributions and distribution obligations.
