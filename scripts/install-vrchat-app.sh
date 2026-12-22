#!/bin/bash
# Generate a lightweight native macOS VRChat.app wrapper for DarwinHV-Linux.
#
# Usage:
#   scripts/install-vrchat-app.sh [options]
#
# Options:
#   --dest PATH          Output .app bundle path (default: /Applications/VRChat.app)
#   --game-dir DIR       VRChat Windows install dir (default: <repo>/runtime/VRChat)
#   --icon FILE          Optional .icns icon file to bundle
#   --render-percent N   Default render percent (default: 75)
#   --no-metalfx         Disable MetalFX Spatial in default launch args
#   --voice-processing   Enable macOS VoiceProcessingIO mic AEC by default
#   --no-vsync           Disable vsync by default
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="/Applications/VRChat.app"
GAME_DIR="$ROOT/runtime/VRChat"
ICON_SRC=""
RENDER_PERCENT="75"
USE_METALFX="1"
USE_VOICE="0"
USE_NO_VSYNC="0"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dest)             DEST="$2"; shift 2 ;;
        --game-dir)         GAME_DIR="$2"; shift 2 ;;
        --icon)             ICON_SRC="$2"; shift 2 ;;
        --render-percent)   RENDER_PERCENT="$2"; shift 2 ;;
        --no-metalfx)       USE_METALFX="0"; shift ;;
        --voice-processing) USE_VOICE="1"; shift ;;
        --no-vsync)         USE_NO_VSYNC="1"; shift ;;
        -h|--help)
            sed -n '2,15p' "$0"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

if [[ ! -d "$GAME_DIR" || ! -f "$GAME_DIR/start_protected_game.exe" ]]; then
    echo "ERROR: $GAME_DIR/start_protected_game.exe not found." >&2
    exit 1
fi
GAME_DIR="$(cd "$GAME_DIR" && pwd)"

if ! command -v clang >/dev/null 2>&1; then
    echo "ERROR: clang (Apple Command Line Tools) is required." >&2
    exit 1
fi

DEFAULT_ARGS=()
if [[ "$USE_METALFX" == "1" ]]; then
    DEFAULT_ARGS+=(--metalfx)
fi
if [[ -n "$RENDER_PERCENT" ]]; then
    DEFAULT_ARGS+=(--render-percent "$RENDER_PERCENT")
fi
if [[ "$USE_VOICE" == "1" ]]; then
    DEFAULT_ARGS+=(--voice-processing)
fi
if [[ "$USE_NO_VSYNC" == "1" ]]; then
    DEFAULT_ARGS+=(--no-vsync)
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

STUB_C="$TMP_DIR/launcher.c"
cat > "$STUB_C" <<'EOF'
#include <libgen.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    char raw[PATH_MAX];
    uint32_t sz = sizeof(raw);
    if (_NSGetExecutablePath(raw, &sz) != 0) {
        fprintf(stderr, "VRChat.app: _NSGetExecutablePath failed\n");
        return 1;
    }
    char resolved[PATH_MAX];
    const char *exe = realpath(raw, resolved) ? resolved : raw;
    char dir_buf[PATH_MAX];
    snprintf(dir_buf, sizeof(dir_buf), "%s", exe);
    char *macos_dir = dirname(dir_buf);
    char script[PATH_MAX];
    int n = snprintf(script, sizeof(script), "%s/../Resources/launch.sh", macos_dir);
    if (n <= 0 || (size_t)n >= sizeof(script)) {
        fprintf(stderr, "VRChat.app: script path too long\n");
        return 1;
    }
    char *args[] = { "/bin/bash", script, NULL };
    execv("/bin/bash", args);
    perror("VRChat.app: execv /bin/bash");
    return 127;
}
EOF

BUNDLE="$TMP_DIR/VRChat.app"
mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"

clang -O2 -Wall -Wextra -o "$BUNDLE/Contents/MacOS/VRChat" "$STUB_C"

ICON_PLIST=""
if [[ -n "$ICON_SRC" && -f "$ICON_SRC" ]]; then
    cp "$ICON_SRC" "$BUNDLE/Contents/Resources/VRChat.icns"
    ICON_PLIST=$'\t<key>CFBundleIconFile</key>\n\t<string>VRChat</string>'
fi

cat > "$BUNDLE/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key>
	<string>en</string>
	<key>CFBundleDisplayName</key>
	<string>VRChat</string>
	<key>CFBundleExecutable</key>
	<string>VRChat</string>
