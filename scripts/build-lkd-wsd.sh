#!/bin/bash
# Build native x86_64 macOS liblkd.a, wsd, and wsdctl from upstream/voile-lkd using Apple CLT clang only.
# Usage:
#   ./scripts/build-lkd-wsd.sh          # build build/liblkd.a, build/wsd, build/wsdctl
#   ./scripts/build-lkd-wsd.sh --test   # also build & run all lkd/tests/test_*.c unit tests
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
UP="$ROOT/upstream/voile-lkd"
BUILD="$ROOT/build"
OBJ="$BUILD/obj/lkd"
TEST_OBJ="$BUILD/obj/lkd-tests"
TEST_BIN="$BUILD/lkd-tests"
ARCH="${ARCH:-x86_64}"
OPT="${OPT:--O3}"

RUN_TESTS=0
for arg in "$@"; do
  case "$arg" in
    --test) RUN_TESTS=1 ;;
    -h|--help)
      echo "usage: $0 [--test]"
      exit 0
      ;;
    *)
      echo "unknown option: $arg" >&2
      exit 2
      ;;
  esac
done

mkdir -p "$BUILD" "$OBJ"

LKD_CFLAGS=(
  -arch "$ARCH"
  -std=gnu11
  "$OPT"
  -fno-omit-frame-pointer
  -D_DARWIN_C_SOURCE
  -Wall -Wextra -Wno-unused-parameter
  -Werror=implicit-function-declaration
  -Werror=incompatible-pointer-types
  -Werror=int-conversion
  -I"$UP/lkd/include"
  -I"$UP/lkd/src/include"
)

echo "[build-lkd-wsd] Compiling liblkd.a ($ARCH $OPT)..."
NEWEST_HDR="$(find "$UP/lkd/include" "$UP/lkd/src" -name '*.h' -print0 | xargs -0 ls -t | head -n 1)"
OBJS=()
while IFS= read -r src; do
  rel="${src#$UP/lkd/src/}"
  out="$OBJ/${rel//\//_}.o"
  OBJS+=("$out")
  if [ ! -f "$out" ] || [ "$src" -nt "$out" ] || [ "$NEWEST_HDR" -nt "$out" ]; then
    clang "${LKD_CFLAGS[@]}" -c "$src" -o "$out"
  fi
done < <(find "$UP/lkd/src" -name '*.c' | sort)

# Also compile DarwinCpuClock.c (x86_64 sysctlbyname implementation) into liblkd.a or obj for convenience
CPU_CLK_OBJ="$OBJ/fexdarwin_DarwinCpuClock.c.o"
clang -arch "$ARCH" -std=gnu11 "$OPT" -Wall -Wextra -c "$UP/fexdarwin/src/DarwinCpuClock.c" -o "$CPU_CLK_OBJ"

rm -f "$BUILD/liblkd.a"
libtool -static -o "$BUILD/liblkd.a" "${OBJS[@]}"
echo "[build-lkd-wsd] Built $BUILD/liblkd.a (${#OBJS[@]} object files)"

echo "[build-lkd-wsd] Compiling wsd ($ARCH $OPT)..."
clang -arch "$ARCH" -fobjc-arc "$OPT" -Wall -Wno-deprecated-declarations \
  -o "$BUILD/wsd" "$UP/wsd/wsd.m" \
  -framework Cocoa -framework Metal -framework MetalFX -framework QuartzCore \
  -framework IOSurface -framework Carbon -framework AudioToolbox -framework CoreAudio -framework IOKit
codesign -s - -f "$BUILD/wsd" >/dev/null 2>&1
echo "[build-lkd-wsd] Built $BUILD/wsd"

echo "[build-lkd-wsd] Compiling wsdctl ($ARCH $OPT)..."
clang -arch "$ARCH" "$OPT" -Wall -o "$BUILD/wsdctl" "$UP/wsd/wsdctl.c"
codesign -s - -f "$BUILD/wsdctl" >/dev/null 2>&1
echo "[build-lkd-wsd] Built $BUILD/wsdctl"

if [ "$RUN_TESTS" -eq 1 ]; then
  echo "[build-lkd-wsd] Building LKD unit tests..."
  mkdir -p "$TEST_OBJ" "$TEST_BIN"
  SUP_OBJS=()
  while IFS= read -r src; do
    rel="${src#$UP/lkd/tests/support/}"
    out="$TEST_OBJ/sup_${rel//\//_}.o"
    SUP_OBJS+=("$out")
    clang "${LKD_CFLAGS[@]}" -I"$UP/lkd/tests" -I"$UP/lkd/tests/support" -c "$src" -o "$out"
  done < <(find "$UP/lkd/tests/support" -name '*.c' | sort)
  rm -f "$BUILD/liblkdtest.a"
  libtool -static -o "$BUILD/liblkdtest.a" "${SUP_OBJS[@]}"

  TESTS=()
  while IFS= read -r src; do
    name="$(basename "$src" .c)"
    bin="$TEST_BIN/$name"
    TESTS+=("$bin")
    clang "${LKD_CFLAGS[@]}" -Wno-unused-function -I"$UP/lkd/tests" -I"$UP/lkd/tests/support" \
      "$src" "$CPU_CLK_OBJ" "$BUILD/liblkdtest.a" "-Wl,-force_load,$BUILD/liblkd.a" \
      -framework IOKit -o "$bin"
  done < <(find "$UP/lkd/tests" -maxdepth 1 -name 'test_*.c' | sort)

  echo "[build-lkd-wsd] Running ${#TESTS[@]} LKD test binaries..."
  pass=0
  fail=0
  failed_names=()
  for bin in "${TESTS[@]}"; do
    name="$(basename "$bin")"
    if MallocNanoZone=0 "$UP/lkd/tools/runtest.sh" 30 "$bin" >"$TEST_BIN/$name.log" 2>&1; then
      pass=$((pass + 1))
      printf "  PASS  %s\n" "$name"
    else
      rc=$?
      fail=$((fail + 1))
      failed_names+=("$name(rc=$rc)")
      printf "  FAIL  %s (rc=%d)\n" "$name" "$rc"
      tail -n 20 "$TEST_BIN/$name.log" | sed 's/^/        /'
    fi
  done
  echo "[build-lkd-wsd] Tests: pass=$pass fail=$fail total=$((pass + fail))"
  if [ "$fail" -ne 0 ]; then
    echo "[build-lkd-wsd] Failed tests: ${failed_names[*]}" >&2
    exit 1
  fi
fi
