// SPDX-License-Identifier: MIT
// amdhv-run: Run unmodified x86-64 Linux ELF binaries (glibc, Wine, Proton) natively on
// x86-64 macOS via AMDHV (Hypervisor.framework) + liblkd (Linux Kernel Daemon).
#include "AmdhvEngine.hpp"
#include "LkdLoader.hpp"

#include <lkd/lkd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" int amdhv_lkd_install_stdio(lkd_task* t);
extern "C" int amdhv_lkd_bind(const char* guest_path, const char* host_dir, int ro);
extern "C" void amdhv_lkd_root_ro(int ro);
extern "C" void amdhv_lkd_register_cpuid(void);

namespace {

void Usage() {
  fprintf(stderr,
          "usage: amdhv-run [options] [--] GUEST_ELF [args...]\n"
          "  --root DIR          host directory for Linux guest rootfs (or AMDHV_ROOT / FEXDARWIN_ROOT)\n"
          "  --root-ro           mount guest root read-only\n"
          "  --bind GUEST=HOST[:ro]  bind-mount host directory into guest VFS (repeatable)\n"
          "  --cwd DIR           guest working directory (default: /)\n"
          "  --env K=V           add guest environment variable\n"
          "  --inherit-env       pass host environment to guest\n"
          "  --trace             log engine diagnostics\n"
          "  --trace-signals     log guest faults & signal delivery\n");
}

// Re-exec ourselves with MallocNanoZone=0 if unset/nonzero so libmalloc does not occupy
// 0x6000_0000_0000 on x86_64 macOS, giving liblkd a contiguous ~125+ TiB guest window.
void EnsureNoMallocNanoZone(char** argv) {
  const char* v = getenv("MallocNanoZone");
  if (v && strcmp(v, "0") == 0)
    return;
  char exe[4096];
  uint32_t sz = sizeof(exe);
  if (_NSGetExecutablePath(exe, &sz) != 0)
    return;
  setenv("MallocNanoZone", "0", 1);
  execv(exe, argv);
  perror("[amdhv] re-exec with MallocNanoZone=0 failed");
}

void* MainGuestThreadEntry(void* arg) {
  auto* gt = static_cast<amdhv_run::GuestThread*>(arg);
  amdhv_run::Engine::Instance().RunThreadLoop(gt);
  return nullptr;
}

bool ParseBindSpec(const std::string& item, bool trace) {
  if (item.empty())
    return true;
  const size_t eq = item.find('=');
  if (eq == std::string::npos) {
    fprintf(stderr, "[amdhv] invalid bind spec (expected guest=host[:ro]): %s\n", item.c_str());
    return false;
  }
  std::string guest = item.substr(0, eq);
  std::string hostp = item.substr(eq + 1);
  int ro = 0;
  if (hostp.size() > 3 && hostp.compare(hostp.size() - 3, 3, ":ro") == 0) {
    ro = 1;
    hostp.resize(hostp.size() - 3);
  }
  const int e = amdhv_lkd_bind(guest.c_str(), hostp.c_str(), ro);
  if (e != 0) {
    fprintf(stderr, "[amdhv] bind %s -> %s failed: %d\n", guest.c_str(), hostp.c_str(), e);
    return false;
  }
  if (trace)
    fprintf(stderr, "[amdhv] bind %s -> %s%s\n", guest.c_str(), hostp.c_str(), ro ? " (ro)" : "");
  return true;
}

} // namespace

