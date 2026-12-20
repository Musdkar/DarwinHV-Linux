# VRChat + Steam + Proton/EOS EAC Launch Blueprint (x86_64 macOS)

> **Status**: Phase 3 read-only architecture & launch blueprint (derived from `SpecialOperations/Obelisk` at `upstream/obelisk/`, `SpecialOperations/voile-lkd` `v0.1.16-metalfx` at `upstream/voile-lkd/`, local `runtime/voile-v26.3.0-28`, `runtime/overlays/`, and verified native x86_64 binaries `build/amdhv-run`, `build/wsd`, `build/wsdctl`, and `build/graphics/*`).
> **Target Host**: macOS 26.7.2 (`25G332`), x86_64, AMD Ryzen 7 9800X3D (Zen 5 + `AMDHV.kext`), AMD Radeon RX 6900 XT (Metal 3 + MetalFX Spatial).

---

## 1. Executive Summary & Architecture Topology

On Apple Silicon, Obelisk FX runs VRChat (Steam AppID `438100`) with official **Linux Easy Anti-Cheat** using `voile-lkd` (`fexdarwin-run` + `liblkd` + `voile-wine` + `wsd` + Neptune/DXMT) without a full Linux VM. On our x86_64 AMD Hackintosh, **`build/amdhv-run`** replaces `fexdarwin-run` (executing x86-64 Linux ELF code natively in Ring 3 inside AMD-V/SVM via `Hypervisor.framework` + `AMDHV.kext` rather than translating via FEX), while the entire rest of the Obelisk FX stack runs natively on x86_64 macOS:

```text
┌────────────────────────────────────────────────────────────────────────────┐
│ x86_64 macOS 26.7.2 Host (Ryzen 7 9800X3D + AMDHV.kext + RX 6900 XT)       │
│                                                                            │
│  [1] build/wsd (--dir /tmp/vrc-s-$$ [--render-percent 50]                  │
│                 [--metalfx-spatial] [--voice-processing])                  │
│      ├─ UNIX socket: /tmp/vrc-s-$$/wsd.sock  (bound at /run/obelisk/)      │
│      ├─ Cocoa NSWindow + CAMetalLayer + MetalFX Spatial (RX 6900 XT)       │
│      ├─ CoreAudio render + capture (VoiceProcessingIO mic AEC optional)    │
│      └─ Native macOS clipboard sync + keyboard/mouse input                 │
│                                                                            │
│  [2] build/graphics/bin/virgl_test_server --no-virgl --no-fork             │
│         --multi-clients --socket-path /tmp/vrc-s-$$/vtest.sock             │
│      └─ spawns build/graphics/libexec/virgl_render_server                  │
│         └─ dlopens build/graphics/lib/libdxmt-native.dylib (D3D11 -> Metal)│
│                                                                            │
│  [3] (Optional) obelisk-input --dir /tmp/vrc-s-$$   [Gamepads ONLY]        │
│      └─ UNIX socket: /tmp/vrc-s-$$/input.sock                              │
│                                                                            │
│  [4] build/amdhv-run (AMDHV + build/liblkd.a, x86-64 Linux syscall host)   │
│      ├─ PID 1: /bin/sh wrapper (ensures Wine + EAC get PID >= 2!)          │
│      ├─ /opt/wine/bin/wineserver -p0                                       │
│      ├─ /opt/wine/bin/wine [C:\windows\system32\steam.exe]                 │
│      │     /opt/game/start_protected_game.exe --no-vr                      │
│      │     ├─ Reads EasyAntiCheat/Settings.json -> downloads linux64 ELF   │
│      │     │  from Epic CDN -> memfd_create + dlopen -> fork + ptrace INT3 │
│      │     └─ Launches VRChat.exe (Unity IL2CPP, D3D11)                    │
│      │         ├─ d3d11.dll / dxgi.dll -> nptunix.dll -> /run/obelisk/vtest│
│      │         ├─ wineobelisk.drv / wineobeliskaudio.drv -> wsd.sock       │
│      │         ├─ winegstreamer / winedmo + gst-rtsp-root -> video players │
│      │         └─ (Path B) steamclient64 -> lsteamclient -> steamclient.so │
│      └─ /opt/wine/bin/wineserver -w  (flushes registry before exit)        │
└────────────────────────────────────────────────────────────────────────────┘
```

### Critical Findings from Auditing Obelisk FX & `voile-lkd`

1. **VRChat uses Epic Online Services (EOS) EAC — NOT legacy `PROTON_EAC_RUNTIME` (`1826330`)**:
   - Audited in `upstream/obelisk/crates/game-runtime/profiles.json:55-61`, `upstream/obelisk/crates/game-runtime/src/easy_anti_cheat.rs`, and `upstream/voile-lkd/docs/journal/eac-probes-digest.md:26-51`.
   - `start_protected_game.exe` (EOS EAC bootstrapper) detects Wine/Linux (`System name: 'linux64'`), downloads its signed x86-64 Linux ELF module directly from `https://modules-cdn.eac-prod.on.epicgames.com/modules/<ProductId>/<DeploymentId>/linux64`, decodes it into `memfd_create(MFD_ALLOW_SEALING)`, resolves glibc via `/proc/<pid>/maps`, `dlopen`s `/proc/self/fd/N`, forks a self-traced child (`PTRACE_TRACEME` + `tgkill(SIGSTOP)`), writes the second ~7.76 MB ELF into an inherited `memfd`, execs `wine-preloader`, injects `INT3` (`0xCC`) + `dlopen` via `PTRACE_GETREGSET`/`SETREGSET`/`POKEDATA`, and hands off to `VRChat.exe`.
   - **`PROTON_EAC_RUNTIME` (Steam AppID `1826330`) is NOT required by EOS EAC**, though `voile-wine`'s `lsteamclient.so` still recognizes `PROTON_EAC_RUNTIME` if needed for legacy EAC titles or fallback testing.
2. **Bypass `launch.exe` — run `start_protected_game.exe` directly**:
   - Per `upstream/obelisk/crates/game-runtime/profiles.json:56-60`, VRChat's Steam default publisher entrypoint `launch.exe` is a .NET wrapper. Obelisk always launches **`start_protected_game.exe`** directly with `--no-vr` (preserving Steam's desktop flag while skipping `launch.exe`).
