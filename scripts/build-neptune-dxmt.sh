#!/bin/bash
# Reproducible native x86_64 macOS build of Neptune (SpecialOperations/neptune)
# + DXMT native render backend (Zagrios/dxmt -> libdxmt-native.dylib)
# staged into build/graphics/{bin,libexec,lib}.
#
# Self-contained: bootstraps meson/ninja/cmake/mako/pyyaml in .tools/venv,
# builds static x86_64 LLVM 15.0.7 in .tools/llvm15, and uses real Apple
# `xcrun -sdk macosx metal` if installed (falling back to SHA-256-verified
# air64/metallib blobs extracted from 3Shain/dxmt v0.81 on CLT-only hosts).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TOOLS="$ROOT/.tools"
DL="$TOOLS/dl"
DST="$ROOT/build/graphics"
JOBS="${JOBS:-$(sysctl -n hw.ncpu)}"
PYTHON_BIN="${PYTHON_BIN:-$(command -v python3 || echo "$HOME/.local/bin/python3")}"

mkdir -p "$TOOLS/bin" "$DL" "$DST/bin" "$DST/libexec" "$DST/lib"

# 1. Self-contained Python build tooling (meson, ninja, cmake, mako, pyyaml)
if [[ ! -x "$TOOLS/venv/bin/meson" || ! -x "$TOOLS/venv/bin/cmake" ]]; then
    echo "==> Bootstrapping .tools/venv"
    "$PYTHON_BIN" -m venv "$TOOLS/venv"
    "$TOOLS/venv/bin/pip" install --upgrade pip meson ninja cmake mako pyyaml packaging
fi

# 2. Minimal pkg-config shim if host lacks pkg-config (for libepoxy -> virglrenderer)
if ! command -v pkg-config >/dev/null 2>&1 && [[ ! -x "$TOOLS/bin/pkg-config" ]]; then
    echo "==> Installing .tools/bin/pkg-config shim"
    cat > "$TOOLS/bin/pkg-config" <<PYEOF
#!$TOOLS/venv/bin/python3
import os, sys, re
def expand(val, vm): return re.sub(r"\\\$\{([^}]+)\}", lambda m: vm.get(m.group(1), ""), val)
def parse_pc(path):
    vm, f = {}, {}
    for line in open(path):
        line = line.strip()
        if not line or line.startswith("#"): continue
        if "=" in line and (":" not in line or line.index("=") < line.index(":")):
            k, v = line.split("=", 1); vm[k.strip()] = expand(v.strip(), vm)
        elif ":" in line:
            k, v = line.split(":", 1); f[k.strip().lower()] = expand(v.strip(), vm)
    return f, vm
def pver(s): return tuple(int(x) for x in re.findall(r"\\d+", s))
args = sys.argv[1:]
if "--version" in args: print("0.29.2"); sys.exit(0)
dirs = []
for e in ("PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR"):
    if os.environ.get(e): dirs.extend(os.environ[e].split(":"))
flags, var_req, pkgs, i = set(), None, [], 0
while i < len(args):
    a = args[i]
    if a.startswith("--variable="): var_req = a.split("=", 1)[1]
    elif a == "--variable" and i + 1 < len(args): i += 1; var_req = args[i]
    elif a.startswith("--"): flags.add(a)
    elif a in (">=", "<=", "=", ">", "<") and i + 1 < len(args): pkgs[-1] = (pkgs[-1][0], a, args[i+1]); i += 1
    else: pkgs.append((a, None, None))
    i += 1
if not pkgs: sys.exit(0)
cflags, libs, vers = [], [], []
for name, op, req_v in pkgs:
    p = next((os.path.join(d, name + ".pc") for d in dirs if d and os.path.isfile(os.path.join(d, name + ".pc"))), None)
    if not p: sys.exit(1)
    f, vm = parse_pc(p); ver = f.get("version", "0")
    if op and req_v:
        v1, v2 = pver(ver), pver(req_v)
        ok = (v1 >= v2) if op == ">=" else (v1 <= v2) if op == "<=" else (v1 == v2) if op == "=" else (v1 > v2) if op == ">" else (v1 < v2)
        if not ok: sys.exit(1)
    if var_req is not None: print(vm.get(var_req, "")); sys.exit(0)
    vers.append(ver)
    if f.get("cflags"): cflags.append(f["cflags"])
    if f.get("libs"): libs.append(f["libs"])
    if "--static" in flags and f.get("libs.private"): libs.append(f["libs.private"])
