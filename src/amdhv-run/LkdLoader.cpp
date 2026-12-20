// SPDX-License-Identifier: MIT
// ELF64 + PT_INTERP loader for liblkd (adapted from voile-lkd's LkdLoader.cpp, zero FEX dependencies).
#include "LkdLoader.hpp"
#include "Vdso.hpp"

#include <lkd/syscall_nr.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

extern "C" int64_t lkd_dispatch(lkd_task* t, const lkd_sysreq* rq);
extern "C" int amdhv_lkd_set_image_layout(lkd_task* t, uint64_t brk_start, uint64_t stack_start);
extern "C" void amdhv_lkd_set_proc_layout(lkd_task* t, const uint64_t v[11], const void* auxv, size_t auxv_len);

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

constexpr uint32_t PT_LOAD = 1;
constexpr uint32_t PT_INTERP = 3;
constexpr uint32_t PT_PHDR = 6;
constexpr uint64_t kPage = 4096;

constexpr uint64_t PageDown(uint64_t v) { return v & ~(kPage - 1); }
constexpr uint64_t PageUp(uint64_t v) { return (v + kPage - 1) & ~(kPage - 1); }

struct Loader {
  lkd_task* t;
  uint64_t scratch = 0;
  std::string err;

  int64_t Sys(uint64_t nr, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0,
              uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0) {
    lkd_sysreq rq{nr, {a0, a1, a2, a3, a4, a5}};
    return lkd_dispatch(t, &rq);
  }

  int64_t Open(const std::string& guest_path) {
    if (guest_path.size() + 1 > kPage)
      return -LX_ENAMETOOLONG;
    if (lkd_user_write(scratch, guest_path.c_str(), guest_path.size() + 1) != 0)
      return -LX_EFAULT;
    return Sys(LKD_NR_openat, static_cast<uint64_t>(-100), scratch, 0 /* O_RDONLY */, 0);
  }

  bool PreadAll(int64_t fd, void* dst, uint64_t len, uint64_t off) {
    uint64_t done = 0;
    while (done < len) {
      const uint64_t n = std::min(len - done, kPage);
      const int64_t r = Sys(LKD_NR_pread64, static_cast<uint64_t>(fd), scratch, n, off + done);
      if (r <= 0)
        return false;
      if (lkd_user_read(scratch, static_cast<uint8_t*>(dst) + done, static_cast<size_t>(r)) != 0)
        return false;
      done += static_cast<uint64_t>(r);
    }
    return true;
  }

  struct Image {
    uint64_t bias = 0, entry = 0, phdr_addr = 0, phnum = 0, load_low = 0, load_high = 0;
    uint64_t start_code = ~0ULL, end_code = 0, start_data = 0, end_data = 0;
    std::string interp;
  };

