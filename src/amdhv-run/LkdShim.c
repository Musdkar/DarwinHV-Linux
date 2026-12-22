// SPDX-License-Identifier: MIT
// Thin C bridge to liblkd internal helpers (keeps C++ engine code free of LKD internal headers).
#include <lkd/lkd.h>

#include "fd.h"
#include "mm.h"
#include "task.h"
#include "ptrace.h"
#include "vfs.h"
#include "../procfs/lkd_procfs.h"

#include <stdint.h>
#include <sys/sysctl.h>

uint64_t amdhv_lkd_window_size(void) {
  return lkd_mm_window_size();
}

int amdhv_lkd_vma_at(lkd_task* t, uint64_t gva, uint64_t* start, uint64_t* end, uint32_t* prot) {
  if (!t || !t->mm)
    return -LX_ENOENT;
  struct lkd_vma_info v;
  int r = lkd_mm_find(t->mm, gva, 0, &v);
  if (r != 0)
    return r;
  *start = v.start;
  *end   = v.end;
  *prot  = v.prot;
  return 0;
}

int lkd_fs_install_stdio(lkd_task* t);
int amdhv_lkd_install_stdio(lkd_task* t) {
  return lkd_fs_install_stdio(t);
}

void lkd_mm_set_brk_start(lkd_mm* mm, uint64_t start_brk);
void lkd_mm_set_stack_start(lkd_mm* mm, uint64_t start_stack);
int amdhv_lkd_set_image_layout(lkd_task* t, uint64_t brk_start, uint64_t stack_start) {
  if (!t || !t->mm)
    return -LX_ESRCH;
  lkd_mm_set_brk_start(t->mm, brk_start);
  lkd_mm_set_stack_start(t->mm, stack_start);
  return 0;
}

void amdhv_lkd_set_proc_layout(lkd_task* t, const uint64_t v[11], const void* auxv, size_t auxv_len) {
  struct lkd_proc_layout l = {
    .start_code  = v[0],
    .end_code    = v[1],
    .start_data  = v[2],
    .end_data    = v[3],
    .start_brk   = v[4],
    .start_stack = v[5],
    .arg_start   = v[6],
    .arg_end     = v[7],
    .env_start   = v[8],
    .env_end     = v[9],
    .entry       = v[10],
    .auxv        = (uint8_t*)auxv,
    .auxv_len    = auxv_len,
  };
  lkd_proc_set_layout(t, &l);
}

void lkd_fs_set_root_ro(int ro);
int amdhv_lkd_bind(const char* guest_path, const char* host_dir, int ro) {
  return lkd_vfs_mount_bind(guest_path, host_dir, ro);
}

void amdhv_lkd_root_ro(int ro) {
  lkd_fs_set_root_ro(ro);
}

extern int amdhv_guest_cpuid(uint32_t leaf, uint32_t subleaf, int cpu, uint32_t out[4]);

static int cpuid_trampoline(uint32_t leaf, uint32_t subleaf, int cpu, struct lkd_cpuid_regs* out) {
  uint32_t r[4];
  if (amdhv_guest_cpuid(leaf, subleaf, cpu, r) != 0)
    return -1;
  out->eax = r[0];
  out->ebx = r[1];
  out->ecx = r[2];
  out->edx = r[3];
  return 0;
}

static uint32_t x86_cpu_max_khz(void) {
  uint64_t hz = 0;
  size_t sz = sizeof(hz);
  if (sysctlbyname("hw.cpufrequency_max", &hz, &sz, NULL, 0) == 0 && hz >= 1000000ULL)
    return (uint32_t)(hz / 1000ULL);
  if (sysctlbyname("machdep.tsc.frequency", &hz, &sz, NULL, 0) == 0 && hz >= 1000000ULL)
    return (uint32_t)(hz / 1000ULL);
  return 4700000U;
}

void amdhv_lkd_register_cpuid(void) {
  lkd_procfs_set_cpuid(cpuid_trampoline);
  lkd_procfs_set_cpu_max_khz(x86_cpu_max_khz);
}

// PTRACE_SYSCALL can only be requested while the task is stopped. A new
// attach is handled at the next signal boundary on the task's own pthread.
int amdhv_lkd_can_inline(lkd_task* t) {
  return !(atomic_load(&t->ptrace.flags) & (LKD_PT_TRACED | LKD_PT_SYSCALL_TRACE | LKD_PT_STOPPED));
}

extern int lkd_trace_level(void);

// Returns 1 if fd refers to an O_NONBLOCK stream/event fd that cannot block in read/write/writev.
int amdhv_lkd_fd_is_nonblock_io(lkd_task* t, int fd) {
  if (!t || fd < 0)
    return 0;
  lkd_fdobj* o = lkd_fd_get(t, fd, NULL);
  if (!o)
    return 0;
  int ok = 0;
  switch (o->kind) {
    case LKD_FD_PIPE:
    case LKD_FD_SOCKET:
    case LKD_FD_EVENTFD:
    case LKD_FD_TIMERFD:
    case LKD_FD_SIGNALFD:
      ok = (atomic_load_explicit(&o->status_flags, memory_order_relaxed) & LX_O_NONBLOCK) != 0;
      break;
    default:
      break;
  }
  lkd_fdobj_put(o);
  return ok;
}

int32_t amdhv_lkd_task_pid(lkd_task* t) {
  return (t && t->proc) ? t->proc->pid : 0;
}

// Returns 1 if a direct fast-path return (without entering lkd_syscall) is allowed:
// tracing is off and syscall user dispatch (PR_SET_SYSCALL_USER_DISPATCH) permits post_rip.
// Caller must have lkd_set_current(t) active.
int amdhv_lkd_fast_bypass_ok(lkd_task* t, uint64_t post_rip) {
  if (lkd_trace_level())
    return 0;
  if (!t->sud_on)
    return 1;
  if (post_rip - t->sud_offset < t->sud_len)
    return 1;
  if (t->sud_selector) {
    uint8_t state = 0;
    if (lkd_user_read(t->sud_selector, &state, 1) == 0 && state == 0)
      return 1;
  }
  return 0;
}
