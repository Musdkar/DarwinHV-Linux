// SPDX-License-Identifier: MIT
// AMDHV guest physical memory (NPT) & 1 GiB identity huge-page CR3 manager.
//
// Uses GPA == GVA across the entire Linux x86-64 user address space [0, ~127 TiB):
//   - Guest CR3 maps each active 512 GiB PML4 slot with 1 GiB identity huge pages (P|RW|US|PS).
//   - Per-page R/W/X permissions and isolation are enforced exclusively by AMDHV NPT
//     via hv_vm_map / hv_vm_protect / hv_vm_unmap backed by liblkd's zero-copy host window
//     (HVA = lkd_guest_base + gva).
//   - NPT entries are populated lazily on VMX_REASON_EPT_VIOLATION (using lkd_mm_find)
//     and eagerly unmapped/protected via liblkd mm shadow hooks.
#pragma once

#include "Vdso.hpp"
#include <Hypervisor/Hypervisor.h>
#include <lkd/lkd.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>

namespace amdhv_run {

// System GPA block at top of 47-bit canonical space (above lkd_mm_window_size(), never handed to guest VMAs).
constexpr uint64_t kSysGpaBase   = 0x0000'7F80'0000'0000ULL;
constexpr uint64_t kSysMemBytes  = 2ULL * 1024 * 1024; // 2 MiB: GDT, TSS, PML4, up to 256 PDPTs + GDT PT
constexpr uint64_t kGdtGpa       = kSysGpaBase + 0x0000ULL;
constexpr uint64_t kTssGpa       = kSysGpaBase + 0x1000ULL;
constexpr uint64_t kPml4Gpa      = kSysGpaBase + 0x2000ULL;
constexpr uint64_t kGdtPdptGpa   = kSysGpaBase + 0x3000ULL;
constexpr uint64_t kGdtPdGpa     = kSysGpaBase + 0x4000ULL;
constexpr uint64_t kGdtPtGpa     = kSysGpaBase + 0x5000ULL;
constexpr uint64_t kPdptPoolBase = kSysGpaBase + 0x6000ULL;
constexpr uint64_t kGuestPageSz  = 0x1000ULL;

// Exact Linux x86-64 user segment selectors
constexpr uint16_t kLinuxUserCs32 = 0x23;
constexpr uint16_t kLinuxUserDs   = 0x2B;
constexpr uint16_t kLinuxUserCs64 = 0x33;
constexpr uint16_t kLinuxTssSel   = 0x40;

enum class FaultResult {
  MappedOk,
  MapErr, // no VMA -> SIGSEGV (SEGV_MAPERR)
  AccErr, // permission denied -> SIGSEGV (SEGV_ACCERR)
};

class VmMem {
public:
  VmMem() = default;
  ~VmMem();

  // Create hv_vm_t and map the system GDT/TSS/CR3 region.
  bool Init();
  // Lazily create hv_vm_t and map sys_mem_ when first needed (e.g. after fork()).
  hv_return_t EnsureVmCreated();
  void Shutdown(); // after the pool has retired its vCPUs

  // Lazy NPT fault handler: queries lkd_mm_find(t->mm, fault_gva) and maps a chunk into NPT.
  FaultResult HandleEptViolation(lkd_task* t, uint64_t fault_gva, bool is_write, bool is_exec);

  // Eager shadow sync hooks called by liblkd mm when VMAs change.
  void OnMap(uint64_t gva, void* hva, uint64_t len, uint32_t prot);
  void OnProtect(uint64_t gva, uint64_t len, uint32_t prot);
  void OnUnmap(uint64_t gva, uint64_t len);

  // Unmap all guest user NPT mappings (used on execve teardown and before fork() for XNU CoW safety).
  void UnmapAllGuest();

  // Called after all workers have stopped entering the VM.
  bool ResetAfterForkChild();

  // Each worker owns a private 128-byte GDT within the supervisor GDT page.
  void LoadTls(unsigned slot, const uint64_t (&desc)[3]);

  // Host-writable [vvar] backing page mapped read-only at vvar_gva in guest NPT.
  VdsoData* VvarPage() const { return vvar_page_; }
  void SetVvarGva(uint64_t gva);
  uint64_t VvarGva() const { return vvar_gva_.load(std::memory_order_relaxed); }

  uint64_t Cr3() const { return kPml4Gpa; }
  uint64_t GdtBase(unsigned slot) const { return kGdtGpa + slot * 128; }
  uint16_t GdtLimit() const { return 0x7F; } // 16 entries (0..15)
  uint64_t TssBase() const { return kTssGpa; }

  static hv_memory_flags_t ProtToHvFlags(uint32_t lx_prot);

private:
  struct NptRegion {
    uint64_t len;
    hv_memory_flags_t flags;
  };

  void InitSystemMemory();
  void EnsureIdentityPml4SlotLocked(uint64_t gva);
  void UnmapRangeLocked(uint64_t start, uint64_t end);
  void ProtectRangeLocked(uint64_t start, uint64_t end, hv_memory_flags_t new_flags);
  bool ReclaimMappingsLocked();

  std::mutex lock_;
  uint8_t* sys_mem_ = nullptr;
  VdsoData* vvar_page_ = nullptr;
  std::atomic<uint64_t> vvar_gva_{0};
  uint64_t next_pdpt_off_ = 0;
  bool pml4_ready_[256] = {};
  std::atomic<uint64_t> vma_generation_{0};
  uint64_t reclaim_cursor_ = 0;
  std::map<uint64_t, NptRegion> npt_map_; // sorted, non-overlapping [start, start+len)
  std::atomic<size_t> npt_count_{0};
  std::atomic<bool> vm_created_{false};
};

} // namespace amdhv_run
