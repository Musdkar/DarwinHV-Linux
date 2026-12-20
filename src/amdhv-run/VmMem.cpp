// SPDX-License-Identifier: MIT
#include "VmMem.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>
#include <sys/mman.h>
#include <unistd.h>

namespace amdhv_run {
namespace {

constexpr uint64_t PTE_P  = 1ULL << 0;
constexpr uint64_t PTE_RW = 1ULL << 1;
constexpr uint64_t PTE_US = 1ULL << 2;
constexpr uint64_t PTE_PS = 1ULL << 7;
constexpr uint64_t PTE_NX = 1ULL << 63;

// AMDHV charges a descriptor per registration of up to 2 MiB. At 64 KiB
// the 32768 descriptor budget runs out at just 2 GiB, earlier with holes.
// Never span a VMA, a permission boundary, or another registration.
constexpr uint64_t kLazyChunkBytes = 2ULL << 20;

// Retry transient VM-slot saturation (HV_NO_RESOURCES / 0xfae94005) during
// short-lived helper spawn bursts at Wine/game startup.
hv_return_t CreateVmWithRetry() {
  hv_return_t r = hv_vm_create(HV_VM_DEFAULT);
  for (int attempt = 0; r == HV_NO_RESOURCES && attempt < 25; ++attempt) {
    usleep(10'000);
    r = hv_vm_create(HV_VM_DEFAULT);
  }
  return r;
}

} // namespace

VmMem::~VmMem() {
  Shutdown();
  if (sys_mem_) {
    munmap(sys_mem_, kSysMemBytes);
    sys_mem_ = nullptr;
  }
  if (vvar_page_) {
    munmap(vvar_page_, kGuestPageSz);
    vvar_page_ = nullptr;
  }
}

void VmMem::Shutdown() {
  if (vm_created_.load(std::memory_order_acquire)) {
    UnmapAllGuest();
    hv_vm_unmap(kSysGpaBase, kSysMemBytes);
    const auto rc = hv_vm_destroy();
    if (rc != HV_SUCCESS)
      fprintf(stderr, "[amdhv] hv_vm_destroy failed: %#x\n", (unsigned)rc);
    vm_created_.store(false, std::memory_order_release);
  }
}

hv_memory_flags_t VmMem::ProtToHvFlags(uint32_t p) {
  hv_memory_flags_t f = 0;
  if (p & LX_PROT_READ)  f |= HV_MEMORY_READ;
  if (p & LX_PROT_WRITE) f |= HV_MEMORY_WRITE | HV_MEMORY_READ;
  if (p & LX_PROT_EXEC)  f |= HV_MEMORY_EXEC | HV_MEMORY_READ;
  return f;
}

void VmMem::InitSystemMemory() {
  memset(sys_mem_, 0, kSysMemBytes);
  memset(pml4_ready_, 0, sizeof(pml4_ready_));
  next_pdpt_off_ = kPdptPoolBase - kSysGpaBase;

  // Build exact Linux x86-64 GDT at kGdtGpa (16 descriptors = 128 bytes):
  //   0 (0x00): Null
  //   2 (0x10): Ring-0 64-bit code
  //   3 (0x18): Ring-0 data
  //   4 (0x20): Ring-3 32-bit compat code (sel 0x23)
  //   5 (0x28): Ring-3 data               (sel 0x2B)
  //   6 (0x30): Ring-3 64-bit code        (sel 0x33)
  //   8-9 (0x40): 64-bit busy TSS (16 bytes)
  //   12..14 (0x60..0x70): IA32 TLS slots (populated by set_thread_area)
  auto* gdt = reinterpret_cast<uint64_t*>(sys_mem_ + (kGdtGpa - kSysGpaBase));
  gdt[0] = 0x0000000000000000ULL;
  gdt[2] = 0x00AF9A000000FFFFULL; // 0x10 R0 CS64
  gdt[3] = 0x00CF92000000FFFFULL; // 0x18 R0 DS
  gdt[4] = 0x00CFFA000000FFFFULL; // 0x20 R3 CS32 (0x23)
  gdt[5] = 0x00CFF2000000FFFFULL; // 0x28 R3 DS   (0x2B)
  gdt[6] = 0x00AFFA000000FFFFULL; // 0x30 R3 CS64 (0x33)

  const uint64_t tss_base = kTssGpa;
  const uint64_t tss_lim  = 0x67ULL;
  gdt[8] = (tss_lim & 0xFFFFULL) |
           ((tss_base & 0xFFFFFFULL) << 16) |
           (0x8BULL << 40) |
           (((tss_base >> 24) & 0xFFULL) << 56);
  gdt[9] = (tss_base >> 32) & 0xFFFFFFFFULL;

  for (unsigned i = 1; i < kGuestPageSz / 128; ++i)
    memcpy(gdt + i * 16, gdt, 128);
  // Entry 15 (selector 0x7B, RPL 3): per-vCPU limit = (node << 12) | cpu for Ring-3 LSL in __vdso_getcpu.
  for (unsigned i = 0; i < kGuestPageSz / 128; ++i)
    gdt[i * 16 + 15] = (static_cast<uint64_t>(i) & 0xFFFFULL) | (0xF2ULL << 40);

  // Map GDT/TSS pages supervisor-only (US=0) in PML4[255] so hardware segment loads (e.g. mov %ax, %fs)
  // can read GDT entries 12..14 while Ring-3 guest code cannot access the GDT/TSS directly.
  auto* pml4 = reinterpret_cast<uint64_t*>(sys_mem_ + (kPml4Gpa - kSysGpaBase));
  auto* pdpt = reinterpret_cast<uint64_t*>(sys_mem_ + (kGdtPdptGpa - kSysGpaBase));
  auto* pd   = reinterpret_cast<uint64_t*>(sys_mem_ + (kGdtPdGpa - kSysGpaBase));
  auto* pt   = reinterpret_cast<uint64_t*>(sys_mem_ + (kGdtPtGpa - kSysGpaBase));

  const unsigned pml4_i = (kSysGpaBase >> 39) & 0x1FFU; // 255
  const unsigned pdpt_i = (kSysGpaBase >> 30) & 0x1FFU; // 0
  const unsigned pd_i   = (kSysGpaBase >> 21) & 0x1FFU; // 0
  pml4[pml4_i] = kGdtPdptGpa | PTE_P | PTE_RW; // US=0 supervisor only
  pdpt[pdpt_i] = kGdtPdGpa   | PTE_P | PTE_RW;
  pd[pd_i]     = kGdtPtGpa   | PTE_P | PTE_RW;
  pt[0]        = kGdtGpa     | PTE_P | PTE_RW | PTE_NX;
  pt[1]        = kTssGpa     | PTE_P | PTE_RW | PTE_NX;

  // Pre-populate ALL 255 user PML4 slots (0..254 = [0, 127.5 TiB)) with 1 GiB identity huge pages
  // (255 * 4 KiB = 1020 KiB, fits inside our 2 MiB sys_mem_). Every valid canonical user access
  // translates GVA==GPA directly in hardware and routes unmapped/protected faults to EPT/NPT!
  for (uint64_t slot = 0; slot < 255; ++slot)
    EnsureIdentityPml4SlotLocked(slot << 39);
}

void VmMem::EnsureIdentityPml4SlotLocked(uint64_t gva) {
  const unsigned pml4_i = static_cast<unsigned>((gva >> 39) & 0x1FFU);
  if (pml4_i >= 255) {
    // Slot 255 holds kSysGpaBase (0x7F80_0000_0000+) which is above lkd_mm_window_size().
    return;
  }
  if (pml4_ready_[pml4_i])
    return;

  if (next_pdpt_off_ + kGuestPageSz > kSysMemBytes) {
    fprintf(stderr, "[amdhv] fatal: PDPT pool exhausted\n");
    return;
  }
  const uint64_t pdpt_gpa = kSysGpaBase + next_pdpt_off_;
  auto* pdpt = reinterpret_cast<uint64_t*>(sys_mem_ + next_pdpt_off_);
  next_pdpt_off_ += kGuestPageSz;

  const uint64_t slot_base = static_cast<uint64_t>(pml4_i) << 39;
  for (uint64_t j = 0; j < 512; ++j) {
    const uint64_t gb_gpa = slot_base + (j << 30);
    pdpt[j] = gb_gpa | PTE_P | PTE_RW | PTE_US | PTE_PS;
  }

  auto* pml4 = reinterpret_cast<uint64_t*>(sys_mem_ + (kPml4Gpa - kSysGpaBase));
  pml4[pml4_i] = pdpt_gpa | PTE_P | PTE_RW | PTE_US;
  pml4_ready_[pml4_i] = true;
}

bool VmMem::Init() {
  {
    std::lock_guard<std::mutex> lk(lock_);
    sys_mem_ = static_cast<uint8_t*>(
        mmap(nullptr, kSysMemBytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
    if (sys_mem_ == MAP_FAILED) {
      sys_mem_ = nullptr;
      perror("[amdhv] mmap sys_mem");
      return false;
    }
    void* vp = mmap(nullptr, kGuestPageSz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (vp == MAP_FAILED) {
      perror("[amdhv] mmap vvar_page");
      return false;
    }
    vvar_page_ = new (vp) VdsoData();
    SyncVdsoData(vvar_page_, true);

    InitSystemMemory();
  }
  const hv_return_t r = EnsureVmCreated();
  if (r != HV_SUCCESS) {
    fprintf(stderr, "[amdhv] hv_vm_create/map failed: %#x (is AMDHV active and binary entitled?)\n",
            (unsigned)r);
    return false;
  }
  return true;
}

hv_return_t VmMem::EnsureVmCreated() {
  if (vm_created_.load(std::memory_order_acquire))
    return HV_SUCCESS;
  std::lock_guard<std::mutex> lk(lock_);
  if (vm_created_.load(std::memory_order_relaxed))
    return HV_SUCCESS;

  hv_return_t r = CreateVmWithRetry();
  if (r != HV_SUCCESS) {
    fprintf(stderr, "[amdhv] hv_vm_create failed: %#x\n", (unsigned)r);
    return r;
  }
  r = hv_vm_map(sys_mem_, kSysGpaBase, kSysMemBytes, HV_MEMORY_READ | HV_MEMORY_WRITE);
  if (r != HV_SUCCESS) {
    fprintf(stderr, "[amdhv] hv_vm_map(sys_mem @ %#llx) failed: %#x\n",
            (unsigned long long)kSysGpaBase, (unsigned)r);
    hv_vm_destroy();
    return r;
  }
  vm_created_.store(true, std::memory_order_release);
  return HV_SUCCESS;
}

void VmMem::SetVvarGva(uint64_t gva) {
  std::lock_guard<std::mutex> lk(lock_);
  const uint64_t cur = vvar_gva_.load(std::memory_order_relaxed);
  if (cur && cur != gva)
    UnmapRangeLocked(cur, cur + kGuestPageSz);
  vvar_gva_.store(gva, std::memory_order_relaxed);
}

void VmMem::LoadTls(unsigned slot, const uint64_t (&desc)[3]) {
  memcpy(sys_mem_ + (GdtBase(slot) - kSysGpaBase) + 12 * 8, desc, sizeof(desc));
}

void VmMem::UnmapRangeLocked(uint64_t start, uint64_t end) {
  if (start >= end || npt_map_.empty())
    return;

  auto it = npt_map_.lower_bound(start);
  if (it != npt_map_.begin()) {
    auto prev = std::prev(it);
    if (prev->first + prev->second.len > start)
      it = prev;
  }

  while (it != npt_map_.end() && it->first < end) {
    const uint64_t r_start = it->first;
    const uint64_t r_end   = r_start + it->second.len;
    const hv_memory_flags_t r_flags = it->second.flags;

    const uint64_t ov_start = std::max(r_start, start);
    const uint64_t ov_end   = std::min(r_end, end);

    hv_return_t r = hv_vm_unmap(ov_start, ov_end - ov_start);
    if (r != HV_SUCCESS) {
      fprintf(stderr, "[amdhv] warn: hv_vm_unmap(%#llx, %#llx) = %#x\n",
              (unsigned long long)ov_start, (unsigned long long)(ov_end - ov_start), (unsigned)r);
    }

    it = npt_map_.erase(it);
    if (r_start < ov_start)
      npt_map_.emplace(r_start, NptRegion{ov_start - r_start, r_flags});
    if (ov_end < r_end)
      it = npt_map_.emplace(ov_end, NptRegion{r_end - ov_end, r_flags}).first;
  }
  npt_count_.store(npt_map_.size(), std::memory_order_release);
}

void VmMem::ProtectRangeLocked(uint64_t start, uint64_t end, hv_memory_flags_t new_flags) {
  if (start >= end || npt_map_.empty())
    return;

  auto it = npt_map_.lower_bound(start);
  if (it != npt_map_.begin()) {
    auto prev = std::prev(it);
    if (prev->first + prev->second.len > start)
      it = prev;
  }

  while (it != npt_map_.end() && it->first < end) {
    const uint64_t r_start = it->first;
    const uint64_t r_end   = r_start + it->second.len;
    const hv_memory_flags_t r_flags = it->second.flags;

    const uint64_t ov_start = std::max(r_start, start);
    const uint64_t ov_end   = std::min(r_end, end);

    if (r_flags == new_flags) {
      ++it;
      continue;
    }

    // Upgrading permissions (especially adding HV_MEMORY_WRITE on a region previously mapped
    // read-only) returns HV_DENIED in AMDHV because the underlying IOMemoryDescriptor was
    // prepared read-only (and MAP_PRIVATE pages need a fresh writable prepare for XNU CoW).
    // Simply unmap the slice so HandleEptViolation remaps it cleanly with the new flags!
    const bool upgrading_write = ((new_flags & HV_MEMORY_WRITE) && !(r_flags & HV_MEMORY_WRITE));
    if (upgrading_write) {
      hv_vm_unmap(ov_start, ov_end - ov_start);
      it = npt_map_.erase(it);
      if (r_start < ov_start)
        npt_map_.emplace(r_start, NptRegion{ov_start - r_start, r_flags});
      if (ov_end < r_end)
        it = npt_map_.emplace(ov_end, NptRegion{r_end - ov_end, r_flags}).first;
      continue;
    }

    hv_return_t r = hv_vm_protect(ov_start, ov_end - ov_start, new_flags);
    if (r != HV_SUCCESS) {
      // Fallback: unmap so next access remaps cleanly via hv_vm_map.
      hv_vm_unmap(ov_start, ov_end - ov_start);
      it = npt_map_.erase(it);
      if (r_start < ov_start)
        npt_map_.emplace(r_start, NptRegion{ov_start - r_start, r_flags});
      if (ov_end < r_end)
        it = npt_map_.emplace(ov_end, NptRegion{r_end - ov_end, r_flags}).first;
      continue;
    }

    it = npt_map_.erase(it);
    if (r_start < ov_start)
      npt_map_.emplace(r_start, NptRegion{ov_start - r_start, r_flags});
    npt_map_.emplace(ov_start, NptRegion{ov_end - ov_start, new_flags});
    if (ov_end < r_end)
      it = npt_map_.emplace(ov_end, NptRegion{r_end - ov_end, r_flags}).first;
    else
      it = npt_map_.upper_bound(ov_start);
  }
  npt_count_.store(npt_map_.size(), std::memory_order_release);
}

bool VmMem::ReclaimMappingsLocked() {
  if (npt_map_.empty()) return false;
  auto first = npt_map_.lower_bound(reclaim_cursor_);
  if (first == npt_map_.end()) first = npt_map_.begin();
  // mprotect/munmap can split a registration. Reclaim whole aligned
  // groups so AMDHV can drop the last reference to each descriptor.
  const auto start = first->first & ~(kLazyChunkBytes - 1);
  auto last = first;
  for (unsigned n = 1; n < 128 && std::next(last) != npt_map_.end(); ++n)
    ++last;
  const auto end = (last->first & ~(kLazyChunkBytes - 1)) + kLazyChunkBytes;
  // AMDHV accepts holes in an unmap. Only guest NPT entries are removed.
  // LKD retains the mappings and their data, ready for the next fault.
  if (hv_vm_unmap(start, end - start) != HV_SUCCESS) return false;
  const auto before = npt_map_.size();
  npt_map_.erase(npt_map_.lower_bound(start), npt_map_.lower_bound(end));
  npt_count_.store(npt_map_.size(), std::memory_order_release);
  reclaim_cursor_ = end;
  fprintf(stderr, "[amdhv] NPT pressure: reclaimed %zu of %zu regions\n",
          before - npt_map_.size(), before);
  return true;
}

FaultResult VmMem::HandleEptViolation(lkd_task* t, uint64_t fault_gva, bool is_write, bool is_exec) {
  const uint64_t page = fault_gva & ~(kGuestPageSz - 1);
  if (page >= kSysGpaBase)
    return FaultResult::MapErr;

  const auto generation = vma_generation_.load();
  uint64_t vma_start = 0, vma_end = 0;
  uint32_t vma_prot = 0;
  if (lkd_mm_query_vma(t, page, &vma_start, &vma_end, &vma_prot) != 0)
    return FaultResult::MapErr;

  if (vma_prot == 0)
    return FaultResult::AccErr;
  if (is_write && !(vma_prot & LX_PROT_WRITE))
    return FaultResult::AccErr;
  if (is_exec && !(vma_prot & LX_PROT_EXEC))
    return FaultResult::AccErr;
  if (!is_write && !is_exec && !(vma_prot & (LX_PROT_READ | LX_PROT_WRITE | LX_PROT_EXEC)))
    return FaultResult::AccErr;

  const hv_memory_flags_t want_flags = ProtToHvFlags(vma_prot);

  std::lock_guard<std::mutex> lk(lock_);

  // LKD takes its VMA lock before calling the shadow hooks. Query without
  // lock_ and retry via the guest if another thread invalidated our result.
  if (generation != vma_generation_.load())
    return FaultResult::MappedOk;

  // Dedicated read-only [vvar] backing page for guest Ring-3 vDSO.
  const uint64_t vvar_gva = vvar_gva_.load(std::memory_order_relaxed);
  if (vvar_gva && page == vvar_gva && vvar_page_ && vma_prot == LX_PROT_READ) {
    auto it = npt_map_.find(vvar_gva);
    if (it != npt_map_.end() && it->second.len == kGuestPageSz && it->second.flags == HV_MEMORY_READ)
      return FaultResult::MappedOk;
    UnmapRangeLocked(vvar_gva, vvar_gva + kGuestPageSz);
    EnsureIdentityPml4SlotLocked(vvar_gva);
    hv_return_t r = hv_vm_map(vvar_page_, vvar_gva, kGuestPageSz, HV_MEMORY_READ);
    if (r == HV_NO_RESOURCES && ReclaimMappingsLocked())
      r = hv_vm_map(vvar_page_, vvar_gva, kGuestPageSz, HV_MEMORY_READ);
    if (r != HV_SUCCESS) {
      fprintf(stderr, "[amdhv] hv_vm_map(vvar @ %#llx) failed: %#x\n",
              (unsigned long long)vvar_gva, (unsigned)r);
      return FaultResult::MapErr;
    }
    npt_map_.emplace(vvar_gva, NptRegion{kGuestPageSz, HV_MEMORY_READ});
    npt_count_.store(npt_map_.size(), std::memory_order_seq_cst);
    return FaultResult::MappedOk;
  }

  // Check if `page` is already mapped in NPT (e.g. concurrent vCPU fault or stale permissions).
  auto it = npt_map_.upper_bound(page);
  if (it != npt_map_.begin()) {
    auto prev = std::prev(it);
    if (prev->first <= page && page < prev->first + prev->second.len) {
      if ((prev->second.flags & want_flags) == want_flags)
        return FaultResult::MappedOk;
      UnmapRangeLocked(page, page + kGuestPageSz);
    }
  }

  // Choose an aligned chunk around `page`, clamped to [vma_start, vma_end) and non-overlapping with npt_map_.
  uint64_t chunk_start = page & ~(kLazyChunkBytes - 1);
  uint64_t chunk_end   = chunk_start + kLazyChunkBytes;
  chunk_start = std::max(chunk_start, vma_start & ~(kGuestPageSz - 1));
  chunk_end   = std::min(chunk_end, (vma_end + kGuestPageSz - 1) & ~(kGuestPageSz - 1));
  chunk_end   = std::min(chunk_end, kSysGpaBase);

  // Never span across the dedicated [vvar] GPA.
  if (vvar_gva) {
    if (vvar_gva < page && vvar_gva + kGuestPageSz > chunk_start)
      chunk_start = vvar_gva + kGuestPageSz;
    if (vvar_gva > page && vvar_gva < chunk_end)
      chunk_end = vvar_gva;
  }

  // Clamp against previous and next existing NPT regions so hv_vm_map never overlaps.
  auto next = npt_map_.lower_bound(page);
  if (next != npt_map_.end() && next->first < chunk_end)
    chunk_end = next->first;
  if (next != npt_map_.begin()) {
    auto prev = std::prev(next);
    const uint64_t prev_end = prev->first + prev->second.len;
    if (prev_end > chunk_start)
      chunk_start = prev_end;
  }

  if (chunk_start > page || chunk_end <= page) {
    chunk_start = page;
    chunk_end   = page + kGuestPageSz;
  }

  EnsureIdentityPml4SlotLocked(chunk_start);
  if (((chunk_end - 1) >> 39) != (chunk_start >> 39))
    EnsureIdentityPml4SlotLocked(chunk_end - 1);

  void* hva = lkd_g2h(chunk_start);
  const uint64_t len = chunk_end - chunk_start;
  hv_return_t r = hv_vm_map(hva, chunk_start, len, want_flags);
  if (r == HV_NO_RESOURCES && ReclaimMappingsLocked())
    r = hv_vm_map(hva, chunk_start, len, want_flags);
  if (r != HV_SUCCESS) {
    // Fallback to single page in case a sub-page in the chunk isn't host-backed yet.
    chunk_start = page;
    chunk_end   = page + kGuestPageSz;
    hva = lkd_g2h(chunk_start);
    r = hv_vm_map(hva, chunk_start, kGuestPageSz, want_flags);
    if (r != HV_SUCCESS) {
      fprintf(stderr, "[amdhv] hv_vm_map(hva=%p, gpa=%#llx, 4K, flags=%#llx) failed: %#x\n",
              hva, (unsigned long long)chunk_start, (unsigned long long)want_flags, (unsigned)r);
      return FaultResult::MapErr;
    }
  }

  npt_map_.emplace(chunk_start, NptRegion{chunk_end - chunk_start, want_flags});
  npt_count_.store(npt_map_.size(), std::memory_order_seq_cst);
  return FaultResult::MappedOk;
}

void VmMem::OnMap(uint64_t gva, void* /*hva*/, uint64_t len, uint32_t /*prot*/) {
  if (!len)
    return;
  const uint64_t start = gva & ~(kGuestPageSz - 1);
  const uint64_t end   = (gva + len + kGuestPageSz - 1) & ~(kGuestPageSz - 1);
  vma_generation_.fetch_add(1, std::memory_order_seq_cst);
  if (npt_count_.load(std::memory_order_seq_cst) == 0 && vvar_gva_.load(std::memory_order_relaxed) == 0)
    return;
  std::lock_guard<std::mutex> lk(lock_);
  vma_generation_.fetch_add(1, std::memory_order_release);
  const uint64_t vvar_gva = vvar_gva_.load(std::memory_order_relaxed);
  if (vvar_gva && start <= vvar_gva && vvar_gva < end)
    vvar_gva_.store(0, std::memory_order_relaxed);
  // Any prior NPT mapping in [start, end) may point to old host backing (MAP_FIXED overwrite):
  // unmap it now so the next guest access lazily maps the new host backing with exact permissions.
  UnmapRangeLocked(start, end);
}

void VmMem::OnProtect(uint64_t gva, uint64_t len, uint32_t prot) {
  if (!len)
    return;
  const uint64_t start = gva & ~(kGuestPageSz - 1);
  const uint64_t end   = (gva + len + kGuestPageSz - 1) & ~(kGuestPageSz - 1);
  vma_generation_.fetch_add(1, std::memory_order_seq_cst);
  if (npt_count_.load(std::memory_order_seq_cst) == 0 && vvar_gva_.load(std::memory_order_relaxed) == 0)
    return;
  std::lock_guard<std::mutex> lk(lock_);
  vma_generation_.fetch_add(1, std::memory_order_release);
  const uint64_t vvar_gva = vvar_gva_.load(std::memory_order_relaxed);
  if (vvar_gva && start <= vvar_gva && vvar_gva < end && prot != LX_PROT_READ) {
    UnmapRangeLocked(vvar_gva, vvar_gva + kGuestPageSz);
    vvar_gva_.store(0, std::memory_order_relaxed);
  }
  if (prot == 0) {
    UnmapRangeLocked(start, end);
  } else {
    ProtectRangeLocked(start, end, ProtToHvFlags(prot));
  }
}

void VmMem::OnUnmap(uint64_t gva, uint64_t len) {
  if (!len)
    return;
  const uint64_t start = gva & ~(kGuestPageSz - 1);
  const uint64_t end   = (gva + len + kGuestPageSz - 1) & ~(kGuestPageSz - 1);
  vma_generation_.fetch_add(1, std::memory_order_seq_cst);
  if (npt_count_.load(std::memory_order_seq_cst) == 0 && vvar_gva_.load(std::memory_order_relaxed) == 0)
    return;
  std::lock_guard<std::mutex> lk(lock_);
  vma_generation_.fetch_add(1, std::memory_order_release);
  const uint64_t vvar_gva = vvar_gva_.load(std::memory_order_relaxed);
  if (vvar_gva && start <= vvar_gva && vvar_gva < end)
    vvar_gva_.store(0, std::memory_order_relaxed);
  UnmapRangeLocked(start, end);
}

void VmMem::UnmapAllGuest() {
  std::lock_guard<std::mutex> lk(lock_);
  ++vma_generation_;
  if (!npt_map_.empty()) {
    const auto start = npt_map_.begin()->first;
    const auto& last = *npt_map_.rbegin();
    if (hv_vm_unmap(start, last.first + last.second.len - start) != HV_SUCCESS) {
      for (const auto& kv : npt_map_)
        hv_vm_unmap(kv.first, kv.second.len);
    }
  }
  npt_map_.clear();
  npt_count_.store(0, std::memory_order_release);
  reclaim_cursor_ = 0;
}

bool VmMem::ResetAfterForkChild() {
  // In the forked child, hv_vm_t is NOT inherited from the parent. Drop stale bookkeeping
  // without calling hv_vm_unmap and defer hv_vm_create until the first vCPU worker starts
  // (EnsureVmCreated), avoiding VM-slot consumption by short-lived/signal-killed helpers.
  // A Darwin mutex may still contain waiters belonging to vanished threads.
  new (&lock_) std::mutex();
  npt_map_.clear();
  npt_count_.store(0, std::memory_order_relaxed);
  vm_created_.store(false, std::memory_order_relaxed);
  InitSystemMemory();
  ResetVdsoSyncAfterFork();
  if (vvar_page_)
    SyncVdsoData(vvar_page_, true);
  return true;
}

} // namespace amdhv_run