3. **32-bit Linux `steamcmd` & Linux Steam Client Cannot Run Inside `amdhv-run`**:
   - `amdhv-run` + `liblkd` + `runtime/voile-v26.3.0-28/linux/root` (Debian 13 amd64) is **64-bit x86-64 only** (no `i386` / IA-32 compat syscall ABI or 32-bit multilib).
   - Valve's official Linux `steamcmd` (`linux32/steamcmd`) and Linux Steam client (`ubuntu12_32/steam`) are **32-bit x86 ELF binaries**.
   - **Solution**: Download VRChat (`438100`, Windows depot) natively on macOS using **macOS `steamcmd`** (`steamcmd_osx.tar.gz`) or **`DepotDownloader`** with `+@sSteamCmdForcePlatformType windows`, OR copy an existing Windows VRChat install directory (see Section 5).
4. **CPUID Hypervisor Stealth Already Active in `amdhv-run`**:
   - EOS EAC rejects VMs with `502 / Cannot run under Virtual Machine.` (`eac-probes-digest.md:32`).
   - Verified in `src/amdhv-run/AmdhvEngine.cpp:826-860`: `Engine::FillGuestCpuid()` already clears `CPUID(1).ECX` bit 31 (Hypervisor), VMX (5), SMX (6), and `CPUID(0x80000001).ECX` bit 2 (SVM).
   - **Watch item**: Verify during live EAC launch that `CPUID(0x40000000)` leaves (if queried directly despite bit 31=0) also return zeroes or benign max-leaf behavior, and note `/sys/devices/virtual/dmi/id/{board_name,product_name}` returning `ENOENT` in `liblkd` matches Obelisk's passing Apple Silicon setup (`eac-probes-digest.md:118-120`).
5. **Two Minor Discrepancies Found Between `scripts/run-wine-x86.sh` and `build/wsd` / `wineobelisk.so`**:
   - **Socket env var**: `wineobelisk.so` and `wineobeliskaudio.so` read **`WINE_OBELISK_SOCKET`** (verified via `strings` on `runtime/voile-v26.3.0-28/linux/wine/lib/wine/x86_64-unix/{wineobelisk,wineobeliskaudio}.so`), falling back to `/run/obelisk/wsd.sock` when unset. `scripts/run-wine-x86.sh:198` sets `OBELISK_WSD_SOCKET=/run/obelisk/wsd.sock` (which works only because `/run/obelisk/wsd.sock` is the built-in default); explicitly pass `--env WINE_OBELISK_SOCKET=/run/obelisk/wsd.sock`.
   - **MetalFX Spatial flag**: `build/wsd --help` accepts **`--metalfx-spatial`** (matching `upstream/obelisk/.../launch.sh:185`), whereas `scripts/run-wine-x86.sh:131` currently passes `--spatial-upscale` when `--metalfx` is given. Avoid `--metalfx` in `run-wine-x86.sh` until that flag is updated to `--metalfx-spatial`, or start `build/wsd` directly with `--metalfx-spatial`.

---

## 2. Exact Obelisk FX VRChat Launch Recipe

Derived directly from:
- `upstream/obelisk/crates/game-runtime/profiles.json:55-61`
- `upstream/obelisk/crates/game-runtime/src/wine/linux_engine/launch.sh`
- `upstream/obelisk/crates/game-runtime/src/wine/linux_engine.rs`
- `upstream/obelisk/crates/game-runtime/src/voile/fx_overlay.rs`
- `upstream/obelisk/crates/game-runtime/src/steam/{windows.rs,launch.rs,host.rs}`

### 2.1 Host Daemons

Start all host daemons in a **short, mode-`0700` socket directory** (e.g., `/tmp/vrc-s-$$`; macOS `sockaddr_un.sun_path` is strictly `<= 103` bytes), and raise the shell file descriptor limit first (`ulimit -S -n` up to `min(65536, kern.maxfilesperproc)` — Finder/default `256` is far too low for Wine + Unity asset bundles + Neptune SHM fds; see `launch.sh:71-78`).

| Daemon | Exact Command (x86_64 macOS Workspace) | Socket / Purpose |
| :--- | :--- | :--- |
| **Window & Audio Server (`wsd`)** | `build/wsd --dir "$SOCK_DIR" [--render-percent 50] [--metalfx-spatial] [--voice-processing]` | Creates `$SOCK_DIR/wsd.sock`. Cocoa window, Metal swapchain, MetalFX Spatial upscaling, CoreAudio render + mic capture, clipboard sync, keyboard/mouse. |
| **Neptune Render Server (`virgl_test_server` + DXMT)** | `DXMT_APP_NAME=VRChat.exe DXMT_SHADER_CACHE_PATH="$CACHE_DIR" RENDER_SERVER_EXEC_PATH="$PWD/build/graphics/libexec/virgl_render_server" NPT_BACKEND=dxmt NPT_D3D11_LIBRARY_PATH="$DXMT" NPT_DXGI_LIBRARY_PATH="$DXMT" NPT_D3D12_LIBRARY_PATH="$DXMT" build/graphics/bin/virgl_test_server --no-virgl --no-fork --multi-clients --socket-path "$SOCK_DIR/vtest.sock"` | Creates `$SOCK_DIR/vtest.sock`. Translates guest D3D11/DXGI calls to Metal 3 on RX 6900 XT via `build/graphics/lib/libdxmt-native.dylib`. **`--no-virgl` is mandatory** on macOS; `--multi-clients` lets both `start_protected_game.exe` splash and `VRChat.exe` connect concurrently. |
| **Gamepad Daemon (`obelisk-input`)** *(optional)* | `obelisk-input --dir "$SOCK_DIR"` | Creates `$SOCK_DIR/input.sock`. **Not required for VRChat Desktop mode** (see Section 4). |

> **macOS App Bundle & Metal Shader Cache Tip (`launch.sh:107-175`)**: Obelisk copies `wsd` into a lightweight `.app` bundle (`VRChat.app/Contents/MacOS/wsd`, `CFBundleIdentifier = com.zagrios.obelisk.game.VRChat`) and `virgl_render_server` into a helper `.app` bundle (`Contents/Helpers/dxmt.app/...`) so:
> 1. macOS shows "VRChat" in the Dock / Cmd-Tab and grants microphone permission under a stable bundle ID.
> 2. Metal isolates compiled shader pipelines per bundle ID instead of clobbering a shared cache.
> 3. Setting `DXMT_SHADER_CACHE_PATH` persists DXMT's compiled DXBC->AIR shader cache across launches (eliminates shader stutter after first world load).

