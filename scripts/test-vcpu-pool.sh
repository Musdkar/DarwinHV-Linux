#!/bin/bash
# Build and run Linux guest regressions on x86-64 macOS with AMDHV.
set -euo pipefail
cd "$(dirname "$0")/.."
case "${1:-}" in
    "") tests=(pthread_futex_test thread_pool_test vdso_test short_wait_test jitter_stability_test eac_ptrace_test) ;;
    --single-vm)
        echo "Single-VM mode skips fork and ptrace"
        tests=(pthread_futex_test thread_pool_test vdso_test short_wait_test jitter_stability_test) ;;
    *) echo "Usage: $0 [--single-vm]" >&2; exit 2 ;;
esac
make -C src/amdhv-run
mkdir -p build/tests
ulimit -Sn 65536 2>/dev/null || true

for test in thread_pool_test eac_ptrace_test vdso_test short_wait_test jitter_stability_test; do
    clang -target x86_64-unknown-linux-elf -O2 -Wall -Wextra -ffreestanding \
        -fno-pic -fno-pie -mcmodel=small -fno-stack-protector \
        -fno-asynchronous-unwind-tables -mno-red-zone \
        -c "src/amdhv-run/tests/$test.c" -o "build/tests/$test.o"
    python3 prototype/hvf-linux-exec/guest/mkelf.py "build/tests/$test.o" "build/tests/$test.elf"
done

scripts/build-pthread-guest.sh pthread_futex_test

for workers in 1 16; do
    for test in "${tests[@]}"; do
        echo "==> $test (AMDHV_VCPUS=$workers)"
        AMDHV_VCPUS=$workers upstream/voile-lkd/lkd/tools/runtest.sh 45 \
            "$PWD/build/amdhv-run" --root "$PWD/build/tests" --root-ro -- "/$test.elf" "$@"
    done
done