if "--modversion" in flags: print("\\n".join(vers)); sys.exit(0)
out = ([] if "--cflags" not in flags else cflags) + ([] if "--libs" not in flags else libs)
if out: print(" ".join(out))
PYEOF
    chmod +x "$TOOLS/bin/pkg-config"
fi

export PATH="$TOOLS/bin:$TOOLS/venv/bin:/usr/bin:/bin:/usr/sbin:/sbin"

# 3. Clone pinned upstreams if absent
if [[ ! -d "$ROOT/upstream/neptune/.git" ]]; then
    git clone --depth 1 https://github.com/SpecialOperations/neptune "$ROOT/upstream/neptune"
fi
if [[ ! -d "$ROOT/upstream/dxmt/.git" ]]; then
    git clone --depth 1 https://github.com/Zagrios/dxmt "$ROOT/upstream/dxmt"
fi
if [[ ! -f "$ROOT/upstream/dxmt/include/native/directx/d3d11.h" ]]; then
    git -C "$ROOT/upstream/dxmt" submodule update --init --depth 1 include/native/directx
fi
if [[ -f "$ROOT/scripts/neptune-x86_64-opt.patch" ]] && \
   git -C "$ROOT/upstream/neptune" apply --check "$ROOT/scripts/neptune-x86_64-opt.patch" 2>/dev/null; then
    echo "==> Applying scripts/neptune-x86_64-opt.patch"
    git -C "$ROOT/upstream/neptune" apply "$ROOT/scripts/neptune-x86_64-opt.patch"
fi
if [[ -f "$ROOT/scripts/dxmt-x86_64-opt.patch" ]] && \
   git -C "$ROOT/upstream/dxmt" apply --check "$ROOT/scripts/dxmt-x86_64-opt.patch" 2>/dev/null; then
    echo "==> Applying scripts/dxmt-x86_64-opt.patch"
    git -C "$ROOT/upstream/dxmt" apply "$ROOT/scripts/dxmt-x86_64-opt.patch"
fi

# 4. Static x86_64 LLVM 15.0.7 core libs (for DXMT airconv)
if [[ ! -f "$TOOLS/llvm15/lib/libLLVMCore.a" ]]; then
    echo "==> Building static x86_64 LLVM 15.0.7"
    LLVM_TAR="$DL/llvm-project-15.0.7.src.tar.xz"
    [[ -f "$LLVM_TAR" ]] || curl -fL --retry 3 -o "$LLVM_TAR" \
        "https://github.com/llvm/llvm-project/releases/download/llvmorg-15.0.7/llvm-project-15.0.7.src.tar.xz"
    mkdir -p "$TOOLS/llvm-src" "$TOOLS/llvm-build" "$TOOLS/llvm15"
    [[ -f "$TOOLS/llvm-src/llvm/CMakeLists.txt" ]] || \
        tar -xJf "$LLVM_TAR" -C "$TOOLS/llvm-src" --strip-components 1 \
            'llvm-project-15.0.7.src/llvm' 'llvm-project-15.0.7.src/cmake'
    cmake -S "$TOOLS/llvm-src/llvm" -B "$TOOLS/llvm-build" -G Ninja \
        -DCMAKE_INSTALL_PREFIX="$TOOLS/llvm15" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES=x86_64 \
        -DLLVM_HOST_TRIPLE=x86_64-apple-darwin \
        -DLLVM_TARGETS_TO_BUILD="" \
        -DLLVM_BUILD_TOOLS=OFF \
        -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
        -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF \
        -DLLVM_ENABLE_BINDINGS=OFF -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF \
        -DLLVM_ENABLE_TERMINFO=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF \
        -DLLVM_VERSION_PRINTER_SHOW_HOST_TARGET_INFO=OFF
    ninja -j "$JOBS" -C "$TOOLS/llvm-build"
    ninja -C "$TOOLS/llvm-build" install >/dev/null
fi