${ICON_PLIST}
	<key>CFBundleIdentifier</key>
	<string>io.github.musdkar.darwinhv-linux.vrchat</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>VRChat</string>
	<key>CFBundlePackageType</key>
	<string>APPL</string>
	<key>CFBundleShortVersionString</key>
	<string>1.0</string>
	<key>CFBundleVersion</key>
	<string>1</string>
	<key>LSMinimumSystemVersion</key>
	<string>14.0</string>
	<key>NSHighResolutionCapable</key>
	<true/>
	<key>NSAppSleepDisabled</key>
	<true/>
	<key>NSMicrophoneUsageDescription</key>
	<string>VRChat uses the microphone for in-game voice chat.</string>
	<key>NSCameraUsageDescription</key>
	<string>VRChat may request camera access.</string>
</dict>
</plist>
EOF

ARGS_QUOTED=""
for a in "${DEFAULT_ARGS[@]}"; do
    printf -v q '%q' "$a"
    ARGS_QUOTED+=" $q"
done

printf -v ROOT_Q '%q' "$ROOT"
printf -v GAME_Q '%q' "$GAME_DIR"

cat > "$BUNDLE/Contents/Resources/launch.sh" <<EOF
#!/bin/bash
set -euo pipefail

export PATH="/usr/local/bin:/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin:\${PATH:-}"
export LANG="\${LANG:-en_US.UTF-8}"

ROOT=$ROOT_Q
GAME_DIR=$GAME_Q
LOG_DIR="\$ROOT/build/vrchat-logs"
PID_FILE="\$LOG_DIR/app-launcher.pid"
mkdir -p "\$LOG_DIR"

# Optional user overrides (e.g. VRCHAT_EXTRA_ARGS="--voice-processing --fps 144")
if [[ -f "\$HOME/.config/darwinhv-vrchat.env" ]]; then
    # shellcheck disable=SC1091
    source "\$HOME/.config/darwinhv-vrchat.env"
fi

# Single-instance guard: if already running, bring the wsd window to front.
if [[ -f "\$PID_FILE" ]]; then
    OLD_PID="\$(cat "\$PID_FILE" 2>/dev/null || true)"
    if [[ -n "\$OLD_PID" ]] && kill -0 "\$OLD_PID" 2>/dev/null; then
        WSD_PID="\$(pgrep -P "\$OLD_PID" -x wsd 2>/dev/null | head -n 1 || pgrep -x wsd 2>/dev/null | head -n 1 || true)"
        if [[ -n "\$WSD_PID" ]]; then
            osascript -e "tell application \"System Events\" to set frontmost of first process whose unix id is \$WSD_PID to true" >/dev/null 2>&1 || true
        fi
        exit 0
    fi
fi

echo "\$\$" > "\$PID_FILE"
trap 'rm -f "\$PID_FILE"' EXIT

LAUNCH_ARGS=($ARGS_QUOTED --log-dir "\$LOG_DIR")
if [[ -n "\${VRCHAT_EXTRA_ARGS:-}" ]]; then
    # shellcheck disable=SC2206
    EXTRA_SPLIT=(\$VRCHAT_EXTRA_ARGS)
    LAUNCH_ARGS+=("\${EXTRA_SPLIT[@]}")
fi

cd "\$ROOT"
set +e
"\$ROOT/scripts/launch-vrchat-x86.sh" "\$GAME_DIR" "\${LAUNCH_ARGS[@]}" >"\$LOG_DIR/app-launch.log" 2>&1
RC=\$?
set -e

if [[ "\$RC" -ne 0 ]]; then
    osascript -e "display alert \"VRChat 启动失败 (退出码 \$RC)\" message \"请查看日志：\$LOG_DIR/app-launch.log\" as critical" >/dev/null 2>&1 || true
fi
exit "\$RC"
EOF
chmod +x "$BUNDLE/Contents/Resources/launch.sh"

codesign --force --deep --sign - "$BUNDLE" >/dev/null 2>&1

mkdir -p "$(dirname "$DEST")"
rm -rf "$DEST"
mv "$BUNDLE" "$DEST"

LSREG="/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister"
if [[ -x "$LSREG" ]]; then
    "$LSREG" -f "$DEST" >/dev/null 2>&1 || true
fi
mdimport "$DEST" >/dev/null 2>&1 || true

echo "Installed: $DEST"
echo "  Repo:    $ROOT"
echo "  Game:    $GAME_DIR"
echo "  Args:   ${DEFAULT_ARGS[*]}"