  bool Map(const std::string& guest_path, uint64_t base, Image* out) {
    const int64_t fd = Open(guest_path);
    if (fd < 0) {
      err = guest_path + ": open failed " + std::to_string(fd);
      return false;
    }
    Elf64Ehdr eh{};
    if (!PreadAll(fd, &eh, sizeof(eh), 0) || memcmp(eh.ident, "\177ELF", 4) != 0 ||
        eh.ident[4] != 2 || eh.machine != 62) {
      err = guest_path + ": not an x86-64 ELF64 file";
      Sys(LKD_NR_close, static_cast<uint64_t>(fd));
      return false;
    }
    std::vector<Elf64Phdr> ph(eh.phnum);
    if (!PreadAll(fd, ph.data(), eh.phnum * sizeof(Elf64Phdr), eh.phoff)) {
      err = guest_path + ": cannot read program headers";
      Sys(LKD_NR_close, static_cast<uint64_t>(fd));
      return false;
    }

    uint64_t lo = ~0ULL, hi = 0;
    for (const auto& p : ph) {
      if (p.type == PT_LOAD) {
        lo = std::min(lo, PageDown(p.vaddr));
        hi = std::max(hi, PageUp(p.vaddr + p.memsz));
      } else if (p.type == PT_INTERP) {
        std::string s(p.filesz, '\0');
        if (!PreadAll(fd, s.data(), p.filesz, p.offset)) {
          err = "cannot read PT_INTERP";
          Sys(LKD_NR_close, static_cast<uint64_t>(fd));
          return false;
        }
        out->interp = s.c_str();
      }
    }

    const bool dyn = (eh.type == 3);
    uint64_t bias = 0;
    if (dyn) {
      const int64_t r = Sys(LKD_NR_mmap, base, hi - lo, 0 /* PROT_NONE */,
                            0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, static_cast<uint64_t>(-1), 0);
      if (r < 0 && r > -4096) {
        err = guest_path + ": reserve failed " + std::to_string(r);
        Sys(LKD_NR_close, static_cast<uint64_t>(fd));
        return false;
      }
      bias = static_cast<uint64_t>(r) - lo;
    }

    for (const auto& p : ph) {
      if (p.type != PT_LOAD)
        continue;
      const int prot = ((p.flags & 4) ? 1 : 0) | ((p.flags & 2) ? 2 : 0) | ((p.flags & 1) ? 4 : 0);
      const uint64_t seg_start = PageDown(p.vaddr + bias);
      const uint64_t file_end  = p.vaddr + bias + p.filesz;
      const uint64_t mem_end   = p.vaddr + bias + p.memsz;
      const uint64_t pg_off    = PageDown(p.offset);

      if (p.filesz) {
        const int64_t r = Sys(LKD_NR_mmap, seg_start, PageUp(file_end) - seg_start,
                              static_cast<uint64_t>(prot | 2), 0x12 /* MAP_PRIVATE|MAP_FIXED */,
                              static_cast<uint64_t>(fd), pg_off);
        if (r < 0 && r > -4096) {
          err = guest_path + ": segment mmap failed " + std::to_string(r);
          Sys(LKD_NR_close, static_cast<uint64_t>(fd));
          return false;
        }
        if (mem_end > file_end && PageUp(file_end) > file_end) {
          if (lkd_user_zero(file_end, PageUp(file_end) - file_end) != 0) {
            err = "bss zeroing failed";
            Sys(LKD_NR_close, static_cast<uint64_t>(fd));
            return false;
          }
        }
      }
      if (PageUp(mem_end) > PageUp(file_end) || (!p.filesz && mem_end > seg_start)) {
        const uint64_t a = p.filesz ? std::max(PageUp(file_end), seg_start) : seg_start;
        const int64_t r = Sys(LKD_NR_mmap, a, PageUp(mem_end) - a, static_cast<uint64_t>(prot),
                              0x32 /* MAP_PRIVATE|MAP_FIXED|MAP_ANONYMOUS */,
                              static_cast<uint64_t>(-1), 0);
        if (r < 0 && r > -4096) {
          err = guest_path + ": bss mmap failed " + std::to_string(r);
          Sys(LKD_NR_close, static_cast<uint64_t>(fd));
          return false;
        }
      }
      if (p.filesz && !(prot & 2))
        Sys(LKD_NR_mprotect, seg_start, PageUp(file_end) - seg_start, static_cast<uint64_t>(prot));

      out->start_code = std::min(out->start_code, p.vaddr + bias);
      if ((p.flags & 1) && file_end > out->end_code)
        out->end_code = file_end;
      if (p.vaddr + bias > out->start_data)
        out->start_data = p.vaddr + bias;
      if (file_end > out->end_data)
        out->end_data = file_end;
    }

    Sys(LKD_NR_close, static_cast<uint64_t>(fd));
    out->bias = bias;
    out->entry = eh.entry + bias;
    out->phnum = eh.phnum;
    out->load_low = lo + bias;
    out->load_high = hi + bias;
    out->phdr_addr = 0;
    for (const auto& p : ph) {
      if (p.type == PT_PHDR)
        out->phdr_addr = p.vaddr + bias;
    }
    if (!out->phdr_addr) {
      for (const auto& p : ph) {
        if (p.type == PT_LOAD && eh.phoff >= p.offset && eh.phoff < p.offset + p.filesz)
          out->phdr_addr = p.vaddr + bias + (eh.phoff - p.offset);
      }
    }
    return true;
  }
};

} // namespace