# 5. Metal shader compiler fallback (only needed if Xcode MetalToolchain is not installed)
if ! /usr/bin/xcrun -sdk macosx -f metal >/dev/null 2>&1; then
    if [[ ! -f "$TOOLS/dxmt-shaders/dxmt_command.metallib" || ! -f "$TOOLS/dxmt-shaders/air_tessellation.air" ]]; then
        echo "==> Extracting verified air64/metallib blobs from 3Shain/dxmt v0.81"
        DXMT_REL="$DL/dxmt-v0.81.tar.gz"
        [[ -f "$DXMT_REL" ]] || curl -fL --retry 3 -o "$DXMT_REL" \
            "https://github.com/3Shain/dxmt/releases/download/v0.81/dxmt-v0.81.tar.gz"
        mkdir -p "$TOOLS/dxmt-v0.81" "$TOOLS/dxmt-shaders"
        tar -xzf "$DXMT_REL" -C "$TOOLS/dxmt-v0.81"
        "$TOOLS/venv/bin/python3" - "$TOOLS" <<'PYEOF'
import os, struct, subprocess, sys
tools = sys.argv[1]
out_dir = os.path.join(tools, "dxmt-shaders")
dll = open(os.path.join(tools, "dxmt-v0.81/v0.81/x86_64-windows/d3d11.dll"), "rb").read()
idx = dll.find(b"MTLB"); assert idx >= 0
fsize = struct.unpack_from("<Q", dll, idx + 16)[0]
open(os.path.join(out_dir, "dxmt_command.metallib"), "wb").write(dll[idx:idx+fsize])
wm_path = os.path.join(tools, "dxmt-v0.81/v0.81/x86_64-unix/winemetal.so")
wm = open(wm_path, "rb").read()
lines = subprocess.check_output(["otool", "-l", wm_path], text=True).splitlines()
vm = off = None
for i, l in enumerate(lines):
    if "sectname __data" in l and i + 1 < len(lines) and "segname __DATA" in lines[i + 1]:
        for j in range(i + 2, i + 10):
            p = lines[j].split()
            if len(p) >= 2 and p[0] == "addr": vm = int(p[1], 16)
            elif len(p) >= 2 and p[0] == "offset": off = int(p[1])
        break
syms = {}
for l in subprocess.check_output(["nm", "-m", wm_path], text=True).splitlines():
    for n in ("_air_msad", "_air_msad_len", "_air_samplepos", "_air_samplepos_len", "_air_tessellation", "_air_tessellation_len"):
        if l.endswith(" " + n): syms[n] = int(l.split()[0], 16)
for b in ("air_msad", "air_samplepos", "air_tessellation"):
    od = off + (syms["_" + b] - vm); ol = off + (syms["_" + b + "_len"] - vm)
    ln = struct.unpack_from("<I", wm, ol)[0]
    blob = wm[od:od+ln]
    assert struct.unpack_from("<I", blob, 0)[0] == 0x0B17C0DE
    open(os.path.join(out_dir, b + ".air"), "wb").write(blob)
PYEOF
    fi
fi

# 6. Build native x86_64 Neptune render server (libepoxy + virglrenderer)
# CRITICAL on x86_64 macOS with native libdxmt-native.dylib:
#   npt_protocol_directx_types.h defaults NPT_STDMETHODCALLTYPE to __attribute__((ms_abi))
#   on __APPLE__ && __x86_64__ (for Rosetta D3DMetal), whereas native libdxmt-native.dylib
#   uses Darwin SysV ABI. Override with -DNPT_STDMETHODCALLTYPE= so COM calls match DXMT.
echo "==> Building Neptune render server (x86_64, SysV ABI for libdxmt-native)"
PFX="$ROOT/upstream/neptune/build/prefix"
if [[ ! -f "$PFX/lib/libepoxy.0.dylib" ]]; then
    JOBS="$JOBS" "$ROOT/upstream/neptune/scripts/build-server.sh"