> **Note on `--metalfx-framegen`**: Supported in `build/wsd` CLI, but MetalFX Frame Generation requires macOS 26+ GPU support (Apple Silicon / Metal 4). On an AMD RX 6900 XT (x86_64), keep `--metalfx-framegen` **OFF** unless confirmed supported by `wsd.log`; use `--metalfx-spatial` + `--render-percent 50` (or `75`/`100` — RX 6900 XT has abundant raster performance at 1440p).

### 2.2 Guest Bind Mounts (`build/amdhv-run --bind`)

> **Hard Invariant (`linux_engine.rs:43-47`)**: Every bind mount's **parent directory** MUST already exist in the guest rootfs (`runtime/voile-v26.3.0-28/linux/root` already contains `/opt`, `/home`, `/run`, and `/usr/share/wine`). Wine's `CreateProcess` enumerates parent directories and fails on synthetic mount ancestors.

| Guest Mount Point | Host Source | Mode | Purpose |
| :--- | :--- | :--- | :--- |
| `/` (`--root`) | `build/staging/root` (APFS CoW of `runtime/voile-v26.3.0-28/linux/root` + `gst-rtsp-root`) | `--root-ro` | Debian 13 amd64 glibc + GStreamer/RTSP/TLS libs |
| `/opt/wine` | `build/staging/wine` (APFS CoW of `runtime/voile-v26.3.0-28/linux/wine` + `wine-media-clipboard`) | `:ro` | `voile-wine` 11.0 + `wineobelisk.drv` + `wineobeliskaudio.drv` + `nptunix` + Proton-RTSP media DLLs |
| `/home/user` | `<host-vrchat-home>` (parent of `prefix/`) | RW | Guest home containing `prefix/`, `.cache/gstreamer-1.0/`, and (Path B) `.steam/sdk64` symlink |
| `/opt/game` | `<host-vrchat-install-dir>` | RW | VRChat installation containing `start_protected_game.exe`, `VRChat.exe`, `EasyAntiCheat/Settings.json` |
| `/run/obelisk` | `$SOCK_DIR` (`/tmp/vrc-s-$$`, mode `0700`) | RW | `wsd.sock`, `vtest.sock`, (optional) `input.sock` |
| `/usr/share/wine/mono` | `runtime/voile-v26.3.0-28/share/wine/mono` | `:ro` | Wine Mono `10.4.1` (pure Windows PE `.NET` support, already present in local runtime!) |
| `/opt/steam` *(Path B)* | `runtime/voile-v26.3.0-28/linux/steam` | `:ro` | Valve's Linux `linux64/steamclient.so` (reached via `/home/user/.steam/sdk64 -> /opt/steam/linux64`) |
| `/opt/obelisk` *(Path B)* | `runtime/voile-v26.3.0-28/linux/guest` | `:ro` | Prebuilt x86-64 ELF `steam-hostpid.so` |
| `/opt/eac-runtime` *(Optional)* | `<host-proton-eac-runtime-dir>` | `:ro` | Only if testing legacy `PROTON_EAC_RUNTIME` (AppID `1826330`); unused by VRChat's EOS EAC |

### 2.3 Complete Environment Variable Reference

#### Host-Side (on `virgl_test_server`)
| Variable | Value | Notes |
| :--- | :--- | :--- |
| `NPT_BACKEND` | `dxmt` | Selects DXMT (D3D11/DXGI over Metal 3). VRChat is Unity D3D11. |
| `NPT_D3D11_LIBRARY_PATH` | `$ROOT/build/graphics/lib/libdxmt-native.dylib` | Native x86_64 DXMT dylib |
| `NPT_DXGI_LIBRARY_PATH` | `$ROOT/build/graphics/lib/libdxmt-native.dylib` | Native x86_64 DXMT dylib |
| `NPT_D3D12_LIBRARY_PATH` | `$ROOT/build/graphics/lib/libdxmt-native.dylib` | Native x86_64 DXMT dylib |
| `RENDER_SERVER_EXEC_PATH` | `$ROOT/build/graphics/libexec/virgl_render_server` | Spawned per client connection |
| `DXMT_APP_NAME` | `VRChat.exe` | Lets DXMT apply VRChat/Unity per-app fixes (even though `start_protected_game.exe` launches first) |
| `DXMT_SHADER_CACHE_PATH` | `$HOME/Library/Caches/vrchat-x86-macos/dxmt` | Persistent compiled Metal shader cache |

