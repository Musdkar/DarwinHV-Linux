# Repository Guidelines

## Project Structure

- `src/amdhv-run/` contains the macOS execution engine. Start with `AmdhvEngine.cpp` for scheduling and VM exits, `VmMem.cpp` for guest memory, and `LkdLoader.cpp` for ELF loading.
- `src/amdhv-run/tests/` holds Linux guest regressions and benchmarks. `prototype/` contains standalone HVF and Metal probes.
- `scripts/` contains build tools, launchers, and the x86-64 LKD patch. See [the engine design](docs/01-hvf-user-elf-design.md) and [launch guide](docs/06-vrchat-launch-blueprint.md).
- Keep clones in `upstream/`, toolchains in `.tools/`, Wine and game assets in `runtime/`, and generated output in `build/`. Git ignores these directories.

## Build, Test, and Run

Run from the repository root on x86-64 macOS with Apple Command Line Tools. Guest execution requires AMDHV and `kern.hv_support=1`. Stage the patched upstream sources before building.

- `scripts/build-lkd-wsd.sh --test` builds LKD, wsd, and wsdctl and runs LKD unit tests.
- `make -C src/amdhv-run` builds and signs `build/amdhv-run`.
- `scripts/build-neptune-dxmt.sh` stages the graphics backend in `build/graphics/`.
- `scripts/bench-vcpu-pool.sh` measures syscall latency and futex round trips.

With Wine and VRChat staged, launch locally with

```bash
scripts/launch-vrchat-x86.sh "$PWD/runtime/VRChat" \
  --metalfx --render-percent 75 --log-dir build/vrchat-logs
```

## Coding Style

Use C++20 and GNU C11. Indent engine code with two spaces and guest tests with four. Use PascalCase for C++ types and methods, snake_case for variables and C helpers, and `kPascalCase` for constants. Match surrounding formatting and resolve Clang warnings. No repository-wide formatter is configured.

Keep each HVF vCPU on its creating worker. Return blocking syscalls and ptrace stops to the guest task’s pthread.

## Testing Guidelines

Name guest regressions `*_test.c` and register them in `scripts/test-vcpu-pool.sh`. Run that script with Docker available for the static pthread build. It tests one and 16 workers. The full suite needs two free VM slots. `--single-vm` skips fork and ptrace.

## Commits and Pull Requests

The repository has no commit history yet. Prefer imperative subjects such as `Reduce vCPU handoff latency`. Describe the change, link relevant issues, and list tests run or skipped. For performance changes, report before-and-after measurements at matching settings. Redact account and room identifiers from shared logs.
