// SPDX-License-Identifier: MIT
#include "Vdso.hpp"

#include <cpuid.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include <x86intrin.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <time.h>
#include <vector>

extern "C" {
extern const uint8_t amdhv_vdso_code_start[];
extern const uint8_t amdhv_vdso_clock_gettime[];
extern const uint8_t amdhv_vdso_clock_gettime_end[];
extern const uint8_t amdhv_vdso_gettimeofday[];
extern const uint8_t amdhv_vdso_gettimeofday_end[];
extern const uint8_t amdhv_vdso_time[];
extern const uint8_t amdhv_vdso_time_end[];
extern const uint8_t amdhv_vdso_getcpu[];
extern const uint8_t amdhv_vdso_getcpu_end[];
extern const uint8_t amdhv_vdso_clock_getres[];
extern const uint8_t amdhv_vdso_clock_getres_end[];
extern const uint8_t amdhv_vdso_code_end[];
}

namespace amdhv_run {
namespace {

struct Elf64Ehdr {
  uint8_t ident[16];
  uint16_t type, machine;
  uint32_t version;
  uint64_t entry, phoff, shoff;
  uint32_t flags;
  uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct Elf64Phdr {
  uint32_t type, flags;
  uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

struct Elf64Dyn {
  int64_t tag;
  uint64_t val;
};

struct Elf64Sym {
  uint32_t name;
  uint8_t info;
  uint8_t other;
  uint16_t shndx;
  uint64_t value;
  uint64_t size;
};

struct Elf64Verdef {
  uint16_t version;
  uint16_t flags;
  uint16_t ndx;
  uint16_t cnt;
  uint32_t hash;
  uint32_t aux;
  uint32_t next;
};

struct Elf64Verdaux {
  uint32_t name;
  uint32_t next;
};

static_assert(sizeof(Elf64Ehdr) == 64);
static_assert(sizeof(Elf64Phdr) == 56);
static_assert(sizeof(Elf64Dyn) == 16);
static_assert(sizeof(Elf64Sym) == 24);
static_assert(sizeof(Elf64Verdef) == 20);
static_assert(sizeof(Elf64Verdaux) == 8);

uint32_t ElfHash(const char* name) {
  uint32_t h = 0;
  for (const auto* p = reinterpret_cast<const uint8_t*>(name); *p; ++p) {
    h = (h << 4) + *p;
    const uint32_t g = h & 0xF0000000U;
    if (g) h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

uint32_t AppendStr(std::string& tab, const char* s) {
  const uint32_t off = static_cast<uint32_t>(tab.size());
  tab.append(s, strlen(s) + 1);
  return off;
}

uint64_t AlignUp(uint64_t v, uint64_t align) {
  return (v + align - 1) & ~(align - 1);
}

alignas(4096) uint8_t g_vdso_image[kVdsoPageBytes];
std::once_flag g_vdso_once;

void BuildVdsoElfImage() {
  memset(g_vdso_image, 0, sizeof(g_vdso_image));

  const size_t code_len = static_cast<size_t>(amdhv_vdso_code_end - amdhv_vdso_code_start);
  if (kVdsoCodeOffset + code_len > kVdsoPageBytes)
    abort();
  memcpy(g_vdso_image + kVdsoCodeOffset, amdhv_vdso_code_start, code_len);

  auto fn_off = [](const uint8_t* sym) -> uint64_t {
    return kVdsoCodeOffset + static_cast<uint64_t>(sym - amdhv_vdso_code_start);
  };
  auto fn_sz = [](const uint8_t* s, const uint8_t* e) -> uint64_t {
    return static_cast<uint64_t>(e - s);
  };

  struct ExportSpec {
    const char* name;
    uint8_t bind; // 1 = STB_GLOBAL, 2 = STB_WEAK
    uint64_t off;
    uint64_t sz;
  };
  const ExportSpec kExports[] = {
    {"__vdso_clock_gettime", 1, fn_off(amdhv_vdso_clock_gettime),
     fn_sz(amdhv_vdso_clock_gettime, amdhv_vdso_clock_gettime_end)},
    {"clock_gettime", 2, fn_off(amdhv_vdso_clock_gettime),
     fn_sz(amdhv_vdso_clock_gettime, amdhv_vdso_clock_gettime_end)},
    {"__vdso_gettimeofday", 1, fn_off(amdhv_vdso_gettimeofday),
     fn_sz(amdhv_vdso_gettimeofday, amdhv_vdso_gettimeofday_end)},
    {"gettimeofday", 2, fn_off(amdhv_vdso_gettimeofday),
     fn_sz(amdhv_vdso_gettimeofday, amdhv_vdso_gettimeofday_end)},
    {"__vdso_time", 1, fn_off(amdhv_vdso_time),
     fn_sz(amdhv_vdso_time, amdhv_vdso_time_end)},
    {"time", 2, fn_off(amdhv_vdso_time),
     fn_sz(amdhv_vdso_time, amdhv_vdso_time_end)},
    {"__vdso_getcpu", 1, fn_off(amdhv_vdso_getcpu),
     fn_sz(amdhv_vdso_getcpu, amdhv_vdso_getcpu_end)},
    {"getcpu", 2, fn_off(amdhv_vdso_getcpu),
     fn_sz(amdhv_vdso_getcpu, amdhv_vdso_getcpu_end)},
    {"__vdso_clock_getres", 1, fn_off(amdhv_vdso_clock_getres),
     fn_sz(amdhv_vdso_clock_getres, amdhv_vdso_clock_getres_end)},
    {"clock_getres", 2, fn_off(amdhv_vdso_clock_getres),
     fn_sz(amdhv_vdso_clock_getres, amdhv_vdso_clock_getres_end)},
  };
  constexpr uint32_t kNumSyms = 1 + static_cast<uint32_t>(sizeof(kExports) / sizeof(kExports[0]));
  constexpr uint32_t kNumBuckets = 11;

  std::string dynstr(1, '\0');
  const uint32_t soname_off = AppendStr(dynstr, "linux-vdso.so.1");
  const uint32_t ver_off = AppendStr(dynstr, "LINUX_2.6");

  std::vector<Elf64Sym> syms(kNumSyms);
  std::vector<uint16_t> versym(kNumSyms, 0);
  std::vector<uint32_t> buckets(kNumBuckets, 0);
  std::vector<uint32_t> chains(kNumSyms, 0);

  for (uint32_t i = 0; i < kNumSyms - 1; ++i) {
    const uint32_t idx = i + 1;
    const auto& ex = kExports[i];
    syms[idx].name = AppendStr(dynstr, ex.name);
    syms[idx].info = static_cast<uint8_t>((ex.bind << 4) | 2 /* STT_FUNC */);
    syms[idx].other = 0; // STV_DEFAULT
    syms[idx].shndx = 1; // non-zero defined section
    syms[idx].value = ex.off;
    syms[idx].size = ex.sz;
    versym[idx] = 2; // LINUX_2.6

    const uint32_t b = ElfHash(ex.name) % kNumBuckets;
    chains[idx] = buckets[b];
    buckets[b] = idx;
  }

  // Layout metadata sections before kVdsoCodeOffset (0x800).
  uint64_t cur = sizeof(Elf64Ehdr) + 3 * sizeof(Elf64Phdr);
  cur = AlignUp(cur, 16);
  const uint64_t dyn_off = cur;
  constexpr size_t kDynEntries = 10;
  const uint64_t dyn_sz = kDynEntries * sizeof(Elf64Dyn);
  cur = AlignUp(dyn_off + dyn_sz, 8);

  const uint64_t dynsym_off = cur;
  const uint64_t dynsym_sz = syms.size() * sizeof(Elf64Sym);
  cur = AlignUp(dynsym_off + dynsym_sz, 4);

  const uint64_t versym_off = cur;
  const uint64_t versym_sz = versym.size() * sizeof(uint16_t);
  cur = AlignUp(versym_off + versym_sz, 4);

  const uint64_t verdef_off = cur;
  const uint64_t verdef_entry_sz = sizeof(Elf64Verdef) + sizeof(Elf64Verdaux); // 28
  cur = AlignUp(verdef_off + 2 * verdef_entry_sz, 4);

  const uint64_t hash_off = cur;
  const uint64_t hash_sz = (2 + kNumBuckets + kNumSyms) * sizeof(uint32_t);
  cur = AlignUp(hash_off + hash_sz, 4);

  const uint64_t dynstr_off = cur;
  const uint64_t dynstr_sz = dynstr.size();
  if (dynstr_off + dynstr_sz > kVdsoCodeOffset)
    abort();

  // ELF64 header
  Elf64Ehdr eh{};
  eh.ident[0] = 0x7F;
  eh.ident[1] = 'E';
  eh.ident[2] = 'L';
  eh.ident[3] = 'F';
  eh.ident[4] = 2;  // ELFCLASS64
  eh.ident[5] = 1;  // ELFDATA2LSB
  eh.ident[6] = 1;  // EV_CURRENT
  eh.type = 3;      // ET_DYN
  eh.machine = 62;  // EM_X86_64
  eh.version = 1;
  eh.entry = 0;
  eh.phoff = sizeof(Elf64Ehdr);
  eh.ehsize = sizeof(Elf64Ehdr);
  eh.phentsize = sizeof(Elf64Phdr);
  eh.phnum = 3;
  memcpy(g_vdso_image, &eh, sizeof(eh));

  // Program headers: PT_LOAD (RX), PT_DYNAMIC (R), PT_GNU_STACK (RW)
  Elf64Phdr ph[3]{};
  ph[0] = {1 /* PT_LOAD */, 5 /* PF_R|PF_X */, 0, 0, 0, kVdsoPageBytes, kVdsoPageBytes, kVdsoPageBytes};
  ph[1] = {2 /* PT_DYNAMIC */, 4 /* PF_R */, dyn_off, dyn_off, dyn_off, dyn_sz, dyn_sz, 8};
  ph[2] = {0x6474E551U /* PT_GNU_STACK */, 6 /* PF_R|PF_W */, 0, 0, 0, 0, 0, 16};
  memcpy(g_vdso_image + sizeof(Elf64Ehdr), ph, sizeof(ph));

  // .dynamic
  const Elf64Dyn dyn[kDynEntries] = {
    {14 /* DT_SONAME */, soname_off},
    {4  /* DT_HASH */, hash_off},
    {5  /* DT_STRTAB */, dynstr_off},
    {6  /* DT_SYMTAB */, dynsym_off},
    {10 /* DT_STRSZ */, dynstr_sz},
    {11 /* DT_SYMENT */, sizeof(Elf64Sym)},
    {0x6FFFFFF0LL /* DT_VERSYM */, versym_off},
    {0x6FFFFFFCLL /* DT_VERDEF */, verdef_off},
    {0x6FFFFFFDLL /* DT_VERDEFNUM */, 2},
    {0  /* DT_NULL */, 0},
  };
  memcpy(g_vdso_image + dyn_off, dyn, sizeof(dyn));

  // .dynsym & .gnu.version
  memcpy(g_vdso_image + dynsym_off, syms.data(), dynsym_sz);
  memcpy(g_vdso_image + versym_off, versym.data(), versym_sz);

  // .gnu.version_d: [1] linux-vdso.so.1 (BASE), [2] LINUX_2.6
  struct VerdefRec {
    Elf64Verdef def;
    Elf64Verdaux aux;
  };
  const VerdefRec verdefs[2] = {
    {
      {1, 1 /* VER_FLG_BASE */, 1, 1, ElfHash("linux-vdso.so.1"), sizeof(Elf64Verdef), sizeof(VerdefRec)},
      {soname_off, 0},
    },
    {
      {1, 0, 2, 1, ElfHash("LINUX_2.6"), sizeof(Elf64Verdef), 0},
      {ver_off, 0},
    },
  };
  memcpy(g_vdso_image + verdef_off, verdefs, sizeof(verdefs));

  // .hash (SysV)
  uint32_t hdr[2] = {kNumBuckets, kNumSyms};
  memcpy(g_vdso_image + hash_off, hdr, sizeof(hdr));
  memcpy(g_vdso_image + hash_off + 8, buckets.data(), kNumBuckets * sizeof(uint32_t));
  memcpy(g_vdso_image + hash_off + 8 + kNumBuckets * sizeof(uint32_t),
         chains.data(), kNumSyms * sizeof(uint32_t));

  // .dynstr
  memcpy(g_vdso_image + dynstr_off, dynstr.data(), dynstr_sz);
}

bool SysctlU64(const char* name, uint64_t* out) {
  uint64_t v = 0;
  size_t sz = sizeof(v);
  if (sysctlbyname(name, &v, &sz, nullptr, 0) != 0)
    return false;
  *out = v;
  return true;
}

bool HasInvariantTsc() {
  unsigned a = 0, b = 0, c = 0, d = 0;
  __cpuid_count(0x80000000U, 0, a, b, c, d);
  if (a < 0x80000007U) return false;
  __cpuid_count(0x80000007U, 0, a, b, c, d);
  return (d & (1U << 8)) != 0;
}

uint64_t RdtscOrdered() {
  _mm_lfence();
  return __rdtsc();
}

struct SyncState {
  std::atomic<uint64_t> last_sync_ns{0};
  std::atomic<bool> updating{false};
  std::atomic<bool> params_ready{false};
  bool invariant_tsc = false;
  bool using_xnu_nanotime = false;
  std::atomic<uint64_t> tsc_base{0};
  std::atomic<uint64_t> ns_base{0};
  std::atomic<uint64_t> scale{0};
  std::atomic<uint32_t> shift{0};
  uint64_t mono_res_ns = 1;
  uint64_t real_res_ns = 1000;
  bool have_offsets = false;
  int64_t last_rt_off = 0;
  int64_t last_bt_off = 0;
};

SyncState g_sync;

constexpr uint64_t kSyncIntervalNs = 50'000'000ULL; // 50 ms

bool LoadTscParams(SyncState* s) {
  s->invariant_tsc = HasInvariantTsc();
  if (!s->invariant_tsc)
    return false;

  struct timespec r{};
  if (clock_getres(CLOCK_UPTIME_RAW, &r) == 0 && r.tv_nsec > 0)
    s->mono_res_ns = static_cast<uint64_t>(r.tv_nsec);
  else
    s->mono_res_ns = 1;
  if (clock_getres(CLOCK_REALTIME, &r) == 0 && r.tv_nsec > 0)
    s->real_res_ns = static_cast<uint64_t>(r.tv_nsec);
  else
    s->real_res_ns = 1000;

  // Prefer XNU's exact commpage nanotime parameters (bit-exact with CLOCK_UPTIME_RAW).
  uint64_t tsc_base = 0, ns_base = 0, scale = 0, shift = 0;
  if (SysctlU64("machdep.tsc.nanotime.tsc_base", &tsc_base) &&
      SysctlU64("machdep.tsc.nanotime.ns_base", &ns_base) &&
      SysctlU64("machdep.tsc.nanotime.scale", &scale) &&
      SysctlU64("machdep.tsc.nanotime.shift", &shift) &&
      scale != 0 && shift < 32) {
    s->tsc_base.store(tsc_base, std::memory_order_relaxed);
    s->ns_base.store(ns_base, std::memory_order_relaxed);
    s->scale.store(scale, std::memory_order_relaxed);
    s->shift.store(static_cast<uint32_t>(shift), std::memory_order_relaxed);
    s->using_xnu_nanotime = true;
    return true;
  }

  // Fallback: derive fixed-point scale from machdep.tsc.frequency.
  uint64_t freq = 0;
  if (SysctlU64("machdep.tsc.frequency", &freq) && freq >= 1'000'000ULL) {
    const uint64_t t0 = RdtscOrdered();
    const uint64_t u0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t sc = static_cast<uint64_t>(
        (static_cast<unsigned __int128>(1'000'000'000ULL) << 32) / freq);
    s->tsc_base.store(t0, std::memory_order_relaxed);
    s->ns_base.store(u0, std::memory_order_relaxed);
    s->shift.store(0, std::memory_order_relaxed);
    s->scale.store(sc, std::memory_order_relaxed);
    s->using_xnu_nanotime = false;
    return sc != 0;
  }
  return false;
}

uint64_t CalcMonoNs(const SyncState& s, uint64_t tsc) {
  const uint64_t tb = s.tsc_base.load(std::memory_order_relaxed);
  if (tsc < tb) return 0;
  const uint32_t sh = s.shift.load(std::memory_order_relaxed);
  const uint64_t sc = s.scale.load(std::memory_order_relaxed);
  const uint64_t nb = s.ns_base.load(std::memory_order_relaxed);
  const uint64_t delta = (tsc - tb) << sh;
  return nb + static_cast<uint64_t>((static_cast<unsigned __int128>(delta) * sc) >> 32);
}

} // namespace

const uint8_t* GetVdsoElfImage() {
  std::call_once(g_vdso_once, BuildVdsoElfImage);
  return g_vdso_image;
}

void ResetVdsoSyncAfterFork() {
  g_sync.last_sync_ns.store(0, std::memory_order_relaxed);
  g_sync.updating.store(false, std::memory_order_relaxed);
  g_sync.params_ready.store(false, std::memory_order_relaxed);
  g_sync.have_offsets = false;
}

void SyncVdsoData(VdsoData* vvar, bool force) {
  if (!vvar) return;

  // Use host RDTSC for the 50 ms throttle check to avoid calling clock_gettime_nsec_np
  // on every vCPU slice entry when params are already calibrated. If approx_now < prev
  // (e.g. deep-sleep TSC rebase), fall through to the exact host clock check.
  if (!force && g_sync.params_ready.load(std::memory_order_acquire)) {
    const uint64_t prev = g_sync.last_sync_ns.load(std::memory_order_relaxed);
    if (prev) {
      const uint64_t approx_now = CalcMonoNs(g_sync, __rdtsc());
      if (approx_now >= prev && approx_now - prev < kSyncIntervalNs)
        return;
    }
  }

  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (!force) {
    const uint64_t prev = g_sync.last_sync_ns.load(std::memory_order_relaxed);
    if (prev && (now < prev || now - prev < kSyncIntervalNs))
      return;
  }
  bool expected = false;
  if (!g_sync.updating.compare_exchange_strong(expected, true, std::memory_order_acquire)) {
    if (!force) return;
    while (g_sync.updating.exchange(true, std::memory_order_acquire))
      _mm_pause();
  }

  bool ok = g_sync.params_ready.load(std::memory_order_relaxed);
  if (!ok) {
    ok = LoadTscParams(&g_sync);
    g_sync.params_ready.store(ok, std::memory_order_release);
  }

  uint64_t u0 = 0, u1 = 0, u2 = 0, rt = 0, bt = 0, tsc = 0;
  if (ok) {
    // Bracket clock reads to minimize preemption skew.
    for (int attempt = 0; attempt < 3; ++attempt) {
      tsc = RdtscOrdered();
      u0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      rt = clock_gettime_nsec_np(CLOCK_REALTIME);
      u1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      bt = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
      u2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      if ((u2 - u0) < 5000ULL) break;
    }

    // Re-read XNU nanotime params if deep sleep rebased the host TSC.
    const uint64_t calc = CalcMonoNs(g_sync, tsc);
    const int64_t drift = static_cast<int64_t>(u0) - static_cast<int64_t>(calc);
    if (calc == 0 || drift > 10'000LL || drift < -10'000LL) {
      ok = LoadTscParams(&g_sync);
      g_sync.params_ready.store(ok, std::memory_order_release);
      if (ok) {
        tsc = RdtscOrdered();
        u0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        rt = clock_gettime_nsec_np(CLOCK_REALTIME);
        u1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        bt = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        u2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint64_t calc2 = CalcMonoNs(g_sync, tsc);
        const int64_t drift2 = static_cast<int64_t>(u0) - static_cast<int64_t>(calc2);
        if (calc2 == 0 || drift2 > 100'000LL || drift2 < -100'000LL)
          ok = false;
      }
    }
  }

  const uint64_t u_rt = u0 + ((u1 - u0) >> 1);
  const uint64_t u_bt = u1 + ((u2 - u1) >> 1);
  const int64_t rt_off = static_cast<int64_t>(rt) - static_cast<int64_t>(u_rt);
  int64_t bt_off = static_cast<int64_t>(bt) - static_cast<int64_t>(u_bt);

  // CLOCK_BOOTTIME (CLOCK_MONOTONIC_RAW) only diverges from CLOCK_UPTIME_RAW
  // monotonically across system sleep; clamp against sub-us sampling jitter.
  if (ok && g_sync.have_offsets && bt_off < g_sync.last_bt_off)
    bt_off = g_sync.last_bt_off;

  const uint32_t cur_shift = g_sync.shift.load(std::memory_order_relaxed);
  const uint64_t cur_tsc_base = g_sync.tsc_base.load(std::memory_order_relaxed);
  const uint64_t cur_ns_base = g_sync.ns_base.load(std::memory_order_relaxed);
  const uint64_t cur_scale = g_sync.scale.load(std::memory_order_relaxed);
  const int64_t rt_delta = rt_off - g_sync.last_rt_off;
  const bool unchanged = ok && g_sync.have_offsets &&
                         vvar->fallback_only.load(std::memory_order_relaxed) == 0 &&
                         vvar->shift.load(std::memory_order_relaxed) == cur_shift &&
                         vvar->tsc_base.load(std::memory_order_relaxed) == cur_tsc_base &&
                         vvar->ns_base.load(std::memory_order_relaxed) == cur_ns_base &&
                         vvar->scale.load(std::memory_order_relaxed) == cur_scale &&
                         bt_off == g_sync.last_bt_off &&
                         rt_delta > -500 && rt_delta < 500;

  if (!unchanged) {
    // Seqlock write: seq_cst odd store + acq_rel fence prevents subsequent
    // payload stores from moving before the odd publication; release fence
    // before the even store prevents payload stores from moving past it.
    const uint32_t s0 = vvar->seq.load(std::memory_order_relaxed);
    vvar->seq.store(s0 + 1, std::memory_order_seq_cst);
    std::atomic_thread_fence(std::memory_order_acq_rel);

    if (ok) {
      vvar->shift.store(cur_shift, std::memory_order_relaxed);
      vvar->tsc_base.store(cur_tsc_base, std::memory_order_relaxed);
      vvar->ns_base.store(cur_ns_base, std::memory_order_relaxed);
      vvar->scale.store(cur_scale, std::memory_order_relaxed);
      vvar->realtime_offset_ns.store(rt_off, std::memory_order_relaxed);
      vvar->boottime_offset_ns.store(bt_off, std::memory_order_relaxed);
      vvar->mono_res_ns.store(g_sync.mono_res_ns, std::memory_order_relaxed);
      vvar->real_res_ns.store(g_sync.real_res_ns, std::memory_order_relaxed);
      vvar->fallback_only.store(0, std::memory_order_relaxed);
      g_sync.last_rt_off = rt_off;
      g_sync.last_bt_off = bt_off;
      g_sync.have_offsets = true;
    } else {
      vvar->fallback_only.store(1, std::memory_order_relaxed);
      g_sync.have_offsets = false;
    }

    std::atomic_thread_fence(std::memory_order_release);
    vvar->seq.store(s0 + 2, std::memory_order_release);
  }
  g_sync.last_sync_ns.store(u2 ? u2 : now, std::memory_order_relaxed);
  g_sync.updating.store(false, std::memory_order_release);
}

} // namespace amdhv_run
