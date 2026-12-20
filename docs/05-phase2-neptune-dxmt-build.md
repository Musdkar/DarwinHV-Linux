# 05 — Phase 2 Build & Live RX 6900 XT Verification: Native `x86_64` Neptune + `libdxmt-native.dylib`

**Date**: 2026-12-20  
**Host**: macOS `26.7.2` (Build `25G332`), `x86_64`, AMD Ryzen 7 9800X3D, AMD Radeon RX 6900 XT (`amdgpu_gfx1030`), Apple CLT `clang 21.0.0` (no Homebrew, no Xcode installed)  
**Reproducible Build Script**: [`scripts/build-neptune-dxmt.sh`](../scripts/build-neptune-dxmt.sh)  
**Smoke Harnesses**: [`prototype/metal-probe/dxmt_smoke.cpp`](../prototype/metal-probe/dxmt_smoke.cpp), [`prototype/metal-probe/vtest_smoke.c`](../prototype/metal-probe/vtest_smoke.c)

---

## 1. Summary of Built & Staged `x86_64` Mach-O Binaries

All host graphics binaries built cleanly for native `x86_64` macOS, relinked with `@rpath`, ad-hoc signed, and staged under `build/graphics/`:

| Artifact | Path | Arch & Size | Upstream Commit | Dynamic Dependencies (`otool -L`) |
|---|---|---|---|---|
| **Neptune vtest front server** | `build/graphics/bin/virgl_test_server` | `x86_64`, 123 KB | `SpecialOperations/neptune` @ `b4c7d5a` | `@rpath/libvirglrenderer.1.dylib`, `libSystem.B.dylib` |
| **Neptune per-context render worker** | `build/graphics/libexec/virgl_render_server` | `x86_64`, 1.64 MB | `SpecialOperations/neptune` @ `b4c7d5a` | `libSystem.B.dylib` only |
| **virglrenderer library** | `build/graphics/lib/libvirglrenderer.1.dylib` | `x86_64`, 2.10 MB | `SpecialOperations/neptune` @ `b4c7d5a` | `@rpath/libepoxy.0.dylib`, `Metal.framework`, `libobjc`, `libSystem` |
| **libepoxy** | `build/graphics/lib/libepoxy.0.dylib` | `x86_64`, 1.07 MB | `libepoxy 1.5.10` | `libSystem.B.dylib` only |
| **DXMT native D3D11→Metal backend** | `build/graphics/lib/libdxmt-native.dylib` | `x86_64`, 29 MB | `Zagrios/dxmt` @ `d4002d6` (exact match to Voile `v26.3.0-28`) | **System-only** (`Metal`, `MetalFX`, `CoreFoundation`, `Foundation`, `CoreGraphics`, `ColorSync`, `AppKit`, `libsqlite3`, `libc++`, `libobjc`, `libSystem`; LLVM 15.0.7 statically linked!) |

Exported symbols verified via `nm -gU build/graphics/lib/libdxmt-native.dylib`:
- DXGI: `_CreateDXGIFactory`, `_CreateDXGIFactory1`, `_CreateDXGIFactory2`, `_DXGIGetDebugInterface1`
- D3D11 / D3D10: `_D3D11CreateDevice`, `_D3D11CoreCreateDevice`, `_D3D11CreateDeviceAndSwapChain`, `_D3D11On12CreateDevice`, `_D3D10CoreCreateDevice`, `_D3D10CoreRegisterLayers`
- Neptune Embedder API: `_dxmt_event_create`, `_dxmt_event_signal`, `_dxmt_event_clear`, `_dxmt_event_close`, `_dxmt_event_dup_fd`, `_dxmt_event_wait`

---

## 2. Self-Contained Toolchain & Solving the Offline `metal` Compiler Gap

No system packages, Homebrew, or Xcode were modified or required:

1. **Python Build Tools (`.tools/venv`)**: Created an isolated venv using `python3` containing `meson 1.12.1`, `ninja 1.13.2`, `cmake 4.5.1`, `mako 1.4.3`, `pyyaml 6.0.5`, `packaging 26.4`.
2. **`pkg-config` Shim (`.tools/bin/pkg-config`)**: Lightweight Python `.pc` resolver so Meson finds our locally built `libepoxy 1.5.10` without installing Homebrew `pkgconf`.
3. **Static `x86_64` LLVM 15.0.7 (`.tools/llvm15`)**: Compiled from official `llvm-project-15.0.7.src.tar.xz` with `-DLLVM_TARGETS_TO_BUILD="" -DLLVM_BUILD_TOOLS=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_ZLIB=OFF` (no external `zstd` dependency needed; links statically into `libdxmt-native.dylib` so the final dylib has zero third-party runtime dependencies).
4. **Offline `xcrun -sdk macosx metal` / `metallib` Solution (`.tools/bin/xcrun`)**:
   - **Diagnosis**: Apple Command Line Tools does not include the offline `metal` / `metallib` binaries (`xcrun: error: unable to find utility "metal"`). DXMT compiles 4 helper shaders at build time into C byte arrays (`dxmt_command.metal` → `MTLB`, and `air_msad.metal`, `air_samplepos.metal`, `air_tessellation.metal` → `air64-apple-macos14.0` Darwin bitcode `0x0B17C0DE`).
   - **Verified Zero-Xcode Solution**: All 4 `.metal` source files in `Zagrios/dxmt` (`d4002d6`) are **byte-for-byte SHA-256 identical** to `3Shain/dxmt` `v0.81`:
     - `src/dxmt/dxmt_command.metal`: `35996ebbf77df3d8` (21,282 B) → extracted `MTLB` (`164,974 B`) from `3Shain/dxmt v0.81` `d3d11.dll`
     - `src/airconv/shaders/air_msad.metal`: `bb1f622f63026a01` (1,445 B) → extracted `_air_msad` (`5,152 B`, `0x0B17C0DE` + inner `BC\xc0\xde`) from `v0.81` `winemetal.so`
     - `src/airconv/shaders/air_samplepos.metal`: `f17da691bffe9d2a` (1,259 B) → extracted `_air_samplepos` (`3,488 B`) from `v0.81` `winemetal.so`
     - `src/airconv/shaders/air_tessellation.metal`: `aa7b3e264bf91cd8` (28,303 B) → extracted `_air_tessellation` (`59,600 B`) from `v0.81` `winemetal.so`
   - `.tools/bin/xcrun` automatically delegates to `/usr/bin/xcrun` if Xcode's `MetalToolchain` is ever installed; otherwise it verifies the exact SHA-256 of each `.metal` input before emitting the verified CPU-architecture-independent `air64` / `MTLB` artifact (zero edits to `upstream/dxmt`).

---

## 3. Live Verification Results on AMD Radeon RX 6900 XT

### 3.1 Direct `libdxmt-native.dylib` D3D11 + Fence + `'DMTX'` SHM Round-Trip (`dxmt_smoke`)

Executed `./prototype/metal-probe/dxmt_smoke build/graphics/lib/libdxmt-native.dylib` live on RX 6900 XT:

```text
=== Direct x86_64 libdxmt-native.dylib Smoke Test ===
Loading: <repo>/build/graphics/lib/libdxmt-native.dylib
Symbols resolved: CreateDXGIFactory1, D3D11CreateDevice, dxmt_event_* OK
DXGI Adapter [0]: AMD Radeon HD GFX10 Family Unknown Prototype
  VendorId=0x106b DeviceId=0x0000 DedicatedVRAM=17163091968 bytes (15.98 GiB)
info:  Maximum supported feature level: D3D_FEATURE_LEVEL_11_0
info:  Using feature level D3D_FEATURE_LEVEL_11_0
warn:  Experimental non-Apple GPU support
D3D11CreateDevice: OK (feature_level=0xb000)
dxmt_event_create + dxmt_event_dup_fd: evt=0x6000031602d0 pipe_fd=16
ID3D11Fence::SetEventOnCompletion + dxmt_event_wait: status=0 (0=SIGNALED)
Exported DMTX POD: magic=0x58544d44 ('DMTX') ver=2 fd=12 256x256 fmt=87 stride=1024 size=262144 offset=0
SHM pixel readback: OK (EXACT MATCH!) (px[0,0]=BGRA AA 66 22 FF, px[128,128]=BGRA AA 66 22 FF)
```

