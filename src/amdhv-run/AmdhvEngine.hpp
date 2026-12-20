// SPDX-License-Identifier: MIT
#pragma once

#include "VmMem.hpp"
#include <Hypervisor/Hypervisor.h>
#include <lkd/lkd.h>

#include <atomic>
#include <cstdint>
#include <pthread.h>

namespace amdhv_run {

struct EngineOptions {
  bool trace = false;
  bool trace_signals = false;
};

struct GuestThread {
  lkd_task* task = nullptr;
  int32_t tid = 0;
  // While the task pthread waits, the selected worker owns the snapshot
  // exclusively. Kicks may arrive in either phase.
  pthread_t host_pthread = nullptr;
  std::atomic<int> active_vcpu{-1};
  std::atomic<bool> kick_requested{false};

  lkd_regs regs{};
  bool single_step = false;
  uint64_t xcr0 = 7;
  // DR4/5 alias DR6/7. Ring 3 cannot change the breakpoint addresses.
  uint64_t dr[8] = {0, 0, 0, 0, 0, 0, 0xffff0ff0, 0x400};
  // HVF needs room for the host XSAVE size. Linux sees 832 bytes.
  alignas(64) uint8_t fp_buf[4096] = {};

  // Fault metadata for FrameBuild
  uint64_t fault_err = 0;
  uint64_t fault_trapno = 0;
  uint64_t fault_addr = 0;
  int fault_signal = 0;

  // IA32 TLS descriptors (GDT entries 12..14)
  uint64_t tls_desc[3] = {};
  uint64_t tls_base[3] = {};
  uint32_t tls_limit[3] = {};

  // Per-thread state identity & adaptive scheduling hints.
  uint64_t uid = 0;
  uint64_t fp_gen = 1;
  uint64_t reg_gen = 1;
  void* last_worker = nullptr;
  bool last_slice_short = true;
  bool last_host_fast = false;
};

class Engine {
public:
  static Engine& Instance();

  bool Init(const EngineOptions& opt, uint64_t stack_top);
  VmMem& Mem() { return mem_; }
  const EngineOptions& Opt() const { return opt_; }
  uint64_t StackTop() const { return stack_top_; }
  bool VdsoEnabled() const { return vdso_enabled_; }

  GuestThread* CreateMainThread(lkd_task* task, uint64_t entry_rip, uint64_t initial_rsp);
  void RunThreadLoop(GuestThread* gt);

  static uint32_t GuestHwCap();
  static void FillGuestCpuid(uint32_t leaf, uint32_t subleaf, uint32_t out[4]);

private:
  Engine() = default;

  EngineOptions opt_{};
  VmMem mem_{};
  uint64_t stack_top_ = 0;
  bool vdso_enabled_ = true;
};

} // namespace amdhv_run