bool LoadProgram(lkd_task* task, const LoadRequest& req, LoadResult* out, std::string* err) {
  Loader l{};
  l.t = task;
  l.scratch = static_cast<uint64_t>(
      l.Sys(LKD_NR_mmap, 0, kPage, 3, 0x22, static_cast<uint64_t>(-1), 0));
  if (static_cast<int64_t>(l.scratch) < 0) {
    *err = "scratch mmap failed";
    return false;
  }

  if (!req.cwd.empty()) {
    if (req.cwd.size() + 1 > kPage ||
        lkd_user_write(l.scratch, req.cwd.c_str(), req.cwd.size() + 1) != 0) {
      *err = "cwd too long";
      return false;
    }
    const int64_t r = l.Sys(LKD_NR_chdir, l.scratch);
    if (r < 0) {
      *err = "chdir " + req.cwd + " failed " + std::to_string(r);
      return false;
    }
  }

  Loader::Image exe, interp;
  if (!l.Map(req.guest_path, 0x5555'5555'4000ULL, &exe)) {
    *err = l.err;
    return false;
  }
  uint64_t entry = exe.entry;
  uint64_t interp_base = 0;
  if (!exe.interp.empty()) {
    if (!l.Map(exe.interp, 0, &interp)) {
      *err = l.err;
      return false;
    }
    entry = interp.entry;
    interp_base = interp.load_low;
  }

  amdhv_lkd_set_image_layout(task, exe.load_high, 0);
  l.Sys(LKD_NR_brk, 0);

  const uint64_t stack_size = 8ULL << 20;
  const int64_t sb = l.Sys(LKD_NR_mmap, req.stack_top - stack_size, stack_size, 3,
                           0x32 | 0x20000 /* MAP_STACK */, static_cast<uint64_t>(-1), 0);
  if (sb < 0 && sb > -4096) {
    *err = "stack mmap failed " + std::to_string(sb);
    return false;
  }

  // Map contiguous [vvar] (RO) + [vdso] (RX) pair for Ring-3 time/getcpu without VM exits.
  uint64_t vvar_gva = 0;
  uint64_t vdso_gva = 0;
  if (req.enable_vdso) {
    const int64_t vb = l.Sys(LKD_NR_mmap, 0, 2 * kPage, 3 /* PROT_READ|PROT_WRITE */,
                             0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, static_cast<uint64_t>(-1), 0);
    if (!(vb < 0 && vb > -4096)) {
      vvar_gva = static_cast<uint64_t>(vb);
      vdso_gva = vvar_gva + kPage;
      if (lkd_user_write(vdso_gva, GetVdsoElfImage(), kVdsoPageBytes) == 0 &&
          l.Sys(LKD_NR_mprotect, vvar_gva, kPage, 1 /* PROT_READ */) == 0 &&
          l.Sys(LKD_NR_mprotect, vdso_gva, kPage, 5 /* PROT_READ|PROT_EXEC */) == 0) {
        // Ready to advertise AT_SYSINFO_EHDR.
      } else {
        l.Sys(LKD_NR_munmap, vvar_gva, 2 * kPage);
        vvar_gva = 0;
        vdso_gva = 0;
      }
    }
  }

  uint64_t sp = req.stack_top - 8;
  auto put_bytes = [](uint64_t at, const void* p, size_t n) { lkd_user_write(at, p, n); };

  const std::string exec_fn_s = req.exec_fn.empty() ? req.guest_path : req.exec_fn;
  sp -= exec_fn_s.size() + 1;
  const uint64_t exec_fn = sp;
  put_bytes(exec_fn, exec_fn_s.c_str(), exec_fn_s.size() + 1);

  auto place_strings = [&](const std::vector<std::string>& v, std::vector<uint64_t>* ptrs)
      -> std::pair<uint64_t, uint64_t> {
    size_t total = 0;
    for (const auto& s : v)
      total += s.size() + 1;
    sp -= total;
    uint64_t at = sp;
    for (const auto& s : v) {
      ptrs->push_back(at);
      put_bytes(at, s.c_str(), s.size() + 1);
      at += s.size() + 1;
    }
    return {sp, sp + total};
  };

  std::vector<uint64_t> arg_p, env_p;
  const auto env_range = place_strings(req.envp, &env_p);
  const auto arg_range = place_strings(req.argv, &arg_p);

  sp -= 7;
  const uint64_t platform = sp;
  put_bytes(platform, "x86_64", 7);

  uint8_t rnd[16];
  arc4random_buf(rnd, sizeof(rnd));
  sp -= sizeof(rnd);
  const uint64_t random_addr = sp;
  put_bytes(random_addr, rnd, sizeof(rnd));

  sp &= ~15ULL;

  std::vector<uint64_t> aux = {
    3 /* AT_PHDR */, exe.phdr_addr,
    4 /* AT_PHENT */, 56,
    5 /* AT_PHNUM */, exe.phnum,
    6 /* AT_PAGESZ */, kPage,
    7 /* AT_BASE */, interp_base,
    8 /* AT_FLAGS */, 0,
    9 /* AT_ENTRY */, exe.entry,
    11 /* AT_UID */, req.uid,
    12 /* AT_EUID */, req.uid,
    13 /* AT_GID */, req.gid,
    14 /* AT_EGID */, req.gid,
    15 /* AT_PLATFORM */, platform,
    16 /* AT_HWCAP */, req.hwcap,
    17 /* AT_CLKTCK */, 100,
    23 /* AT_SECURE */, 0,
    25 /* AT_RANDOM */, random_addr,
    26 /* AT_HWCAP2 */, 0,
    31 /* AT_EXECFN */, exec_fn,
    51 /* AT_MINSIGSTKSZ */, 3632,
  };
  if (vdso_gva) {
    aux.push_back(33 /* AT_SYSINFO_EHDR */);
    aux.push_back(vdso_gva);
  }
  aux.push_back(0 /* AT_NULL */);
  aux.push_back(0);

  const size_t words = 1 + arg_p.size() + 1 + env_p.size() + 1 + aux.size();
  if (words & 1)
    sp -= 8;

  std::vector<uint64_t> block;
  block.reserve(words);
  block.push_back(arg_p.size());
  for (auto p : arg_p) block.push_back(p);
  block.push_back(0);
  for (auto p : env_p) block.push_back(p);
  block.push_back(0);
  block.insert(block.end(), aux.begin(), aux.end());

  sp -= block.size() * 8;
  lkd_user_write(sp, block.data(), block.size() * 8);

  const uint64_t layout[11] = {
    exe.start_code, exe.end_code, exe.start_data, exe.end_data,
    exe.load_high, sp, arg_range.first, arg_range.second,
    env_range.first, env_range.second, exe.entry,
  };
  amdhv_lkd_set_proc_layout(task, layout, aux.data(), aux.size() * 8);

  l.Sys(LKD_NR_munmap, l.scratch, kPage);
  amdhv_lkd_set_image_layout(task, exe.load_high, sp);

  out->entry_rip = entry;
  out->initial_rsp = sp;
  out->vvar_gva = vvar_gva;
  out->vdso_gva = vdso_gva;
  return true;
}

} // namespace amdhv_run