This proves end-to-end on the discrete RX 6900 XT:
- `dxmt_command.metallib` loads and compiles all internal compute/marshal pipelines on `amdgpu_gfx1030`.
- Full `15.98 GiB` VRAM is exposed via DXGI, `D3D_FEATURE_LEVEL_11_0` device creation succeeds.
- `ID3D11Fence::SetEventOnCompletion` + `dxmt_event_wait` / `dxmt_event_dup_fd` (kqueue/pipe cross-process sync) works cleanly.
- `D3D11_RESOURCE_MISC_SHARED` → `ClearRenderTargetView` → `IDXGIResource::GetSharedHandle` exports a valid 72-byte `'DMTX'` v2 POSIX-SHM handle with coherent exact pixel readback (`BGRA AA 66 22 FF`).

### 3.2 Live Neptune `virgl_test_server` + `virgl_render_server` (`NPT_BACKEND=dxmt`) Smoke Test (`vtest_smoke`)

**Important CLI flag discovered live**: On macOS (where EGL/GL winsys is absent), `virgl_test_server` **must** be started with **`--no-virgl`** (otherwise `vrend` aborts with `EGL is not supported on this platform`).

Tested both our freshly built `SpecialOperations/neptune` (`b4c7d5a`) and the prebuilt `Zagrios/Voile` `v26.3.0-28` (`852de356`) `x86_64` render servers side by side with our `x86_64` `libdxmt-native.dylib` — **BOTH PASSED identically**:

```text
=== Test 1: Our x86_64 SpecialOperations/neptune (b4c7d5a) + x86_64 libdxmt-native.dylib ===
Connecting to /tmp/npt-smoke-18190.sock ...
Connected OK
vtest protocol version: 4
VCMD_PARAM_MAX_TIMELINE_COUNT: valid=1 val=64
VCMD_GET_CAPSET(NEPTUNE): valid=1 wire_format_version=0x00000001 caps_flags=0x000000b6
VCMD_CONTEXT_INIT(NEPTUNE) sent OK
VCMD_RESOURCE_CREATE_BLOB: res_id=1 shm_fd=5
SHM blob mmap + write/unmap: OK!
Neptune vtest handshake + worker spawn + SHM blob PASS!
--- Server Log ---
virgl_render_server[18195] <Debug>: npt: loaded D3D11 library: .../build/graphics/lib/libdxmt-native.dylib
virgl_render_server[18195] <Debug>: npt: loaded DXGI library: .../build/graphics/lib/libdxmt-native.dylib
virgl_render_server[18195] <Debug>: npt: Neptune renderer initialized
virgl_render_server[18195] <Debug>: npt: created Neptune context 1 (neptune)
```

Baseline comparison (`build/graphics` vs `runtime/voile-v26.3.0-28/linux/graphics/x86_64`):
- Both advertise identical `vtest protocol v4`, `wire_format_version = 0x00000001`, `caps_flags = 0x000000b6` (and match `overlays/neptune-windows/{d3d11,dxgi}.dll`).
- Use **`build/graphics/`** (`SpecialOperations/neptune` `b4c7d5a`) as default because it includes Obelisk FX's VRChat D3D11 upload batching, SSE4.1 index bounds scan, and draw-bounds caching.

---

## 4. Critical `x86_64` ABI Discovery & Phase 3 Live End-to-End Wine D3D11 Verification

### 4.1 `NPT_STDMETHODCALLTYPE` Calling Convention Fix (`ms_abi` vs `sysv_abi`)

