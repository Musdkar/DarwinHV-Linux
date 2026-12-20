#!/bin/bash
# Unified native x86_64 macOS Wine launcher:
#   build/amdhv-run (AMDHV + liblkd)
#   + build/wsd (Cocoa + Metal + MetalFX Spatial window server)
#   + build/graphics/bin/virgl_test_server --no-virgl (Neptune + x86_64 libdxmt-native.dylib on RX 6900 XT)
#   + runtime/voile-v26.3.0-28 (APFS CoW-merged with runtime/overlays, never mutating runtime/)
#
# Usage:
#   scripts/run-wine-x86.sh [options] [--] <windows-exe-or-cmd> [args...]
#
# Options:
#   --prefix DIR         Host directory for Wine prefix (default: build/wine-home/pfx)
#   --bind GUEST=HOST    Extra bind mount passed to amdhv-run (repeatable)
#   --cwd DIR            Guest working directory (default: /home/user)
#   --env K=V            Extra guest environment variable (repeatable)
#   --metalfx            Enable MetalFX Spatial upscaling in wsd (when render-percent < 100)
#   --no-vsync           Disable CAMetalLayer displaySyncEnabled in wsd
#   --render-percent N   wsd render resolution percentage (default: 100)
#   --timeout SECS       Kill guest cleanly after SECS seconds (optional)
#   --log-dir DIR        Write guest.log, wsd.log and neptune.log in DIR
#   --no-overlays        Skip staging runtime/overlays (use stock Voile wine/root)
#   --shell              Run a Linux guest command instead of prefixing /opt/wine/bin/wine
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VOILE="$ROOT/runtime/voile-v26.3.0-28/linux"
OVERLAYS="$ROOT/runtime/overlays"
GRAPHICS="$ROOT/build/graphics"
AMDHV_RUN="$ROOT/build/amdhv-run"
WSD="$ROOT/build/wsd"

PREFIX_HOST="$ROOT/build/wine-home/pfx"
GUEST_CWD="/home/user"
USE_OVERLAYS=1
RUN_SHELL=0
METALFX=0
NO_VSYNC=0
VOICE_PROC=0
RENDER_PERCENT=100
TIMEOUT_SECS=""
LOG_DIR=""
EXTRA_BINDS=()
EXTRA_ENVS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --prefix)           PREFIX_HOST="$2"; shift 2 ;;
        --bind)             EXTRA_BINDS+=("$2"); shift 2 ;;
        --cwd)              GUEST_CWD="$2"; shift 2 ;;
        --env)              EXTRA_ENVS+=("$2"); shift 2 ;;
        --metalfx)          METALFX=1; shift ;;
        --no-vsync)         NO_VSYNC=1; shift ;;
        --voice-processing) VOICE_PROC=1; shift ;;
        --render-percent)   RENDER_PERCENT="$2"; shift 2 ;;
        --timeout)          TIMEOUT_SECS="$2"; shift 2 ;;
        --log-dir)          LOG_DIR="$2"; shift 2 ;;
        --no-overlays)      USE_OVERLAYS=0; shift ;;
        --shell)            RUN_SHELL=1; shift ;;
        --)                 shift; break ;;
        -h|--help)
            sed -n '2,24p' "$0"
            exit 0
            ;;
        *)                  break ;;
    esac
done

# Raise open-file limit for Wine + Unity asset bundles + Neptune SHM fds
MAX_FILES=$(sysctl -n kern.maxfilesperproc 2>/dev/null || echo 10240)
TARGET_NOFILE=$(( MAX_FILES < 65536 ? MAX_FILES : 65536 ))
ulimit -S -n "$TARGET_NOFILE" 2>/dev/null || true