int main(int argc, char** argv) {
  EnsureNoMallocNanoZone(argv);

  std::string root;
  if (const char* r = getenv("AMDHV_ROOT"); r && *r)
    root = r;
  else if (const char* r = getenv("FEXDARWIN_ROOT"); r && *r)
    root = r;
  else
    root = "/";

  bool root_ro = (getenv("FEXDARWIN_ROOT_RO") && strcmp(getenv("FEXDARWIN_ROOT_RO"), "1") == 0);
  std::vector<std::string> binds;
  std::vector<std::string> envp;
  bool inherit_env = false;
  std::string cwd = "/";
  amdhv_run::EngineOptions opt{};
  opt.trace = (getenv("AMDHV_TRACE") && strcmp(getenv("AMDHV_TRACE"), "0") != 0) ||
              (getenv("FEXDARWIN_TRACE") && strcmp(getenv("FEXDARWIN_TRACE"), "0") != 0);

  int i = 1;
  for (; i < argc; ++i) {
    std::string s = argv[i];
    if (s == "--") { ++i; break; }
    if (s == "--root" && i + 1 < argc) root = argv[++i];
    else if (s == "--root-ro") root_ro = true;
    else if (s == "--bind" && i + 1 < argc) binds.push_back(argv[++i]);
    else if (s == "--cwd" && i + 1 < argc) cwd = argv[++i];
    else if (s == "--env" && i + 1 < argc) envp.push_back(argv[++i]);
    else if (s == "--inherit-env") inherit_env = true;
    else if (s == "--trace") opt.trace = true;
    else if (s == "--trace-signals") opt.trace_signals = true;
    else if (s == "-h" || s == "--help") { Usage(); return 0; }
    else if (!s.empty() && s[0] == '-') {
      fprintf(stderr, "[amdhv] unknown option: %s\n", s.c_str());
      Usage();
      return 2;
    } else {
      break;
    }
  }

  if (i >= argc) {
    Usage();
    return 2;
  }

  std::string elf_path = argv[i++];
  std::vector<std::string> guest_argv;
  guest_argv.push_back(elf_path);
  for (; i < argc; ++i)
    guest_argv.push_back(argv[i]);

  if (inherit_env) {
    extern char** environ;
    for (char** e = environ; e && *e; ++e)
      envp.push_back(*e);
  }
  // Ensure sensible Linux PATH if not already provided
  bool has_path = false;
  for (const auto& e : envp) {
    if (e.rfind("PATH=", 0) == 0) { has_path = true; break; }
  }
  if (!has_path)
    envp.emplace_back("PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin");

  // Find a contiguous host VA window for liblkd below the macOS x86_64 stack/dyld region.
  // Keep guest window size <= kSysGpaBase (0x7F80_0000_0000) so system GDT/CR3 GPAs never collide.
  uint64_t win_base = 0x100'0000'0000ULL; // 1 TiB
  uint64_t win_top  = 0x7F00'0000'0000ULL; // 127 TiB (safely below x86_64 macOS stack ~0x7ff7...)
  {
    mach_vm_address_t addr = win_base;
    for (;;) {
      mach_vm_size_t sz = 0;
      vm_region_basic_info_data_64_t inf{};
      mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
      mach_port_t obj = MACH_PORT_NULL;
      if (mach_vm_region(mach_task_self(), &addr, &sz, VM_REGION_BASIC_INFO_64,
                         reinterpret_cast<vm_region_info_t>(&inf), &cnt, &obj) != KERN_SUCCESS) {
        break;
      }
      if (addr >= win_top)
        break;
      // If a host region sits near the top (e.g. stack/malloc), shrink win_top; if low, raise win_base.
      if (addr > 0x4000'0000'0000ULL) {
        win_top = std::min<uint64_t>(win_top, addr & ~((1ULL << 30) - 1));
        break;
      }
      win_base = std::max<uint64_t>(win_base, (addr + sz + (1ULL << 30) - 1) & ~((1ULL << 30) - 1));
      addr += sz;
    }
  }
  const uint64_t win_bytes = std::min<uint64_t>(win_top - win_base, amdhv_run::kSysGpaBase - (1ULL << 30));
  const uint64_t stack_top = win_bytes - (64ULL << 20);

  lkd_config cfg{};
  cfg.size = sizeof(cfg);
  cfg.guest_root = root.c_str();
  cfg.guest_window_base = win_base;
  cfg.guest_window_bytes = win_bytes;

  if (int e = lkd_init_config(&cfg); e != 0) {
    fprintf(stderr, "[amdhv] lkd_init_config failed: %d\n", e);
    return 70;
  }

  auto& eng = amdhv_run::Engine::Instance();
  if (!eng.Init(opt, stack_top))
    return 70;

  if (root_ro)
    amdhv_lkd_root_ro(1);

  auto apply_bind_env = [&](const char* env_name) -> bool {
    const char* b = getenv(env_name);
    if (!b || !*b)
      return true;
    std::string all = b;
    size_t pos = 0;
    while (pos <= all.size()) {
      size_t end = all.find(';', pos);
      if (end == std::string::npos) end = all.size();
      if (!ParseBindSpec(all.substr(pos, end - pos), opt.trace))
        return false;
      pos = end + 1;
    }
    return true;
  };
  if (!apply_bind_env("FEXDARWIN_BIND") || !apply_bind_env("AMDHV_BIND"))
    return 2;
  for (const auto& b : binds) {
    if (!ParseBindSpec(b, opt.trace))
      return 2;
  }

  std::vector<const char*> argv_c, env_c;
  for (const auto& s : guest_argv) argv_c.push_back(s.c_str());
  argv_c.push_back(nullptr);
  for (const auto& s : envp) env_c.push_back(s.c_str());
  env_c.push_back(nullptr);

  lkd_main_spec spec{};
  spec.size = sizeof(spec);
  spec.exe_path = elf_path.c_str();
  spec.argv = argv_c.data();
  spec.envp = env_c.data();
  spec.cwd = cwd.c_str();

  lkd_task* task = lkd_task_create_main(&spec);
  if (!task) {
    fprintf(stderr, "[amdhv] lkd_task_create_main failed: %s\n", strerror(errno));
    return 70;
  }
  lkd_set_current(task);
  amdhv_lkd_register_cpuid();

  if (int e = amdhv_lkd_install_stdio(task); e != 0) {
    fprintf(stderr, "[amdhv] guest stdio setup failed: %d\n", e);
    return 70;
  }

  if (opt.trace) {
    fprintf(stderr, "[amdhv] root=%s lkd_guest_base=%#llx win_bytes=%#llx (%.1f TiB)\n",
            root.c_str(), (unsigned long long)lkd_guest_base,
            (unsigned long long)win_bytes, static_cast<double>(win_bytes) / (1ULL << 40));
  }

  amdhv_run::LoadRequest req;
  req.guest_path = elf_path;
  req.argv = guest_argv;
  req.envp = envp;
  req.cwd = cwd;
  req.stack_top = stack_top;
  req.hwcap = amdhv_run::Engine::GuestHwCap();
  req.enable_vdso = eng.VdsoEnabled();

  amdhv_run::LoadResult loaded{};
  std::string err;
  if (!amdhv_run::LoadProgram(task, req, &loaded, &err)) {
    fprintf(stderr, "[amdhv] load failed: %s\n", err.c_str());
    return 126;
  }
  eng.Mem().SetVvarGva(loaded.vvar_gva);
  if (loaded.vvar_gva)
    amdhv_run::SyncVdsoData(eng.Mem().VvarPage(), true);

  if (opt.trace) {
    fprintf(stderr, "[amdhv] loaded %s: entry=%#llx rsp=%#llx vdso=%#llx\n",
            elf_path.c_str(), (unsigned long long)loaded.entry_rip,
            (unsigned long long)loaded.initial_rsp, (unsigned long long)loaded.vdso_gva);
  }

  amdhv_run::GuestThread* main_gt = eng.CreateMainThread(task, loaded.entry_rip, loaded.initial_rsp);

  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 16ULL << 20);
  pthread_t th{};
  if (pthread_create(&th, &attr, MainGuestThreadEntry, main_gt) != 0) {
    fprintf(stderr, "[amdhv] pthread_create failed\n");
    return 70;
  }
  pthread_attr_destroy(&attr);
  pthread_join(th, nullptr);

  // Main thread called exit() while sibling threads live on: wait until last thread exits process.
  for (;;)
    pause();
}