During the first end-to-end Wine `dxgi.dll` → `virgl_render_server` → `libdxmt-native.dylib` test, `virgl_render_server` faulted inside `dxmt::MTLDXGIFactory::QueryInterface` with `SIGBUS`:
- **Root cause**: `upstream/neptune/virglrenderer/src/neptune/neptune-protocol/npt_protocol_directx_types.h:14-15` defines `#define NPT_STDMETHODCALLTYPE __attribute__((ms_abi))` on `__APPLE__ && __x86_64__` (because Apple Silicon Macs run Rosetta `d3dmetal-native` on the `x86_64` slice and SysV `dxmt-native` on the `arm64` slice). Native `x86_64` `libdxmt-native.dylib` uses Darwin **SysV ABI** (`RDI`, `RSI`, `RDX`, `RCX`), causing a register mismatch against an `ms_abi` caller (`RCX`, `RDX`, `R8`, `R9`).
- **Clean 1-flag fix** (now baked into [`scripts/build-neptune-dxmt.sh`](../scripts/build-neptune-dxmt.sh)): Configure `virglrenderer` with **`-Dc_args="-DNPT_STDMETHODCALLTYPE="`** (honoring `#ifndef NPT_STDMETHODCALLTYPE` at line 11, zero upstream source edits!).

### 4.2 Live End-to-End Windows `x86_64` D3D11 Triangle + MetalFX Spatial 75% Run (`200.0 FPS` VSync!)

Built a freestanding 64-bit Windows PE32+ Direct3D 11 triangle witness ([`prototype/metal-probe/d3d11_triangle_win64.c`](../prototype/metal-probe/d3d11_triangle_win64.c) + [`prototype/metal-probe/mkpe64.py`](../prototype/metal-probe/mkpe64.py), embedding real SM 5.0 DXBC shaders `vs_pass` + `ps_color` from `voile-lkd`) and executed it live through [`scripts/run-wine-x86.sh`](../scripts/run-wine-x86.sh):

```sh
./scripts/run-wine-x86.sh --metalfx --render-percent 75 \
  --bind "/opt/tests=$PWD/prototype/metal-probe:ro" \
  -- /opt/tests/d3d11_triangle.exe
```

Live output across the complete stack (`d3d11_triangle.exe` → `voile-wine` → `AMDHV` + `liblkd` → Neptune `d3d11.dll`/`dxgi.dll` + `nptunix` → `virgl_test_server` → `virgl_render_server` → `libdxmt-native.dylib` (`airconv` LLVM 15 DXBC→Metal AIR 3.1) → **AMD Radeon RX 6900 XT** → `'DMTX'` v2 zero-copy SHM → `wsd` Cocoa/MetalFX):

```text
HWND created OK: 0x0000000000010052
neptune: nptunix unixlib loaded (handle=0x7dfff6617cf0)
neptune: vtest protocol: 4, wire format: 0x00000001 caps: 0x000000b6
neptune: ring WC-atomic support -> yes (native x86)
DXGI Adapter[0]: AMD Radeon HD GFX10 Family Unknown Prototype | VRAM=16368 MiB
D3D11CreateDeviceAndSwapChain OK! FeatureLevel=0x000000000000b000
DXBC shaders (vs_pass + ps_color) + InputLayout + VertexBuffer created OK!
neptune unixlib wsi (wsd): initialized for wsd window 1 (3 images, 640x480, swapchain 1)
neptune unixlib wsi (wsd): 120 presents (117 shown events), last 60: interval avg 5.000 ms, fence wait avg 0.016 ms, pacing wait avg 4.926 ms
D3D11_TRIANGLE_PASS frames=120 elapsed_ms=772

wsd: MetalFX Spatial enabled for upscaled presentation
wsd: client 20317: buffer 2147483664..2147483666 640x480 stride 2560 fmt 1 mapped 1228800 bytes (no copy)
wsd: window 1: MetalFX Spatial configured 640x480 -> 843x595 (fmt 80, direct input)
wsd: window 1: MetalFX Spatial showed frame 1 (640x480 -> 843x595)
wsd: window 1: MetalFX Spatial 120 frames (640x480 -> 843x595, direct), GPU avg 0.07 ms
```

### 4.3 One-Command VRChat Desktop Launcher

Created [`scripts/launch-vrchat-x86.sh`](../scripts/launch-vrchat-x86.sh) implementing `docs/06-vrchat-launch-blueprint.md` (Path A1):

```sh
./scripts/launch-vrchat-x86.sh /path/to/VRChat [--metalfx --render-percent 75] [--voice-processing] [--fps 144]
```