#### Guest-Side (passed via `build/amdhv-run --env K=V`)
| Variable | Value | Required? | Notes |
| :--- | :--- | :--- | :--- |
| `HOME` | `/home/user` | **Yes** | Guest home (`prefix/` lives at `$HOME/prefix`) |
| `USER` / `LOGNAME` | `user` | **Yes** | Standard Wine user identity |
| `PATH` | `/opt/wine/bin:/usr/bin:/bin` | **Yes** | Finds `wine`, `wineserver`, `sh` |
| `LANG` | `en_US.UTF-8` | **Yes** | UTF-8 locale |
| `LC_ALL` | `en_US.UTF-8` (or host locale) | Recommended | Wine derives Windows locale **only** from `LC_ALL` (`linux_engine.rs:700-711`) |
| `TZ` | `$(tail -n 1 /etc/localtime \| LC_ALL=C tr -cd '[:print:]')` | Recommended | Avoids ~80×/s `/etc/localtime` `stat` overhead in glibc and sets local clock in VRChat (`launch.sh:60-69`) |
| `WINEPREFIX` | `/home/user/prefix` | **Yes** | 64-bit Wine prefix |
| `WINEARCH` | `win64` | **Yes** | 64-bit prefix only |
| `WINEDEBUG` | `-all,err+all` (or `-all` once verified) | Recommended | Suppresses fixme spam that hurts Unity/EAC startup timing |
| `WINEDLLOVERRIDES` | `mshtml=;winemenubuilder.exe=d;d3d11,dxgi,d3d12=n` | **Yes** | Forces Neptune `d3d11`/`dxgi`/`d3d12`; disables Gecko/menu builder. Add `mscoree,` before `mshtml=` if `/usr/share/wine/mono` is not bound. |
| `WINE_OBELISK_SOCKET` | `/run/obelisk/wsd.sock` | **Yes** | Read by `wineobelisk.so` and `wineobeliskaudio.so` (defaults to `/run/obelisk/wsd.sock` if omitted) |
| `VTEST_SOCKET_NAME` | `/run/obelisk/vtest.sock` | **Yes** | Read by `nptunix.so` to connect to Neptune |
| `NPT_DEBUG` | `force_vtest` | **Yes** | Forces Neptune guest DLLs onto vtest socket transport |
| `NPT_MAX_FRAME_LATENCY` | `1` | Recommended | Obelisk VRChat desktop default: caps swapchain queue to 1 frame (Low Input Delay) |
| `NPT_WSD_PACING` | `latch` | Optional | Set only when using `wsd --frame-rate N` frame cap (`linux_engine.rs:733-736`) |
| `WINE_OBELISK_SCROLL_PERCENT` | `100` (default) | Optional | Adjusts mouse-wheel scroll speed in VRChat menus |
| `SteamAppId` / `SteamGameId` | `438100` | **Yes** | VRChat Steam AppID (also write `438100` to `/opt/game/steam_appid.txt` for Path A1) |
| `SteamOS` | `1` | Path B | Makes `ISteamUtils::IsOverlayEnabled` return true (`steam/launch.rs:16-24`) |
| `Steam3Master` | `127.0.0.1:<port>` | Path B only | Obelisk macOS Steam host IPC endpoint |
| `SteamClientService` | `127.0.0.1:<port>` | Path B only | Obelisk macOS Steam host IPC endpoint |
| `LD_PRELOAD` | `/opt/obelisk/steam-hostpid.so` | Path B only | Maps `steamclient.so`'s `getpid()` to macOS host PID (omit in Path A1!) |
| `PROTON_EAC_RUNTIME` | `/opt/eac-runtime` | Unused by VRChat | Only for legacy non-EOS EAC games (`1826330`); leave unset for standard VRChat EOS EAC |

### 2.4 VRChat Launch Command & Desktop Arguments

- **Guest working directory (`--cwd`)**: `/opt/game`
- **Guest entrypoint**:
  ```sh
  /bin/sh -c '
    /opt/wine/bin/wineserver -p0
    /opt/wine/bin/wine "$@"
    status=$?
    /opt/wine/bin/wineserver -w
    exit $status
  ' sh /opt/game/start_protected_game.exe --no-vr
  ```
  - **Why `/bin/sh -c` wrapper is mandatory (TWO reasons)**:
    1. **PID > 1 for EOS EAC**: `amdhv-run` gives the first process PID `1`. EOS EAC inspects `/proc/<ppid>/{comm,exe,cmdline,status}` and fails in 39 ms with **`502 / Launch Error: 256`** if Wine runs as PID 1 (`eac-probes-digest.md:31`). The `/bin/sh` parent sits at PID 1 so Wine + EAC run at PID >= 2 with a readable parent!
    2. **`wineserver -p0` + `wineserver -w`**: `-p0` tears down Wine helper processes immediately when VRChat closes; `-w` waits for `wineserver` to flush `system.reg` / `user.reg` cleanly before `amdhv-run` exits (`launch.sh:235-255`).
- **Path B variant (with Obelisk Steam Host)**: Insert `C:\windows\system32\steam.exe` immediately before `/opt/game/start_protected_game.exe`:
  ```sh
  /opt/wine/bin/wine 'C:\windows\system32\steam.exe' /opt/game/start_protected_game.exe --no-vr
  ```
- **Useful VRChat Desktop flags**:
  - `--no-vr` — **Required** for Desktop mode (prevents Unity from probing OpenVR/SteamVR).
  - `--fps=90` or `--fps=144` — Overrides VRChat's default desktop FPS cap.
  - `--enable-debug-gui` — Enables in-game debug console (`RShift + ~ + 1..9`).
  - `--enable-sdk-log-levels` — Verbose Udon/video-player logging into `AppData/LocalLow/VRChat/VRChat/output_log_*.txt`.

---

## 3. Overlays & Prefix Preparation (Mandatory for D3D11 + Video Players + Clipboard)

Our workspace already has all three x86-64 guest overlays extracted at `runtime/overlays/` (fetched from `SpecialOperations/voile-lkd` release):

| Overlay Directory | Contents | Target Destination | Why VRChat Needs It |
| :--- | :--- | :--- | :--- |
| `runtime/overlays/gst-rtsp-root/` | GStreamer 1.26.2 RTSP/HLS/TS/RTMP/SRT/AV1 plugins + `libsoup-3.0.so.0` + `libgiognutls.so` TLS backend | Merged via `ditto` into APFS CoW `build/staging/root/` | **VRChat in-game video players (AVPro / Unity VideoPlayer)** stream HTTPS/HLS/RTSP/YouTube URLs through GStreamer + `libsoup` + GnuTLS. Without this, video players stay black! |
| `runtime/overlays/wine-media-clipboard/` | Proton-RTSP 11.0 MediaFoundation DLLs (`mfplat.dll`, `mfreadwrite.dll`, `mfmediaengine.dll`, `winedmo.dll`, `winegstreamer.dll`, `evr.dll`, `quartz.dll`, etc.) + clipboard-enabled `wineobelisk.drv` + `wine.inf` | Merged via `ditto` into APFS CoW `build/staging/wine/` **AND** copied into prefix `system32/` & `syswow64/` | Replaces stock Wine media stack with Proton-RTSP MediaFoundation + enables native macOS<->VRChat copy/paste (`Cmd+V` for pasting world/video URLs!). |
| `runtime/overlays/neptune-windows/` | Patched 512 MiB SHM / shared-texture `d3d11.dll`, `dxgi.dll`, `d3d12.dll` | Copied into `<prefix>/drive_c/windows/system32/` (alongside `nptunix.dll` from `wine/lib/wine/x86_64-windows/nptunix.dll`) | Required by Neptune D3D11->DXMT->Metal transport. Missing `nptunix.dll` causes silent immediate exit on first D3D11 call (`linux_engine.rs:69-72`). |

