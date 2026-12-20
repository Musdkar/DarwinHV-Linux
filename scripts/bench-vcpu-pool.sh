#!/bin/bash
# Usage: scripts/bench-vcpu-pool.sh [path/to/runner ...]
set -euo pipefail
cd "$(dirname "$0")/.."
if [ "$#" -eq 0 ]; then
    make -C src/amdhv-run
    set -- "$PWD/build/amdhv-run"
fi
scripts/build-pthread-guest.sh pool_bench
for runner do
    echo "==> $runner"
    upstream/voile-lkd/lkd/tools/runtest.sh 45 "$runner" --root "$PWD/build/tests" --root-ro -- /pool_bench.elf
done
