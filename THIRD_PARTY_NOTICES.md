# Third-Party Notices and Upstream Attributions

Original source files in this repository (`src/amdhv-run/`, `prototype/`, build/launch scripts, and documentation) are licensed under the **MIT License** (see [`LICENSE`](LICENSE)).

Building and running the full Linux/Wine/Direct3D-on-Metal runtime combines this repository with the third-party open-source projects below. Upstream sources are cloned into `upstream/` (gitignored) and patched reproducibly via `scripts/*.patch`. **When distributing compiled binaries that link GPL-3.0 or LGPL-2.1 components (such as `amdhv-run` statically linked against `liblkd.a`, `wsd`, `virgl_render_server`, or `libdxmt-native.dylib`), the corresponding upstream license obligations apply.**

---

## 1. `voile-lkd` (`liblkd`, `wsd`, `wsdctl`)

- **Upstream**: [`SpecialOperations/voile-lkd`](https://github.com/SpecialOperations/voile-lkd) (base commit `34ac8da`, tag `v0.1.16-metalfx`)
- **Repository Patch**: `scripts/voile-lkd-x86_64.patch` (licensed under GPL-3.0 to match upstream)
- **License**: **GNU General Public License v3.0 (GPL-3.0)**, incorporating:
  - **HyperLinux** (`Apache-2.0`, Copyright Moritz Angermann / zw3rk pte. ltd.) — lock ordering and selected `lkd/` modules as documented in `upstream/voile-lkd/lkd/NOTICE`.
  - **Linux kernel UAPI headers (v6.12)** (`GPL-2.0 WITH Linux-syscall-note`) — numeric syscall numbers and x86-64 ABI struct layouts.
  - **FEX-Emu** (`MIT`, Copyright FEX-Emu contributors) — x86-64 signal frame and register ABI references (`src/amdhv-run/LkdLoader.cpp` and `GuestSignalAbi.hpp` also derive design conventions from `voile-lkd`'s MIT-licensed `fexdarwin` loader/ABI glue).
- **Distribution Note**: `build/amdhv-run` statically links `build/liblkd.a` (`GPL-3.0`), so distributed `amdhv-run` binaries fall under **GPL-3.0**.

## 2. `Neptune` (`virglrenderer` + `mesa` D3D11/DXGI/D3D12 Guest & Host Transport)

- **Upstream**: [`SpecialOperations/neptune`](https://github.com/SpecialOperations/neptune) (base commit `b4c7d5a`, forked from Turing Software LLC / Mesa / virglrenderer)
- **Repository Patch**: `scripts/neptune-x86_64-opt.patch` (licensed under MIT / GPL-3.0 to match upstream)
- **License**:
  - Repository top-level license: **GNU General Public License v3.0 (GPL-3.0)**
  - `virglrenderer/` and `mesa/` components carry **MIT License** (Copyright Turing Software LLC, Mesa3D, and virglrenderer contributors).

## 3. `DXMT` (`libdxmt-native.dylib` — Direct3D 11 to Metal 3 Translation)

- **Upstream**: [`Zagrios/dxmt`](https://github.com/Zagrios/dxmt) (base commit `d4002d6`, fork of [`3Shain/dxmt`](https://github.com/3Shain/dxmt), Copyright Feifan He for CodeWeavers)
- **Repository Patch**: `scripts/dxmt-x86_64-opt.patch` (licensed under LGPL-2.1-or-later to match upstream)
- **License**: **GNU Lesser General Public License v2.1 or later (LGPL-2.1+)** (older releases up to v0.80 were MIT).
- **Static Build Dependency**: Links against **LLVM 15.0.7** (`Apache-2.0 WITH LLVM-exception`) for DXBC-to-Metal-AIR translation (`airconv`).

## 4. `Voile` / `voile-wine` & Debian 13 (`trixie`) Guest Runtime

- **Upstream**: [`Zagrios/Voile`](https://github.com/Zagrios/Voile) (`v26.3.0-28`) & [`SpecialOperations/Obelisk`](https://github.com/SpecialOperations/Obelisk) (`f773359`, GPL-3.0 — audited as launch reference)
- **Licenses**:
  - **Wine / CrossOver / Proton (`voile-wine`)**: **LGPL-2.1+** (with mixed permissive components).
  - **Debian 13 `amd64` rootfs (glibc, GStreamer, etc.)**: Respective Debian free software licenses (primarily LGPL-2.1+, GPL-2.0+/3.0+, MIT, BSD).
  - **libepoxy (`1.5.10`)**: **MIT License**.

## 5. `AMDHV.kext` (AMD-V / SVM `Hypervisor.framework` Backend for macOS)

- **Role**: External macOS kernel extension (`kern.hv_support=1`, AMD Zen / SVM support) providing Apple's `Hypervisor.framework` (`hv_vm_*` / `hv_vcpu_*`) on x86-64 AMD Hackintosh hosts.
- **Note**: `AMDHV.kext` is **not** included or redistributed in this repository; users install it independently on their macOS host.