### Exact Overlay & Prefix Sync Steps (Matching `fx_overlay.rs:1045-1261` & `linux_engine.rs:413-443`)

1. **APFS CoW-clone base runtime** (never mutate `runtime/`):
   ```bash
   mkdir -p build/staging
   cp -cR runtime/voile-v26.3.0-28/linux/root build/staging/root
   cp -cR runtime/voile-v26.3.0-28/linux/wine build/staging/wine
   ditto runtime/overlays/gst-rtsp-root build/staging/root
   ditto runtime/overlays/wine-media-clipboard build/staging/wine
   # Bump mtimes so GStreamer re-probes libsoup/TLS and Wine updates existing prefixes:
   touch build/staging/root/usr/lib/x86_64-linux-gnu/gstreamer-1.0/libgstsoup.so \
         build/staging/root/usr/lib/x86_64-linux-gnu/gstreamer-1.0/libgstadaptivedemux2.so \
         build/staging/wine/share/wine/wine.inf
   ```
2. **Initialize the 64-bit Wine prefix once** (`wineboot --init` + `wineserver -w`), then sync DLLs and purge stale GStreamer cache:
   ```bash
   PREFIX_HOME="$PWD/build/vrchat-home"
   PREFIX="$PREFIX_HOME/prefix"
   SYS32="$PREFIX/drive_c/windows/system32"
   SYSWOW64="$PREFIX/drive_c/windows/syswow64"

   # Sync Neptune D3D11/DXGI/D3D12 + nptunix.dll
   cp -f runtime/overlays/neptune-windows/{d3d11,dxgi,d3d12}.dll "$SYS32/"
   cp -f build/staging/wine/lib/wine/x86_64-windows/nptunix.dll "$SYS32/"

   # Sync Proton-RTSP media & clipboard DLLs into existing prefix
   cp -f runtime/overlays/wine-media-clipboard/lib/wine/x86_64-windows/* "$SYS32/"
   [[ -d "$SYSWOW64" ]] && cp -f runtime/overlays/wine-media-clipboard/lib/wine/i386-windows/* "$SYSWOW64/"

   # Clear stale GStreamer registry so newly overlaid libsoup/GnuTLS plugins are probed
   rm -f "$PREFIX_HOME"/.cache/gstreamer-1.0/registry*.bin
   ```
3. **Install EAC EOS Service Prerequisite (one-time per prefix, if present in install)**:
   - Check `EasyAntiCheat/Settings.json` in the VRChat install directory for `"productid"`.
   - If `EasyAntiCheat/EasyAntiCheat_EOS_Setup.exe` exists, run it once inside the prefix:
     ```bash
     # Inside guest: /opt/wine/bin/wine /opt/game/EasyAntiCheat/EasyAntiCheat_EOS_Setup.exe install <productid>
     ```
   - *(Note: On Linux Wine/Proton, `start_protected_game.exe` selects the `linux64` path directly rather than relying on the Windows kernel service, but running the EOS setup prerequisite populates `Program Files (x86)/EasyAntiCheat_EOS` cleanly and matches Obelisk's prerequisite runner in `linux_engine.rs:803-924`.)*
4. **Disable Wine crash dialog** (`linux_engine.rs:418`):
   - Set `HKCU\Software\Wine\WineDbg\ShowCrashDialog = dword:00000000` (optional, keeps background crash popups from hanging `wineserver -w`).

---

## 4. Assessment: `obelisk-input` and `steam-hostpid.so` for VRChat Desktop Mode

| Component | Required for VRChat Desktop Mode? | Current Availability on x86_64 macOS | Engineering Notes |
| :--- | :--- | :--- | :--- |
| **`obelisk-input`** | **NO** (Optional — Gamepads ONLY) | Not yet built for x86_64 (only `upstream/voile-lkd/input/` source present) | Keyboard and mouse input travel through **`wsd.sock` -> `wineobelisk.drv`**, NOT `obelisk-input`. `launch.sh:218-225` explicitly treats `obelisk-input` as optional (`A runtime without it starts the game without gamepads`). If Xbox/DualSense controller support is wanted later, porting `upstream/voile-lkd/input/build.sh` requires only changing `-arch arm64` / `-DCMAKE_OSX_ARCHITECTURES=arm64` to `x86_64` (needs `cmake` + `ninja` for static SDL3 `3.4.18`). |
| **`steam-hostpid.so`** | **NO** for Path A1 (VRChat native account login); **YES** for Path B (Obelisk macOS Steam Host bridge) | **Already ready!** Prebuilt x86-64 Linux ELF at `runtime/voile-v26.3.0-28/linux/guest/steam-hostpid.so` | Intercepts `getpid()`, `kill()`, and `SYS_tgkill` **only** when the return address lies inside `steamclient.so` (via `_dl_find_object`), reading `/proc/self/lkd_host_pid` (already implemented in our `build/liblkd.a` at `lkd/src/procfs/pid.c:607`) so Obelisk's macOS Steam host sees a live macOS PID. Omit `LD_PRELOAD` when running without a macOS Steam host. |

---

## 5. Acquiring & Launching VRChat (`438100`) & Proton EAC Runtime (`1826330`)

### 5.1 Downloading VRChat (Windows Depot) Cleanly on x86_64 macOS

Because `amdhv-run` is **64-bit x86-64 only** and Valve's Linux `steamcmd` binary (`linux32/steamcmd`) is **32-bit i386**, download the VRChat Windows depot **natively on x86_64 macOS** (zero emulation, zero 32-bit Linux multilib needed):

#### Method 1: Official macOS `steamcmd` (Native x86_64 Mach-O)
```bash
# 1. Fetch official macOS steamcmd into a scratch tool dir (outside runtime/)
mkdir -p build/tools/steamcmd build/games/vrchat
curl -fL "https://steamcdn-a.akamaihd.net/client/installer/steamcmd_osx.tar.gz" \
  | tar -xz -C build/tools/steamcmd

# 2. Download VRChat Windows depot (AppID 438100, Free-to-Play; Steam account required —
#    anonymous login is rejected by Valve for AppID 438100, use your own Steam login + Steam Guard)
build/tools/steamcmd/steamcmd.sh \
  +@sSteamCmdForcePlatformType windows \
  +force_install_dir "$PWD/build/games/vrchat" \
  +login <STEAM_USERNAME> \
  +app_update 438100 validate \
  +quit

# 3. (Optional — only if testing legacy PROTON_EAC_RUNTIME; NOT needed for VRChat's EOS EAC)
mkdir -p build/games/proton-eac-runtime
build/tools/steamcmd/steamcmd.sh \
  +@sSteamCmdForcePlatformType linux \
  +force_install_dir "$PWD/build/games/proton-eac-runtime" \
  +login <STEAM_USERNAME> \
  +app_update 1826330 validate \
  +quit
```

#### Method 2: `DepotDownloader` (Cross-Platform .NET CLI) or Existing Windows Copy
- Alternatively, copy an existing Windows Steam `steamapps/common/VRChat/` folder directly to `build/games/vrchat/` (or bind-mount it directly at `/opt/game` without duplicating ~2 GB of game assets).
- Verify these expected files exist inside the VRChat folder before launching:
  - `start_protected_game.exe` (EOS EAC Bootstrapper, PE32+ x86-64)
  - `VRChat.exe` (Unity IL2CPP x86-64)
  - `EasyAntiCheat/Settings.json` (contains `"executable": "VRChat.exe"`, `"productid"`, `"sandboxid"`, `"deploymentid"`)

### 5.2 Two Launch & Steam Authentication Paths

#### Path A1: Standalone Launch with Native VRChat Account Login (Fastest Path to First Boot!)
- **Best for**: Immediate verification & daily Desktop play using a **VRChat account** (username/email + password + 2FA) without needing to build or run Obelisk's Rust `obelisk-steam-host`.
- **Setup**:
  1. Write VRChat's Steam AppID beside `VRChat.exe` so `steam_api64.dll` does not try to call `SteamAPI_RestartAppIfNecessary` and exit:
     ```bash
     printf '438100\n' > build/games/vrchat/steam_appid.txt
     ```
  2. Pass `--env SteamAppId=438100 --env SteamGameId=438100`.
  3. **Do NOT** set `LD_PRELOAD=/opt/obelisk/steam-hostpid.so` and **do NOT** wrap with `steam.exe`.
  4. Launch `/opt/game/start_protected_game.exe --no-vr`.
  5. On VRChat's login screen, choose **VRChat Login** (native account). Steam-linked login requires Path B.

> **Important Note on Linux Steam Client inside `amdhv-run`**: Valve's desktop Linux Steam client (`ubuntu12_32/steam`) is also a 32-bit i386 binary and therefore cannot run inside 64-bit-only `amdhv-run`. Do not attempt to run Linux Steam inside the guest; use **Path A1** (native VRChat login) or **Path B** (Obelisk's macOS Steam host bridge) for Steam-account login.

