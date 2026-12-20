// SPDX-License-Identifier: MIT
// Guest Ring-3 vDSO (linux-vdso.so.1) builder and host [vvar] timebase updater.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace amdhv_run {

// Layout shared read-only with the guest at [vvar] = vdso_gva - 0x1000.
// Offsets are matched by VdsoCode.S (enforced by static_assert below).
// Atomic fields prevent C++ data races and store tearing under the seqlock.
struct alignas(64) VdsoData {
  std::atomic<uint32_t> seq{0};                 // +0x00: seqlock (odd = updating, even = stable)
  std::atomic<uint32_t> shift{0};               // +0x04: XNU nanotime shift
  std::atomic<uint64_t> tsc_base{0};            // +0x08: XNU nanotime tsc_base
  std::atomic<uint64_t> ns_base{0};             // +0x10: XNU nanotime ns_base
  std::atomic<uint64_t> scale{0};               // +0x18: XNU nanotime scale (32.32 fixed-point)
  std::atomic<int64_t>  realtime_offset_ns{0};  // +0x20: CLOCK_REALTIME - CLOCK_UPTIME_RAW
  std::atomic<int64_t>  boottime_offset_ns{0};  // +0x28: CLOCK_MONOTONIC_RAW - CLOCK_UPTIME_RAW
  std::atomic<uint32_t> fallback_only{1};       // +0x30: nonzero -> fall back to SYSCALL
  uint32_t pad = 0;                             // +0x34
  std::atomic<uint64_t> mono_res_ns{1};         // +0x38: CLOCK_MONOTONIC resolution (ns)
  std::atomic<uint64_t> real_res_ns{1000};      // +0x40: CLOCK_REALTIME resolution (ns)
};

static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<int64_t>::is_always_lock_free);
static_assert(offsetof(VdsoData, seq) == 0x00);
static_assert(offsetof(VdsoData, shift) == 0x04);
static_assert(offsetof(VdsoData, tsc_base) == 0x08);
static_assert(offsetof(VdsoData, ns_base) == 0x10);
static_assert(offsetof(VdsoData, scale) == 0x18);
static_assert(offsetof(VdsoData, realtime_offset_ns) == 0x20);
static_assert(offsetof(VdsoData, boottime_offset_ns) == 0x28);
static_assert(offsetof(VdsoData, fallback_only) == 0x30);
static_assert(offsetof(VdsoData, mono_res_ns) == 0x38);
static_assert(offsetof(VdsoData, real_res_ns) == 0x40);
static_assert(sizeof(VdsoData) <= 4096);

constexpr uint64_t kVdsoPageBytes = 4096;
constexpr uint64_t kVdsoCodeOffset = 0x800;

// Returns a pointer to the immutable 4096-byte linux-vdso.so.1 ELF64 image.
const uint8_t* GetVdsoElfImage();

// Initialize or refresh the host-owned [vvar] page. Force refreshes clocks
// immediately (startup, exec, fork child); non-forced refreshes at most every 50 ms.
void SyncVdsoData(VdsoData* vvar, bool force);

// Reset per-process sync throttle state after fork() in the child.
void ResetVdsoSyncAfterFork();

} // namespace amdhv_run