if [[ $# -eq 0 ]]; then
    echo "Usage: $0 [options] [--] <windows-exe> [args...]" >&2
    exit 2
fi

for req in "$AMDHV_RUN" "$WSD" "$GRAPHICS/bin/virgl_test_server" \
           "$GRAPHICS/libexec/virgl_render_server" "$GRAPHICS/lib/libdxmt-native.dylib"; do
    [[ -e "$req" ]] || { echo "Missing required binary: $req" >&2; exit 1; }
done

# 1. Stage APFS CoW-merged rootfs + wine overlays under build/staging/ (never modifies runtime/)
STAGE="$ROOT/build/staging"
ROOTFS_DIR="$VOILE/root"
WINE_DIR="$VOILE/wine"
NEP_DLLS="$VOILE/windows"

if [[ "$USE_OVERLAYS" -eq 1 ]]; then
    if [[ ! -f "$STAGE/.stamped-v1" ]]; then
        echo "==> Staging APFS CoW-merged rootfs + wine overlays into $STAGE" >&2
        rm -rf "$STAGE"
        mkdir -p "$STAGE"
        cp -cR "$VOILE/root" "$STAGE/root"
        cp -cR "$VOILE/wine" "$STAGE/wine"
        if [[ -d "$OVERLAYS/gst-rtsp-root" ]]; then
            ditto "$OVERLAYS/gst-rtsp-root" "$STAGE/root"
        fi
        if [[ -d "$OVERLAYS/wine-media-clipboard" ]]; then
            ditto "$OVERLAYS/wine-media-clipboard" "$STAGE/wine"
        fi
        touch "$STAGE/.stamped-v1"
    fi
    ROOTFS_DIR="$STAGE/root"
    WINE_DIR="$STAGE/wine"
    [[ -d "$OVERLAYS/neptune-windows" ]] && NEP_DLLS="$OVERLAYS/neptune-windows"
fi

# 2. Prepare host home/prefix and short 0700 UNIX socket dir (macOS sun_path <= 103 B)
WINE_HOME="$(dirname "$PREFIX_HOST")"
PREFIX_BASE="$(basename "$PREFIX_HOST")"
mkdir -p "$PREFIX_HOST"
SOCK_DIR="/tmp/vrchat-s-$$"
mkdir -p -m 0700 "$SOCK_DIR"

OWN_LOG_DIR=0
if [[ -z "$LOG_DIR" ]]; then
    LOG_DIR="$SOCK_DIR"
    OWN_LOG_DIR=1
else
    mkdir -p "$LOG_DIR"
fi

WSD_PID=""
VTEST_PID=""
kill_tree() {
    local sig="$1" pid="$2" child
    [[ -n "$pid" ]] || return 0
    for child in $(pgrep -P "$pid" 2>/dev/null || true); do
        kill_tree "$sig" "$child"
    done
    kill "-$sig" "$pid" 2>/dev/null || true
}
cleanup() {
    set +e
    # Terminate any forked amdhv-run children tied to this session's unique SOCK_DIR
    pkill -TERM -f "$SOCK_DIR" 2>/dev/null || true
    kill_tree TERM "$VTEST_PID"
    kill_tree TERM "$WSD_PID"
    sleep 0.3
    pkill -KILL -f "$SOCK_DIR" 2>/dev/null || true
    kill_tree KILL "$VTEST_PID"
    kill_tree KILL "$WSD_PID"
    [[ -n "$VTEST_PID" ]] && wait "$VTEST_PID" 2>/dev/null
    [[ -n "$WSD_PID" ]]   && wait "$WSD_PID"   2>/dev/null
    rm -rf "$SOCK_DIR"
}
trap cleanup EXIT INT TERM

# 3. Start x86_64 wsd (Cocoa + Metal + MetalFX Spatial)
WSD_ARGS=(--dir "$SOCK_DIR")
[[ "$METALFX" -eq 1 ]] && WSD_ARGS+=(--metalfx-spatial)
[[ "$NO_VSYNC" -eq 1 ]] && WSD_ARGS+=(--no-vsync)
[[ "$VOICE_PROC" -eq 1 ]] && WSD_ARGS+=(--voice-processing)
[[ "$RENDER_PERCENT" -ne 100 ]] && WSD_ARGS+=(--render-percent "$RENDER_PERCENT")
"$WSD" "${WSD_ARGS[@]}" >"$LOG_DIR/wsd.log" 2>&1 &
WSD_PID=$!

for _ in $(seq 1 50); do
    [[ -S "$SOCK_DIR/wsd.sock" ]] && break
    sleep 0.05
done
if [[ ! -S "$SOCK_DIR/wsd.sock" ]]; then
    echo "wsd failed to create $SOCK_DIR/wsd.sock; log:" >&2
    cat "$LOG_DIR/wsd.log" >&2
    exit 1
fi

# 4. Start x86_64 Neptune render server (virgl_test_server + virgl_render_server + libdxmt-native.dylib)
DXMT_CACHE="${DXMT_SHADER_CACHE_PATH:-$HOME/Library/Caches/vrchat-x86-macos/dxmt}"
mkdir -p "$DXMT_CACHE"
DXMT_APP_NAME="${DXMT_APP_NAME:-$(basename "$1")}" \
DXMT_LOG_LEVEL="${DXMT_LOG_LEVEL:-error}" \
DXMT_SHADER_CACHE_PATH="$DXMT_CACHE" \
DXMT_SHARED_IOSURFACE="${DXMT_SHARED_IOSURFACE:-1}" \
NPT_BACKEND=dxmt \
NPT_D3D11_LIBRARY_PATH="$GRAPHICS/lib/libdxmt-native.dylib" \
NPT_DXGI_LIBRARY_PATH="$GRAPHICS/lib/libdxmt-native.dylib" \
NPT_D3D12_LIBRARY_PATH="$GRAPHICS/lib/libdxmt-native.dylib" \
RENDER_SERVER_EXEC_PATH="$GRAPHICS/libexec/virgl_render_server" \
  "$GRAPHICS/bin/virgl_test_server" \
    --no-virgl --no-fork --multi-clients \
    --socket-path "$SOCK_DIR/vtest.sock" >"$LOG_DIR/neptune.log" 2>&1 &
VTEST_PID=$!

for _ in $(seq 1 50); do
    [[ -S "$SOCK_DIR/vtest.sock" ]] && break
    sleep 0.05
done
if [[ ! -S "$SOCK_DIR/vtest.sock" ]]; then
    echo "virgl_test_server failed to create $SOCK_DIR/vtest.sock; log:" >&2
    cat "$LOG_DIR/neptune.log" >&2
    exit 1
fi

# Helper to install Neptune guest PE DLLs + media/clipboard overlays into prefix system32/syswow64
install_neptune_dlls() {
    local sys32="$PREFIX_HOST/drive_c/windows/system32"
    local syswow="$PREFIX_HOST/drive_c/windows/syswow64"
    if [[ -d "$sys32" ]]; then
        for dll in d3d11.dll dxgi.dll d3d12.dll; do
            [[ -f "$NEP_DLLS/$dll" ]] && cp -f "$NEP_DLLS/$dll" "$sys32/$dll"
        done
        if [[ -f "$WINE_DIR/lib/wine/x86_64-windows/nptunix.dll" ]]; then
            cp -f "$WINE_DIR/lib/wine/x86_64-windows/nptunix.dll" "$sys32/nptunix.dll"
        fi
        if [[ "$USE_OVERLAYS" -eq 1 && -d "$OVERLAYS/wine-media-clipboard/lib/wine/x86_64-windows" ]]; then
            cp -f "$OVERLAYS/wine-media-clipboard/lib/wine/x86_64-windows/"* "$sys32/" 2>/dev/null || true
            if [[ -d "$syswow" && -d "$OVERLAYS/wine-media-clipboard/lib/wine/i386-windows" ]]; then
                cp -f "$OVERLAYS/wine-media-clipboard/lib/wine/i386-windows/"* "$syswow/" 2>/dev/null || true
            fi
            # Purge stale GStreamer registry once per overlay stamp so RTSP/TLS plugins are probed
            if [[ ! -f "$PREFIX_HOST/.gst-overlay-synced-v1" ]]; then
                rm -f "$WINE_HOME/.cache/gstreamer-1.0"/registry.*.bin 2>/dev/null || true
                touch "$PREFIX_HOST/.gst-overlay-synced-v1"
            fi
        fi
    fi
}

GUEST_TZ="${TZ:-$(tail -n 1 /etc/localtime 2>/dev/null | LC_ALL=C tr -cd '[:print:]' || echo UTC)}"
MONO_HOST="$ROOT/runtime/voile-v26.3.0-28/share/wine/mono"

# Build common amdhv-run arguments
COMMON_ARGS=(
    --root "$ROOTFS_DIR"
    --root-ro
    --bind "/opt/wine=$WINE_DIR:ro"
    --bind "/opt/obelisk=$VOILE/guest:ro"
    --bind "/opt/steam=$VOILE/steam:ro"
    --bind "/run/obelisk=$SOCK_DIR"
    --bind "/home/user=$WINE_HOME"
    --cwd "$GUEST_CWD"
    --env "HOME=/home/user"
    --env "USER=user"
    --env "LOGNAME=user"
    --env "PATH=/opt/wine/bin:/usr/bin:/bin"
    --env "LANG=en_US.UTF-8"
    --env "LC_ALL=en_US.UTF-8"
    --env "TZ=$GUEST_TZ"
    --env "WINEPREFIX=/home/user/$PREFIX_BASE"
    --env "WINEARCH=win64"
    --env "WINEDEBUG=${WINEDEBUG:--all}"
    --env "WINEDLLOVERRIDES=${WINEDLLOVERRIDES:-mshtml=;winemenubuilder.exe=d;d3d11,dxgi,d3d12=n}"
    --env "WINE_OBELISK_SOCKET=/run/obelisk/wsd.sock"
    --env "OBELISK_WSD_SOCKET=/run/obelisk/wsd.sock"
    --env "VTEST_SOCKET_NAME=/run/obelisk/vtest.sock"
    --env "NPT_DEBUG=${NPT_DEBUG:-force_vtest}"
    --env "NPT_MAX_FRAME_LATENCY=${NPT_MAX_FRAME_LATENCY:-2}"
)
[[ -d "$MONO_HOST" ]] && COMMON_ARGS+=(--bind "/usr/share/wine/mono=$MONO_HOST:ro")

for b in "${EXTRA_BINDS[@]+"${EXTRA_BINDS[@]}"}"; do
    COMMON_ARGS+=(--bind "$b")
done
for e in "${EXTRA_ENVS[@]+"${EXTRA_ENVS[@]}"}"; do
    COMMON_ARGS+=(--env "$e")
done

if [[ "$OWN_LOG_DIR" -eq 0 ]]; then
    echo "==> Wine guest output in $LOG_DIR/guest.log" >&2
    exec >"$LOG_DIR/guest.log" 2>&1
fi

# 5. Bootstrap prefix on first run so Neptune DLLs can be placed in system32 before the target app starts
if [[ ! -f "$PREFIX_HOST/system.reg" ]]; then
    echo "==> Initializing Wine prefix at $PREFIX_HOST" >&2
    "$AMDHV_RUN" "${COMMON_ARGS[@]}" --env "WINEDLLOVERRIDES=mscoree,mshtml=;winemenubuilder.exe=d" \
        -- /bin/sh -c '/opt/wine/bin/wine wineboot --init && /opt/wine/bin/wineserver -w'
fi
install_neptune_dlls

# 6. Launch target command (with optional timeout)
run_guest() {
    if [[ "$RUN_SHELL" -eq 1 ]]; then
        "$AMDHV_RUN" "${COMMON_ARGS[@]}" -- "$@"
    else
        # The protected launcher can exit as soon as it hands off to VRChat.
        # Keep the VM family, wsd and Neptune alive for the child process.
        "$AMDHV_RUN" "${COMMON_ARGS[@]}" -- \
            /bin/sh -c '
                /opt/wine/bin/wine "$@"
                rc=$?
                # Reuse the shell VM for the normal wait on a successful launch.
                if [ "$rc" -eq 0 ]; then exec /opt/wine/bin/wineserver -w; fi
                /opt/wine/bin/wineserver -w
                exit "$rc"
            ' sh "$@"
    fi
}

if [[ -n "$TIMEOUT_SECS" ]]; then
    run_guest "$@" &
    GPID=$!
    (
        sleep "$TIMEOUT_SECS" &
        SP=$!
        trap 'kill "$SP" 2>/dev/null; exit 0' TERM INT
        wait "$SP"
        kill -TERM "$GPID" 2>/dev/null || true
        sleep 1
        kill -KILL "$GPID" 2>/dev/null || true
    ) >/dev/null 2>&1 &
    TPID=$!
    set +e
    wait "$GPID"
    RC=$?
    kill "$TPID" 2>/dev/null || true
    wait "$TPID" 2>/dev/null || true
    set -e
    exit "$RC"
else
    run_guest "$@"
fi
