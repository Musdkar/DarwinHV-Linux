#!/bin/bash
# One-command VRChat Desktop launcher for x86_64 macOS (Ryzen 7 9800X3D + AMDHV + RX 6900 XT).
# Follows docs/06-vrchat-launch-blueprint.md (Path A1: native VRChat account login + EOS EAC):
#   - Bypasses .NET launch.exe -> runs /opt/game/start_protected_game.exe --no-vr
#   - Sets DXMT_APP_NAME=VRChat.exe, SteamAppId/SteamGameId=438100, steam_appid.txt=438100
#   - Stages gst-rtsp-root + wine-media-clipboard + neptune-windows + nptunix.dll
#   - Launches x86_64 build/wsd + build/graphics/bin/virgl_test_server (DXMT) + build/amdhv-run
#
# Usage:
#   scripts/launch-vrchat-x86.sh <vrchat_install_dir> [options] [-- <extra VRChat args...>]
#
# Options:
#   --prefix DIR         Wine prefix path (default: build/vrchat-home/pfx)
#   --metalfx            Enable MetalFX Spatial upscaling in wsd
#   --no-vsync           Disable CAMetalLayer displaySyncEnabled in wsd
#   --render-percent N   Render resolution percent (default: 100; try 75 or 50 with --metalfx)
#   --voice-processing   Enable macOS VoiceProcessingIO mic echo cancellation in wsd
#   --fps N              Pass --fps=N to VRChat
#   --log-dir DIR        Write guest.log, wsd.log and neptune.log in DIR
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

if [[ $# -lt 1 || "$1" == "-h" || "$1" == "--help" ]]; then
    sed -n '2,18p' "$0"
    exit 0
fi

GAME_DIR="$(cd "$1" && pwd)"
shift

PREFIX_HOST="$ROOT/build/vrchat-home/pfx"
PASS_OPTS=()
VRC_ARGS=(--no-vr)

while [[ $# -gt 0 ]]; do
    case "$1" in
        --prefix)           PREFIX_HOST="$2"; shift 2 ;;
        --metalfx)          PASS_OPTS+=(--metalfx); shift ;;
        --no-vsync)         PASS_OPTS+=(--no-vsync); shift ;;
        --voice-processing) PASS_OPTS+=(--voice-processing); shift ;;
        --render-percent)   PASS_OPTS+=(--render-percent "$2"); shift 2 ;;
        --log-dir)          PASS_OPTS+=(--log-dir "$2"); shift 2 ;;
        --timeout)          PASS_OPTS+=(--timeout "$2"); shift 2 ;;
        --fps)              VRC_ARGS+=("--fps=$2"); shift 2 ;;
        --)                 shift; VRC_ARGS+=("$@"); break ;;
        *)                  VRC_ARGS+=("$1"); shift ;;
    esac
done

if [[ ! -f "$GAME_DIR/start_protected_game.exe" ]]; then
    echo "ERROR: $GAME_DIR/start_protected_game.exe not found." >&2
    echo "Pass the Windows VRChat install folder (Steam AppID 438100)." >&2
    exit 1
fi

# Path A1: Ensure steam_appid.txt=438100 exists so Unity initializes Steamworks cleanly
if [[ ! -f "$GAME_DIR/steam_appid.txt" ]]; then
    printf '438100\n' > "$GAME_DIR/steam_appid.txt"
fi

export DXMT_APP_NAME="VRChat.exe"
export NPT_MAX_FRAME_LATENCY="${NPT_MAX_FRAME_LATENCY:-2}"

exec "$ROOT/scripts/run-wine-x86.sh" \
    --prefix "$PREFIX_HOST" \
    --bind "/opt/game=$GAME_DIR" \
    --cwd "/opt/game" \
    --env "SteamAppId=438100" \
    --env "SteamGameId=438100" \
    "${PASS_OPTS[@]+"${PASS_OPTS[@]}"}" \
    -- /opt/game/start_protected_game.exe "${VRC_ARGS[@]}"
