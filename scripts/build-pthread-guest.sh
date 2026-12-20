#!/bin/bash
# Build one static Linux guest with the shared Alpine toolchain.
set -euo pipefail
cd "$(dirname "$0")/.."
test_name=${1:?expected a guest test name}
mkdir -p build/tests
image=amdhv-pthread-test:local
if ! docker image inspect "$image" >/dev/null 2>&1; then
    docker build -t "$image" - <<'DOCKERFILE'
FROM alpine:latest
RUN apk add --no-cache gcc musl-dev linux-headers
DOCKERFILE
fi
docker run --rm --network none -i "$image" sh -ec \
    'gcc -std=gnu11 -O2 -Wall -Wextra -Werror -mavx -static -pthread -x c - -o /tmp/test; cat /tmp/test' \
    <"src/amdhv-run/tests/$test_name.c" >"build/tests/$test_name.elf"
chmod +x "build/tests/$test_name.elf"