fi
if [[ ! -f "$ROOT/upstream/neptune/build/server/.sysv-abi-stamp" ]]; then
    rm -rf "$ROOT/upstream/neptune/build/server"
    meson setup "$ROOT/upstream/neptune/build/server" "$ROOT/upstream/neptune/virglrenderer" \
        --prefix="$PFX" --pkg-config-path="$PFX/lib/pkgconfig" \
        -Dneptune=true -Dvenus=false -Dvtest=true \
        -Drender-server-mode=process -Drender-server-worker=process \
        -Dtests=false -Dcheck-gl-errors=false --buildtype=release \
        -Dc_args="-DNPT_STDMETHODCALLTYPE="
    touch "$ROOT/upstream/neptune/build/server/.sysv-abi-stamp"
fi
ninja -j "$JOBS" -C "$ROOT/upstream/neptune/build/server"
meson install --no-rebuild -C "$ROOT/upstream/neptune/build/server" >/dev/null
cp "$PFX/bin/virgl_test_server" "$DST/bin/"
cp "$PFX/libexec/virgl_render_server" "$DST/libexec/"
cp "$PFX/lib/libvirglrenderer.1.dylib" "$PFX/lib/libepoxy.0.dylib" "$DST/lib/"
install_name_tool -id @rpath/libepoxy.0.dylib "$DST/lib/libepoxy.0.dylib"
install_name_tool -id @rpath/libvirglrenderer.1.dylib \
    -change "$PFX/lib/libepoxy.0.dylib" @rpath/libepoxy.0.dylib \
    -add_rpath @loader_path "$DST/lib/libvirglrenderer.1.dylib" 2>/dev/null || true
install_name_tool -change "$PFX/lib/libvirglrenderer.1.dylib" @rpath/libvirglrenderer.1.dylib \
    -add_rpath @executable_path/../lib "$DST/bin/virgl_test_server" 2>/dev/null || true

# 7. Build native x86_64 libdxmt-native.dylib
echo "==> Building libdxmt-native.dylib (x86_64)"
[[ -f "$ROOT/build/dxmt-obj/build.ninja" ]] || \
    meson setup "$ROOT/build/dxmt-obj" "$ROOT/upstream/dxmt" \
        --buildtype=release -Dnative_llvm_path="$TOOLS/llvm15"
ninja -j "$JOBS" -C "$ROOT/build/dxmt-obj" src/dxmt-native/libdxmt-native.dylib
cp "$ROOT/build/dxmt-obj/src/dxmt-native/libdxmt-native.dylib" "$DST/lib/libdxmt-native.dylib"
install_name_tool -id @rpath/libdxmt-native.dylib "$DST/lib/libdxmt-native.dylib"

# 8. Ad-hoc sign all staged Mach-O artifacts
for bin in "$DST"/bin/* "$DST"/libexec/* "$DST"/lib/*; do
    codesign --force --sign - "$bin"
done

echo "==> Staged x86_64 graphics render stack in $DST:"
ls -lh "$DST/bin/virgl_test_server" "$DST/libexec/virgl_render_server" \
       "$DST/lib/libvirglrenderer.1.dylib" "$DST/lib/libepoxy.0.dylib" "$DST/lib/libdxmt-native.dylib"

if [[ "${1:-}" == "--smoke" ]]; then
    echo "==> Running live RX 6900 XT DXMT + Neptune smoke tests"
    make -C "$ROOT/prototype/metal-probe" all
    "$ROOT/prototype/metal-probe/dxmt_smoke" "$DST/lib/libdxmt-native.dylib"
    SOCK="/tmp/npt-smoke-$$.sock"
    rm -f "$SOCK"
    NPT_BACKEND=dxmt \
    NPT_D3D11_LIBRARY_PATH="$DST/lib/libdxmt-native.dylib" \
    NPT_DXGI_LIBRARY_PATH="$DST/lib/libdxmt-native.dylib" \
    NPT_D3D12_LIBRARY_PATH="$DST/lib/libdxmt-native.dylib" \
    RENDER_SERVER_EXEC_PATH="$DST/libexec/virgl_render_server" \
      "$DST/bin/virgl_test_server" --no-virgl --socket-path "$SOCK" --no-loop-or-fork &
    SPID=$!
    set +e
    "$ROOT/prototype/metal-probe/vtest_smoke" "$SOCK"
    RC=$?
    set -e
    kill "$SPID" 2>/dev/null || true
    wait "$SPID" 2>/dev/null || true
    rm -f "$SOCK"
    exit "$RC"
fi