#### Path B: Obelisk FX Steam Host Bridge (Steam Account Login, Friends, Overlay & Cloud)
Matches `upstream/obelisk/crates/game-runtime/src/steam/{windows.rs,launch.rs,host.rs}` and `wine/linux_engine.rs:1025-1086`:
1. **Furnish the Wine prefix** with Valve's Windows stub DLLs (already present in `runtime/voile-v26.3.0-28/linux/steam/`):
   ```bash
   STEAM_WIN="$PREFIX/drive_c/Program Files (x86)/Steam"
   mkdir -p "$STEAM_WIN"
   cp -f runtime/voile-v26.3.0-28/linux/steam/{steamclient.dll,steamclient64.dll} "$STEAM_WIN/"
   ```
2. **Symlink guest `~/.steam/sdk64`** to `/opt/steam/linux64` (so `lsteamclient.so` loads `/opt/steam/linux64/steamclient.so`):
   ```bash
   mkdir -p -m 0700 "$PREFIX_HOME/.steam"
   ln -sfn /opt/steam/linux64 "$PREFIX_HOME/.steam/sdk64"
   ```
3. **Bind `/opt/steam` and `/opt/obelisk`** into `amdhv-run`:
   - `--bind "/opt/steam=$PWD/runtime/voile-v26.3.0-28/linux/steam:ro"`
   - `--bind "/opt/obelisk=$PWD/runtime/voile-v26.3.0-28/linux/guest:ro"`
4. **Preload `steam-hostpid.so` and pass Steam host TCP endpoints**:
   - `--env LD_PRELOAD=/opt/obelisk/steam-hostpid.so`
   - `--env SteamAppId=438100 --env SteamGameId=438100 --env SteamOS=1`
   - `--env Steam3Master=127.0.0.1:<port> --env SteamClientService=127.0.0.1:<port>` (provided by an x86_64 build of Obelisk's `obelisk-steam-host` running natively on macOS)
5. **Wrap the executable with Proton's `steam.exe`** (already built into `voile-wine` at `lib/wine/x86_64-windows/steam.exe`):
   - `/opt/wine/bin/wine 'C:\windows\system32\steam.exe' /opt/game/start_protected_game.exe --no-vr`

---

## 6. Concrete End-to-End Launch Checklist

### Step 0: Pre-Flight Host & Build Verification
```bash
# 1. Confirm AMDHV.kext + Hypervisor.framework are live
sysctl kern.hv_support                     # expect: kern.hv_support: 1

# 2. Confirm all native x86_64 host binaries are present
ls -lh build/amdhv-run build/wsd build/wsdctl \
       build/graphics/bin/virgl_test_server \
       build/graphics/libexec/virgl_render_server \
       build/graphics/lib/libdxmt-native.dylib

# 3. Confirm runtime & overlays exist
ls -d runtime/voile-v26.3.0-28/linux/{root,wine,steam,guest} \
      runtime/overlays/{neptune-windows,wine-media-clipboard,gst-rtsp-root}

# 4. Confirm VRChat installation contains EOS EAC bootstrapper + Settings.json + VRChat.exe
VRC_DIR="$PWD/build/games/vrchat"
ls -lh "$VRC_DIR/start_protected_game.exe" "$VRC_DIR/VRChat.exe" "$VRC_DIR/EasyAntiCheat/Settings.json"
```

### Step 1: One-Time Prefix Init + Overlay Sync
```bash
ROOT="$PWD"
VRC_HOME="$ROOT/build/vrchat-home"
VRC_PFX="$VRC_HOME/prefix"
VRC_DIR="$ROOT/build/games/vrchat"

# Bootstrap prefix & stage APFS CoW overlays via existing launcher
scripts/run-wine-x86.sh --prefix "$VRC_PFX" --log-dir "$VRC_HOME/logs-init" -- \
  cmd /c "echo prefix-ready"

# Sync nptunix.dll + Proton-RTSP media/clipboard DLLs into prefix + clear stale GStreamer cache
cp -f "$ROOT/build/staging/wine/lib/wine/x86_64-windows/nptunix.dll" \
      "$VRC_PFX/drive_c/windows/system32/"
cp -f "$ROOT/runtime/overlays/wine-media-clipboard/lib/wine/x86_64-windows/"* \
      "$VRC_PFX/drive_c/windows/system32/"
[[ -d "$VRC_PFX/drive_c/windows/syswow64" ]] && \
  cp -f "$ROOT/runtime/overlays/wine-media-clipboard/lib/wine/i386-windows/"* \
        "$VRC_PFX/drive_c/windows/syswow64/"
rm -f "$VRC_HOME"/.cache/gstreamer-1.0/registry*.bin
touch "$ROOT/build/staging/root/usr/lib/x86_64-linux-gnu/gstreamer-1.0/libgstsoup.so" \
      "$ROOT/build/staging/root/usr/lib/x86_64-linux-gnu/gstreamer-1.0/libgstadaptivedemux2.so" \
      "$ROOT/build/staging/wine/share/wine/wine.inf"

# Path A1: ensure steam_appid.txt exists beside VRChat.exe
printf '438100\n' > "$VRC_DIR/steam_appid.txt"
```

### Step 2: Launch VRChat Desktop Mode (Path A1)

Using `scripts/run-wine-x86.sh` directly (first verify at native 100% resolution before enabling MetalFX Spatial):
```bash
# Raise open-file limit to avoid EMFILE under Wine + Unity + Neptune SHM
ulimit -S -n 10240 2>/dev/null || true
HOST_TZ="$(tail -n 1 /etc/localtime 2>/dev/null | LC_ALL=C tr -cd '[:print:]')"

DXMT_APP_NAME="VRChat.exe" \
DXMT_SHADER_CACHE_PATH="$HOME/Library/Caches/vrchat-x86-macos/dxmt" \
WINEDEBUG="-all,err+all" \
WINEDLLOVERRIDES="mshtml=;winemenubuilder.exe=d;d3d11,dxgi,d3d12=n" \
scripts/run-wine-x86.sh \
  --prefix "$PWD/build/vrchat-home/prefix" \
  --log-dir "$PWD/build/vrchat-home/logs" \
  --bind "/opt/game=$PWD/build/games/vrchat" \
  --bind "/usr/share/wine/mono=$PWD/runtime/voile-v26.3.0-28/share/wine/mono:ro" \
  --cwd "/opt/game" \
  --env "WINE_OBELISK_SOCKET=/run/obelisk/wsd.sock" \
  --env "LC_ALL=en_US.UTF-8" \
  --env "TZ=${HOST_TZ:-UTC0}" \
  --env "NPT_MAX_FRAME_LATENCY=1" \
  --env "SteamAppId=438100" \
  --env "SteamGameId=438100" \
  -- /opt/game/start_protected_game.exe --no-vr --enable-sdk-log-levels
```

> **Note on `scripts/run-wine-x86.sh` Enhancements Recommended for VRChat**:
> 1. Fix line 131 `--spatial-upscale` -> `--metalfx-spatial` so `--metalfx --render-percent 50` works cleanly with `build/wsd`.
> 2. Add a `--voice-processing` option passing `--voice-processing` to `build/wsd` for CoreAudio mic echo cancellation & Voice Isolation.
> 3. Pass `DXMT_APP_NAME` and `DXMT_SHADER_CACHE_PATH` through to `virgl_test_server`, and raise `ulimit -S -n` inside the script.
> 4. Export `WINE_OBELISK_SOCKET=/run/obelisk/wsd.sock` alongside (or instead of) `OBELISK_WSD_SOCKET`, and copy `nptunix.dll` + `wine-media-clipboard` DLLs into `system32` when bootstrapping/updating prefixes.

### Step 3: Post-Launch Verification & Key Log Locations
| Log / Signal | Exact Host Path | Expected Healthy Output |
| :--- | :--- | :--- |
| **EAC Bootstrapper Log** | `build/vrchat-home/prefix/drive_c/users/user/AppData/Roaming/EasyAntiCheat/<productid>/<deploymentid>/anticheatlauncher.log` | `System name: 'linux64'`, CDN HTTP 200 download, `Starting Wine module mapping`, **`Launcher finished with: 301, 'Easy Anti-Cheat successfully loaded in-game'`**, `Terminating with: 0` |
| **VRChat Unity Log** | `build/vrchat-home/prefix/drive_c/users/user/AppData/LocalLow/VRChat/VRChat/output_log_*.txt` | `Direct3D: Version: Direct3D 11.0`, DXMT/Metal GPU adapter detected, no fatal `0xc000001d` / `DXGI_ERROR_DEVICE_REMOVED` |
| **Window / Audio Server Log** | `build/vrchat-home/logs/wsd.log` | `client pid ... hello version 1`, `visible=1`, `presented>0 presented_zero=0`, MetalFX Spatial active (when enabled) |
| **Neptune / DXMT Log** | `build/vrchat-home/logs/neptune.log` | Client connected on `vtest.sock`, `virgl_render_server` loaded `libdxmt-native.dylib`, swapchain created |

---

## 7. Troubleshooting Matrix

### 7.1 Easy Anti-Cheat (EOS EAC) Errors

| Symptom / Code | Root Cause | Fix / Action |
| :--- | :--- | :--- |
| **`507 / 206`** (libc not found) | EAC bootstrapper parsed `/proc/<pid>/maps` and could not find a line containing `/libc-` or `libc.so` with valid ELF64 header | Verify `liblkd` `/proc/self/maps` lists glibc `libc.so.6` at file offset `0` (`build/tests/eac_ptrace_test.elf` validates this). |
| **`502 / 208: Launch Error: 256`** (fails in ~39 ms) | Wine ran directly as guest **PID 1** (`PPid = 0`), so EAC could not read `/proc/<ppid>/{comm,exe,cmdline,status}` | Always launch Wine via `/bin/sh -c '...'` so `/bin/sh` is PID 1 and Wine/EAC run at PID >= 2. |
| **`502 / 208: Cannot run under Virtual Machine.`** (fails in ~19 ms) | EOS EAC detected virtualization via CPUID or sysfs/DMI | Confirm `AmdhvEngine.cpp:826-860` clears `CPUID(1).ECX[31]` and `CPUID(0x80000001).ECX[2]`; if still triggered, zero `CPUID` leaves `0x40000000..0x400000FF` in `FillGuestCpuid()` and verify `/sys/devices/virtual/dmi/id/*` returns `ENOENT`. |
| **`509 / 210: Unexpected error. (#1)`** | Cross-process `ptrace` `INT3` (`0xCC`) injection or `PTRACE_SETREGSET`/`POKEDATA` mismatch in `amdhv-run` | Run `build/tests/eac_ptrace_test.elf` under `build/amdhv-run --trace-signals`; inspect `RIP`, `si_code=0x80`, and `NT_PRFPREG` FXSAVE state. Note that `src/amdhv-run` already passes all 5/5 checks in `eac_ptrace_test.elf`. |
| **`301` success, then instant exit** (`sendmsg: Operation not supported` / `SCM_RIGHTS`) | `steam.exe` launched `start_protected_game.exe` with emulated `/dev/null` on fd 0/1 and `wineserver` rejected `SCM_RIGHTS` transfer | Ensure `liblkd` uses the v0.1.16+ dev-object `SCM_RIGHTS` fix (already included in our `build/liblkd.a`). |
| **EAC fails to download CDN module** | TLS failure inside Wine (`secur32`/`schannel`/`gnutls`) or missing CA bundle in guest rootfs | Verify `/etc/ssl/certs` exists in `build/staging/root` and host macOS network is reachable from guest sockets. |
| **EAC hangs waiting for `VRChat.exe` or splash stalls > 15 s** | Cold shader/DLL startup or slow `WINEDEBUG=+all` logging exceeded EAC's launch timeout | Keep `WINEDEBUG=-all,err+all` (never `+all` or `+relay` with EAC!) and pre-warm `virgl_test_server` before launching `amdhv-run`. |

### 7.2 Graphics, Windowing & Performance

| Symptom | Root Cause | Fix / Action |
| :--- | :--- | :--- |
| **`wsd` fails to start / `sun_path` error** | Socket path exceeds macOS 103-byte `AF_UNIX` `sun_path` limit | Always put sockets in a short `/tmp/vrc-s-$$` directory with `chmod 0700`. |
| **`wsd: unknown option --spatial-upscale`** | Flag mismatch with `build/wsd` | Use **`--metalfx-spatial`** (verified via `build/wsd --help`). |
| **Silent exit right after EAC splash (no window)** | `nptunix.dll` or Neptune `d3d11.dll`/`dxgi.dll` missing from prefix `system32`, or `virgl_test_server` missing `--no-virgl` / `--multi-clients` | Copy `d3d11.dll`, `dxgi.dll`, `d3d12.dll` (from `runtime/overlays/neptune-windows/`) and `nptunix.dll` (from `wine/lib/wine/x86_64-windows/`) into `system32/`; verify `VTEST_SOCKET_NAME=/run/obelisk/vtest.sock` and `NPT_DEBUG=force_vtest`. |
| **Stutter on first world load / shader compile** | Uncached DXMT shader compilation | Set `DXMT_SHADER_CACHE_PATH` to a persistent directory on host disk and set `DXMT_APP_NAME=VRChat.exe`. |
| **Crash or `EMFILE` (`Too many open files`) in busy worlds** | macOS default soft fd limit (`256`) exhausted by Wine + Unity + Neptune SHM buffers | Run `ulimit -S -n 10240` (or up to `min(65536, kern.maxfilesperproc)`) before starting daemons and `amdhv-run`. |
| **Prefix registry not saved / lingering processes after quit** | `wineserver` killed before flushing or `amdhv-run` interrupted without waiting | Always end guest wrapper with `/opt/wine/bin/wineserver -w`, and verify `pgrep -f "amdhv-run|wsd|virgl_test_server"` is empty after exit. |

### 7.3 Audio, Microphone & In-Game Video Players

| Symptom | Root Cause | Fix / Action |
| :--- | :--- | :--- |
| **In-game video players (AVPro / Unity) show black screen or fail on HTTPS/HLS/YouTube** | Missing `gst-rtsp-root` / `wine-media-clipboard` overlay sync, or stale GStreamer plugin registry cache | Re-run Step 1 overlay copy into `system32`/`syswow64`, delete `build/vrchat-home/.cache/gstreamer-1.0/registry*.bin`, and `touch` `libgstsoup.so` + `libgstadaptivedemux2.so`. Also ensure VRChat's `yt-dlp.exe` (in `AppData/LocalLow/VRChat/VRChat/Tools/`) is up to date for YouTube worlds. |
| **No microphone input in VRChat** | Terminal/app lacks macOS Microphone TCC permission, or `wineobeliskaudio.drv` couldn't reach `wsd.sock` | Grant Microphone access to your terminal (or wrapped `VRChat.app` bundle) in **System Settings -> Privacy & Security -> Microphone**; verify `WINE_OBELISK_SOCKET=/run/obelisk/wsd.sock`. |
| **Echo / speaker bleed on mic** | Acoustic echo cancellation disabled | Pass `--voice-processing` to `build/wsd` (enables macOS CoreAudio `VoiceProcessingIO` AEC + Voice Isolation). |
| **Copy/paste (`Cmd+V`) doesn't paste video URLs into VRChat** | Prefix still has stock `wineobelisk.drv` instead of `wine-media-clipboard` overlay version | Copy `runtime/overlays/wine-media-clipboard/lib/wine/x86_64-windows/wineobelisk.drv` into prefix `system32/` and `build/staging/wine/`. |
| **VRChat exits immediately claiming Steam is not running** | `steam_api64.dll` triggered `SteamAPI_RestartAppIfNecessary(438100)` | Ensure `438100` is written to `/opt/game/steam_appid.txt` and `SteamAppId=438100` is exported (Path A1), or use Path B (`obelisk-steam-host` + `steam.exe`). |
