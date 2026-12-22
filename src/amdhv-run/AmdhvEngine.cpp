// SPDX-License-Identifier: MIT
// AMDHV (Hypervisor.framework) x86-64 Ring-3 execution backend for liblkd.
//
// One LKD pthread per Linux task. Only bounded, persistent HVF workers
// enter the VM. No worker waits in a guest syscall or a ptrace stop.
#include "AmdhvEngine.hpp"
#include "GuestSignalAbi.hpp"
#include "LkdLoader.hpp"

#include <cpuid.h>
#include <immintrin.h>
#include <lkd/syscall_nr.h>
#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <os/os_sync_wait_on_address.h>
#include <new>
#include <mutex>
#include <unistd.h>

extern "C" int amdhv_guest_cpuid(uint32_t leaf, uint32_t subleaf, int /*cpu*/, uint32_t out[4]) {
  amdhv_run::Engine::FillGuestCpuid(leaf, subleaf, out);
  return 0;
}

namespace amdhv_run {
namespace {

constexpr int kKickSignal = SIGUSR2;
constexpr unsigned kMaxPoolWorkers = 16;
static_assert(kMaxPoolWorkers * 128 <= kGuestPageSz);
constexpr uint64_t kSliceNs = 2'000'000;
constexpr uint64_t kShortSliceNs = 25'000;
constexpr uint64_t kFastHostNs = 6'000;
constexpr uint64_t kDefaultShortWaitNs = 250'000;
constexpr uint64_t kMinShortWaitRemNs = 20'000;
uint64_t g_slice_ticks;
uint64_t g_short_slice_ticks;
uint64_t g_fast_host_ticks;
uint64_t g_tb_numer = 1;
uint64_t g_tb_denom = 1;
uint64_t g_short_wait_ns = kDefaultShortWaitNs;
unsigned g_worker_limit = kMaxPoolWorkers;
std::atomic<uint64_t> g_next_gt_uid{1};

uint64_t NextGuestThreadUid() {
  return g_next_gt_uid.fetch_add(1, std::memory_order_relaxed);
}

constexpr uint64_t CR0_PE = 1ULL << 0;
constexpr uint64_t CR0_MP = 1ULL << 1;
constexpr uint64_t CR0_ET = 1ULL << 4;
constexpr uint64_t CR0_NE = 1ULL << 5;
constexpr uint64_t CR0_WP = 1ULL << 16;
constexpr uint64_t CR0_PG = 1ULL << 31;

constexpr uint64_t CR4_PAE        = 1ULL << 5;
constexpr uint64_t CR4_OSFXSR     = 1ULL << 9;
constexpr uint64_t CR4_OSXMMEXCPT = 1ULL << 10;
constexpr uint64_t CR4_FSGSBASE   = 1ULL << 16;
constexpr uint64_t CR4_OSXSAVE    = 1ULL << 18;

constexpr uint64_t EFER_LME = 1ULL << 8;
constexpr uint64_t EFER_LMA = 1ULL << 10;
constexpr uint64_t EFER_NXE = 1ULL << 11;

constexpr uint32_t MSR_FS_BASE        = 0xC0000100U;
constexpr uint32_t MSR_GS_BASE        = 0xC0000101U;
constexpr uint32_t MSR_KERNEL_GS_BASE = 0xC0000102U;
constexpr uint32_t MSR_TSC_AUX        = 0xC0000103U;

constexpr uint64_t RFLAGS_TF = 1ULL << 8;
constexpr uint64_t RFLAGS_DF = 1ULL << 10;
constexpr uint64_t RFLAGS_RF = 1ULL << 16;

// Guest XCR0 = x87 (1) | SSE (2) | AVX (4) = 0x7 (exact 832-byte Linux XState ABI).
constexpr uint64_t kGuestXcr0 = 0x7ULL;

thread_local GuestThread* tls_gt = nullptr;
// Protects publication/retirement of task->engine_data against asynchronous
// kicks. Never held across an LKD call that can take a task or signal lock.
std::mutex g_kick_lock;

uint64_t Cap2Ctrl(uint64_t cap, uint64_t ctrl) {
  return (ctrl | (cap & 0xffffffffULL)) & (cap >> 32);
}

uint64_t Rvmcs(hv_vcpuid_t v, uint32_t f) {
  uint64_t x = 0;
  hv_vmx_vcpu_read_vmcs(v, f, &x);
  return x;
}

void Wvmcs(hv_vcpuid_t v, uint32_t f, uint64_t x) {
  hv_return_t r = hv_vmx_vcpu_write_vmcs(v, f, x);
  if (r != HV_SUCCESS)
    fprintf(stderr, "[amdhv] write_vmcs(%#x, %#llx) = %#x\n", f, (unsigned long long)x, (unsigned)r);
}

uint64_t Rreg(hv_vcpuid_t v, hv_x86_reg_t r) {
  uint64_t x = 0;
  hv_vcpu_read_register(v, r, &x);
  return x;
}

void Wreg(hv_vcpuid_t v, hv_x86_reg_t r, uint64_t x) {
  hv_vcpu_write_register(v, r, x);
}

GuestThread* GT(lkd_task* t) {
  return static_cast<GuestThread*>(lkd_task_engine_data(t));
}

void InitCleanFpState(uint8_t buf[4096]) {
  memset(buf, 0, 4096);
  buf[0] = 0x7F;
  buf[1] = 0x03;
  uint32_t mxcsr = 0x1F80;
  uint32_t mxcsr_mask = 0xFFFF;
  memcpy(buf + 24, &mxcsr, 4);
  memcpy(buf + 28, &mxcsr_mask, 4);
  uint64_t xstate_bv = 0x3;
  memcpy(buf + 512, &xstate_bv, 8);
}

constexpr size_t kXsaveBytes = offsetof(Linux::XState, magic2);

void SaveLinuxXState(GuestThread* gt, Linux::XState* out) {
  memset(out, 0, sizeof(*out));
  memcpy(out, gt->fp_buf, kXsaveBytes);
  out->fx.magic1        = Linux::FP_XSTATE_MAGIC1;
  out->fx.extended_size = sizeof(Linux::XState);
  out->fx.xfeatures     = kGuestXcr0;
  out->fx.xstate_size   = kXsaveBytes;
  out->magic2           = Linux::FP_XSTATE_MAGIC2;
}

void RestoreLinuxXState(GuestThread* gt, const Linux::XState* in) {
  memcpy(gt->fp_buf, in, kXsaveBytes);
  uint64_t bv = in->xstate_bv & kGuestXcr0;
  uint64_t comp = 0;
  memcpy(gt->fp_buf + 512, &bv, 8);
  memcpy(gt->fp_buf + 520, &comp, 8);
}

struct WorkerVcpuCache {
  uint64_t xcr0 = kGuestXcr0;
  uint64_t dr[8] = {0, 0, 0, 0, 0, 0, 0xffff0ff0ULL, 0x400ULL};
  uint64_t tls_desc[3] = {0, 0, 0};
  uint16_t cs = kLinuxUserCs64;
  uint32_t cs_ar = 0xA0FB;
  uint16_t ss = kLinuxUserDs;
  uint16_t ds = kLinuxUserDs;
  uint16_t es = kLinuxUserDs;
  uint16_t fs = 0;
  uint16_t gs = 0;
  uint64_t fs_base = 0;
  uint64_t gs_base = 0;
  uint64_t last_gt_uid = 0;
  uint64_t last_fp_gen = 0;
  uint64_t last_reg_gen = 0;
};

void SyncRegsFromVcpu(GuestThread* gt, hv_vcpuid_t v, bool debug_exit, WorkerVcpuCache& cache) {
  lkd_regs& r = gt->regs;
  r.rax = Rreg(v, HV_X86_RAX);
  r.rbx = Rreg(v, HV_X86_RBX);
  r.rcx = Rreg(v, HV_X86_RCX);
  r.rdx = Rreg(v, HV_X86_RDX);
  r.rsi = Rreg(v, HV_X86_RSI);
  r.rdi = Rreg(v, HV_X86_RDI);
  r.rbp = Rreg(v, HV_X86_RBP);
  r.rsp = Rreg(v, HV_X86_RSP);
  r.r8  = Rreg(v, HV_X86_R8);
  r.r9  = Rreg(v, HV_X86_R9);
  r.r10 = Rreg(v, HV_X86_R10);
  r.r11 = Rreg(v, HV_X86_R11);
  r.r12 = Rreg(v, HV_X86_R12);
  r.r13 = Rreg(v, HV_X86_R13);
  r.r14 = Rreg(v, HV_X86_R14);
  r.r15 = Rreg(v, HV_X86_R15);
  r.rip = Rreg(v, HV_X86_RIP);
  r.eflags = Rreg(v, HV_X86_RFLAGS);
  r.cs = Rvmcs(v, VMCS_GUEST_CS);
  r.ss = Rvmcs(v, VMCS_GUEST_SS);
  r.ds = Rvmcs(v, VMCS_GUEST_DS);
  r.es = Rvmcs(v, VMCS_GUEST_ES);
  r.fs = Rvmcs(v, VMCS_GUEST_FS);
  r.gs = Rvmcs(v, VMCS_GUEST_GS);
  r.fs_base = Rvmcs(v, VMCS_GUEST_FS_BASE);
  r.gs_base = Rvmcs(v, VMCS_GUEST_GS_BASE);
  cache.cs = static_cast<uint16_t>(r.cs);
  cache.cs_ar = (r.cs == kLinuxUserCs32) ? 0xC0FB : (r.cs == kLinuxUserCs64 ? 0xA0FB : 0U);
  cache.ss = static_cast<uint16_t>(r.ss);
  cache.ds = static_cast<uint16_t>(r.ds);
  cache.es = static_cast<uint16_t>(r.es);
  cache.fs = static_cast<uint16_t>(r.fs);
  cache.gs = static_cast<uint16_t>(r.gs);
  cache.fs_base = r.fs_base;
  cache.gs_base = r.gs_base;
  // MOV DR and XSETBV cannot execute at CPL3. Only #DB can update DR6.
  // Reading the DR bank on an ordinary exit forces an extra AMDHV trap.
  if (debug_exit) {
    gt->dr[6] = Rreg(v, HV_X86_DR6);
    cache.dr[6] = gt->dr[6];
  }
}

void FlushRegsToVcpu(GuestThread* gt, hv_vcpuid_t v, WorkerVcpuCache& cache) {
  // XCR0 and DR0..DR7 cannot be modified by CPL3; writing DR0 unconditionally
  // forces a costly AMDHV kernel sync on every slice. Only write on change.
  if (gt->xcr0 != cache.xcr0) {
    Wreg(v, HV_X86_XCR0, gt->xcr0);
    cache.xcr0 = gt->xcr0;
  }
  for (unsigned n : {0u, 1u, 2u, 3u, 6u, 7u}) {
    if (gt->dr[n] != cache.dr[n]) {
      Wreg(v, static_cast<hv_x86_reg_t>(HV_X86_DR0 + n), gt->dr[n]);
      cache.dr[n] = gt->dr[n];
    }
  }

  const lkd_regs& r = gt->regs;
  // If this vCPU still holds gt's exact register bank (no intervening thread or
  // non-syscall register edit), only the 4 syscall-return GPRs can differ.
  if (cache.last_gt_uid == gt->uid && cache.last_reg_gen == gt->reg_gen && !gt->single_step) {
    Wreg(v, HV_X86_RAX, r.rax);
    Wreg(v, HV_X86_RCX, r.rcx);
    Wreg(v, HV_X86_R11, r.r11);
    Wreg(v, HV_X86_RIP, r.rip);
    return;
  }

  Wreg(v, HV_X86_RAX, r.rax);
  Wreg(v, HV_X86_RBX, r.rbx);
  Wreg(v, HV_X86_RCX, r.rcx);
  Wreg(v, HV_X86_RDX, r.rdx);
  Wreg(v, HV_X86_RSI, r.rsi);
  Wreg(v, HV_X86_RDI, r.rdi);
  Wreg(v, HV_X86_RBP, r.rbp);
  Wreg(v, HV_X86_RSP, r.rsp);
  Wreg(v, HV_X86_R8,  r.r8);
  Wreg(v, HV_X86_R9,  r.r9);
  Wreg(v, HV_X86_R10, r.r10);
  Wreg(v, HV_X86_R11, r.r11);
  Wreg(v, HV_X86_R12, r.r12);
  Wreg(v, HV_X86_R13, r.r13);
  Wreg(v, HV_X86_R14, r.r14);
  Wreg(v, HV_X86_R15, r.r15);
  Wreg(v, HV_X86_RIP, r.rip);

  uint64_t ef = r.eflags | 0x202ULL;
  if (gt->single_step)
    ef |= RFLAGS_TF;
  Wreg(v, HV_X86_RFLAGS, ef);

  const uint16_t cs_sel = (r.cs == kLinuxUserCs32) ? kLinuxUserCs32 : kLinuxUserCs64;
  const uint32_t cs_ar = (cs_sel == kLinuxUserCs32) ? 0xC0FB : 0xA0FB;
  if (cs_sel != cache.cs) { Wvmcs(v, VMCS_GUEST_CS, cs_sel); cache.cs = cs_sel; }
  if (cs_ar != cache.cs_ar) { Wvmcs(v, VMCS_GUEST_CS_AR, cs_ar); cache.cs_ar = cs_ar; }
  if (static_cast<uint16_t>(r.ss) != cache.ss) { Wvmcs(v, VMCS_GUEST_SS, r.ss); cache.ss = static_cast<uint16_t>(r.ss); }
  if (static_cast<uint16_t>(r.ds) != cache.ds) { Wvmcs(v, VMCS_GUEST_DS, r.ds); cache.ds = static_cast<uint16_t>(r.ds); }
  if (static_cast<uint16_t>(r.es) != cache.es) { Wvmcs(v, VMCS_GUEST_ES, r.es); cache.es = static_cast<uint16_t>(r.es); }
  if (static_cast<uint16_t>(r.fs) != cache.fs) { Wvmcs(v, VMCS_GUEST_FS, r.fs); cache.fs = static_cast<uint16_t>(r.fs); }
  if (static_cast<uint16_t>(r.gs) != cache.gs) { Wvmcs(v, VMCS_GUEST_GS, r.gs); cache.gs = static_cast<uint16_t>(r.gs); }
  if (r.fs_base != cache.fs_base) { Wvmcs(v, VMCS_GUEST_FS_BASE, r.fs_base); cache.fs_base = r.fs_base; }
  if (r.gs_base != cache.gs_base) { Wvmcs(v, VMCS_GUEST_GS_BASE, r.gs_base); cache.gs_base = r.gs_base; }
}

void ConfigureVcpuCommon(hv_vcpuid_t v, unsigned slot) {
  VmMem& mem = Engine::Instance().Mem();

  uint64_t cap_pin = 0, cap_proc = 0, cap_proc2 = 0, cap_entry = 0, cap_exit = 0;
  hv_vmx_read_capability(HV_VMX_CAP_PINBASED, &cap_pin);
  hv_vmx_read_capability(HV_VMX_CAP_PROCBASED, &cap_proc);
  hv_vmx_read_capability(HV_VMX_CAP_PROCBASED2, &cap_proc2);
  hv_vmx_read_capability(HV_VMX_CAP_ENTRY, &cap_entry);
  hv_vmx_read_capability(HV_VMX_CAP_EXIT, &cap_exit);

  Wvmcs(v, VMCS_CTRL_PIN_BASED, Cap2Ctrl(cap_pin, 0));
  Wvmcs(v, VMCS_CTRL_CPU_BASED, Cap2Ctrl(cap_proc, CPU_BASED_HLT) | CPU_BASED_SECONDARY_CTLS);
  Wvmcs(v, VMCS_CTRL_CPU_BASED2, Cap2Ctrl(cap_proc2, 0));
  Wvmcs(v, VMCS_CTRL_VMENTRY_CONTROLS, Cap2Ctrl(cap_entry, VMENTRY_GUEST_IA32E));
  Wvmcs(v, VMCS_CTRL_VMEXIT_CONTROLS, Cap2Ctrl(cap_exit, 0));

  const uint32_t exc_bitmap =
      (1U << 0) | (1U << 1) | (1U << 3) | (1U << 4) |
      (1U << 6) | (1U << 8) | (1U << 13) | (1U << 14);
  Wvmcs(v, VMCS_CTRL_EXC_BITMAP, exc_bitmap);

  static const uint32_t kNativeMsrs[] = { MSR_FS_BASE, MSR_GS_BASE, MSR_KERNEL_GS_BASE };
  for (uint32_t msr : kNativeMsrs)
    hv_vcpu_enable_native_msr(v, msr, true);

  const uint64_t efer = EFER_LME | EFER_LMA | EFER_NXE;
  const uint64_t cr0  = CR0_PE | CR0_MP | CR0_ET | CR0_NE | CR0_WP | CR0_PG;
  const uint64_t cr4  = CR4_PAE | CR4_OSFXSR | CR4_OSXMMEXCPT | CR4_FSGSBASE | CR4_OSXSAVE;

  Wvmcs(v, VMCS_GUEST_IA32_EFER, efer);
  Wvmcs(v, VMCS_GUEST_CR4, cr4);
  Wvmcs(v, VMCS_CTRL_CR4_MASK, 0);
  Wvmcs(v, VMCS_CTRL_CR4_SHADOW, cr4);
  Wvmcs(v, VMCS_GUEST_CR3, mem.Cr3());

  // Write CR0 (PE=1) BEFORE SS_AR so AMDHV derives VMCB.save.cpl = SS.DPL = 3
  Wvmcs(v, VMCS_GUEST_CR0, cr0);
  Wvmcs(v, VMCS_CTRL_CR0_MASK, 0);
  Wvmcs(v, VMCS_CTRL_CR0_SHADOW, cr0);

  Wvmcs(v, VMCS_GUEST_CS, kLinuxUserCs64);
  Wvmcs(v, VMCS_GUEST_CS_BASE, 0);
  Wvmcs(v, VMCS_GUEST_CS_LIMIT, 0xFFFFFFFFU);
  Wvmcs(v, VMCS_GUEST_CS_AR, 0xA0FB);

  static const struct { uint32_t sel, base, lim, ar; uint16_t val; } kDataSegs[] = {
    { VMCS_GUEST_SS, VMCS_GUEST_SS_BASE, VMCS_GUEST_SS_LIMIT, VMCS_GUEST_SS_AR, kLinuxUserDs },
    { VMCS_GUEST_DS, VMCS_GUEST_DS_BASE, VMCS_GUEST_DS_LIMIT, VMCS_GUEST_DS_AR, kLinuxUserDs },
    { VMCS_GUEST_ES, VMCS_GUEST_ES_BASE, VMCS_GUEST_ES_LIMIT, VMCS_GUEST_ES_AR, kLinuxUserDs },
    { VMCS_GUEST_FS, VMCS_GUEST_FS_BASE, VMCS_GUEST_FS_LIMIT, VMCS_GUEST_FS_AR, 0 },
    { VMCS_GUEST_GS, VMCS_GUEST_GS_BASE, VMCS_GUEST_GS_LIMIT, VMCS_GUEST_GS_AR, 0 },
  };
  for (const auto& s : kDataSegs) {
    Wvmcs(v, s.sel, s.val);
    Wvmcs(v, s.base, 0);
    Wvmcs(v, s.lim, 0xFFFFFFFFU);
    Wvmcs(v, s.ar, 0xC0F3);
  }

  Wvmcs(v, VMCS_GUEST_TR, kLinuxTssSel);
  Wvmcs(v, VMCS_GUEST_TR_BASE, mem.TssBase());
  Wvmcs(v, VMCS_GUEST_TR_LIMIT, 0x67);
  Wvmcs(v, VMCS_GUEST_TR_AR, 0x008B);

  Wvmcs(v, VMCS_GUEST_LDTR, 0);
  Wvmcs(v, VMCS_GUEST_LDTR_BASE, 0);
  Wvmcs(v, VMCS_GUEST_LDTR_LIMIT, 0);
  Wvmcs(v, VMCS_GUEST_LDTR_AR, 0x10000);

  Wvmcs(v, VMCS_GUEST_GDTR_BASE, mem.GdtBase(slot));
  Wvmcs(v, VMCS_GUEST_GDTR_LIMIT, mem.GdtLimit());
  Wvmcs(v, VMCS_GUEST_IDTR_BASE, 0);
  Wvmcs(v, VMCS_GUEST_IDTR_LIMIT, 0);

  Wvmcs(v, 0x482AU /* VMCS_GUEST_IA32_SYSENTER_CS */, 0);
  Wvmcs(v, VMCS_GUEST_SYSENTER_ESP, 0);
  Wvmcs(v, VMCS_GUEST_SYSENTER_EIP, 0);

  // Initialize XCR0 and DR0..DR7 once per vCPU to match WorkerVcpuCache defaults.
  Wreg(v, HV_X86_XCR0, kGuestXcr0);
  Wreg(v, HV_X86_DR0, 0);
  Wreg(v, HV_X86_DR1, 0);
  Wreg(v, HV_X86_DR2, 0);
  Wreg(v, HV_X86_DR3, 0);
  Wreg(v, HV_X86_DR6, 0xffff0ff0ULL);
  Wreg(v, HV_X86_DR7, 0x400ULL);
}

// ---- VM exit handed back to the owning LKD pthread ----
enum class SliceKind {
  Yield,       // timeslice preempted so another pooled thread can run
  SignalCheck, // kick or pending signal
  EptFault,    // real SIGSEGV (MAPERR / ACCERR)
  Exception,   // #UD (SYSCALL or SIGILL), #GP (int $0x80 or SIGSEGV), #BP, #DB, #DE, #PF
  RunError,    // fatal hv_vcpu_run error or unexpected exit
};

struct SliceExit {
  SliceKind kind = SliceKind::Yield;
  uint64_t reason = 0;
  uint32_t vec = 0;
  uint64_t err = 0;
  uint64_t gpa = 0;
  uint64_t qual = 0;
  uint64_t cr2 = 0;
  FaultResult fault_res = FaultResult::MapErr;
  hv_return_t hv_rc = HV_SUCCESS;
};

extern "C" int amdhv_lkd_can_inline(lkd_task* t);
extern "C" int amdhv_lkd_fast_bypass_ok(lkd_task* t, uint64_t post_rip);
extern "C" int amdhv_lkd_fd_is_nonblock_io(lkd_task* t, int fd);
extern "C" int32_t amdhv_lkd_task_pid(lkd_task* t);
extern "C" void lkd_mm_guard_close_all(void);
#ifndef LKD_FUTEX_SHORT_FALLBACK
#define LKD_FUTEX_SHORT_FALLBACK 1
extern "C" int64_t lkd_futex_try_short_wait(lkd_task* t, uint64_t uaddr, uint32_t val,
                                            uint32_t bitset, uint64_t utime, int is_bitset,
                                            int clockrt, uint64_t max_wait_ns,
                                            const uint32_t* preempt_flag);
extern "C" void lkd_futex_preempt_wake(lkd_task* t);
#endif

// Per-worker registration for bounded direct-on-vCPU futex short-wait (A2.1).
// Leaf lock: never acquire another lock while holding lk.
struct alignas(64) ShortWaitSlot {
  os_unfair_lock lk = OS_UNFAIR_LOCK_INIT;
  lkd_task* task = nullptr;
  std::atomic<uint32_t> preempt{0};
  std::atomic<bool> active{false};
};

bool g_inline = true;
bool g_profile = false;

// Optional process-wide counts only. Never record syscall arguments or memory.
void CountSyscall(uint64_t nr, bool inlined) {
  static std::atomic<uint64_t> calls[LKD_NR_TABLE_SIZE + 1]{};
  static std::atomic<uint64_t> count{}, fast{}, last{};
  calls[std::min<uint64_t>(nr, LKD_NR_TABLE_SIZE)].fetch_add(1, std::memory_order_relaxed);
  if (inlined) fast.fetch_add(1, std::memory_order_relaxed);
  if (count.fetch_add(1, std::memory_order_relaxed) % 8192 != 8191) return;
  const uint64_t now = mach_absolute_time();
  uint64_t then = last.load();
  if (now - then < 2500 * g_slice_ticks || !last.compare_exchange_strong(then, now)) return;
  uint64_t top[LKD_NR_TABLE_SIZE + 1], total = 0;
  const auto nfast = fast.exchange(0);
  for (unsigned i = 0; i <= LKD_NR_TABLE_SIZE; ++i) total += top[i] = calls[i].exchange(0);
  char buf[300];
  int n = snprintf(buf, sizeof(buf), "[amdhv] pid=%d syscall sample total=%llu inline=%llu top",
                   getpid(), total, nfast);
  for (int i = 0; i < 8; ++i) {
    auto* p = std::max_element(std::begin(top), std::end(top));
    if (!*p) break;
    n += snprintf(buf + n, sizeof(buf) - n, " %td=%llu", p - top, *p);
    *p = 0;
  }
  fprintf(stderr, "%s\n", buf);
}

bool IsNonBlockingIoctl(uint32_t cmd) {
  switch (cmd) {
    // /dev/ntsync object create/signal/query ioctls (never sleep; WAIT_ANY/WAIT_ALL use try_inline)
    case 0x40084E80U: // NTSYNC_IOC_CREATE_SEM
    case 0xC0044E81U: // NTSYNC_IOC_SEM_RELEASE
    case 0x40084E84U: // NTSYNC_IOC_CREATE_MUTEX
    case 0xC0084E85U: // NTSYNC_IOC_MUTEX_UNLOCK
    case 0x40044E86U: // NTSYNC_IOC_MUTEX_KILL
    case 0x40084E87U: // NTSYNC_IOC_CREATE_EVENT
    case 0x80044E88U: // NTSYNC_IOC_EVENT_SET
    case 0x80044E89U: // NTSYNC_IOC_EVENT_RESET
    case 0x80044E8AU: // NTSYNC_IOC_EVENT_PULSE
    case 0x80084E8BU: // NTSYNC_IOC_SEM_READ
    case 0x80084E8CU: // NTSYNC_IOC_MUTEX_READ
    case 0x80084E8DU: // NTSYNC_IOC_EVENT_READ
    case LX_FIONREAD:
    case LX_FIOCLEX:
    case LX_FIONCLEX:
    case LX_FIONBIO:
      return true;
    default:
      return false;
  }
}

bool IsInlinePtraceReq(uint64_t req) {
  switch (req) {
    case 1:      // PTRACE_PEEKTEXT
    case 2:      // PTRACE_PEEKDATA
    case 3:      // PTRACE_PEEKUSER
    case 4:      // PTRACE_POKETEXT
    case 5:      // PTRACE_POKEDATA
    case 6:      // PTRACE_POKEUSER
    case 7:      // PTRACE_CONT
    case 8:      // PTRACE_KILL
    case 9:      // PTRACE_SINGLESTEP
    case 12:     // PTRACE_GETREGS
    case 13:     // PTRACE_SETREGS
    case 14:     // PTRACE_GETFPREGS
    case 15:     // PTRACE_SETFPREGS
    case 16:     // PTRACE_ATTACH
    case 17:     // PTRACE_DETACH
    case 24:     // PTRACE_SYSCALL
    case 0x4200: // PTRACE_SETOPTIONS
    case 0x4201: // PTRACE_GETEVENTMSG
    case 0x4202: // PTRACE_GETSIGINFO
    case 0x4203: // PTRACE_SETSIGINFO
    case 0x4204: // PTRACE_GETREGSET
    case 0x4205: // PTRACE_SETREGSET
    case 0x4206: // PTRACE_SEIZE
    case 0x4207: // PTRACE_INTERRUPT
      return true;
    default:
      return false;
  }
}

// Only operations with a bounded, non-sleeping Linux implementation, plus a
// bounded, instantly preemptible direct-on-vCPU short-wait for private futexes.
// Real blocking waits, ntsync waits, file I/O, CPU clocks, tracing and signal
// delivery always return to the task pthread with a full snapshot.
bool TryInlineSyscall(GuestThread* gt, hv_vcpuid_t v, ShortWaitSlot& sw,
                      uint64_t deadline, const std::atomic<bool>& fork_pending,
                      const std::atomic<unsigned>& queued) {
  const bool backlogged = queued.load(std::memory_order_relaxed) != 0;
  const uint64_t nr = Rreg(v, HV_X86_RAX);
  int nargs = 0;
  uint64_t pre_a0 = 0;
  uint64_t pre_a1 = 0;
  bool have_a0 = false;
  bool have_a1 = false;
  bool have_a2 = false;
  uint64_t pre_a2 = 0;
  bool require_fast_bypass = false;
  bool futex_wait_try_inline = false;
  bool epoll_wait_try_inline = false;
  bool ntsync_wait_try_inline = false;
  int futex_op = 0;
  int futex_cmd = 0;

  switch (nr) {
    case LKD_NR_getpid: case LKD_NR_gettid:
    case LKD_NR_getuid: case LKD_NR_getgid: case LKD_NR_geteuid: case LKD_NR_getegid:
      nargs = 0;
      break;
    case LKD_NR_sched_yield:
      if (backlogged) return false;
      nargs = 0;
      break;
    case LKD_NR_close:
      require_fast_bypass = true;
      nargs = 1;
      break;
    case LKD_NR_time:
      nargs = 1;
      break;
    case LKD_NR_gettimeofday:
      nargs = 2;
      break;
    case LKD_NR_clock_gettime: case LKD_NR_clock_getres: {
      pre_a0 = Rreg(v, HV_X86_RDI);
      have_a0 = true;
      const int clk = static_cast<int>(pre_a0);
      if (clk < 0 || clk == 2 || clk == 3) return false;
      nargs = 2;
      break;
    }
    case LKD_NR_getrusage:
      nargs = 2;
      break;
    case LKD_NR_read:
    case LKD_NR_write:
    case LKD_NR_writev: {
      pre_a0 = Rreg(v, HV_X86_RDI);
      have_a0 = true;
      if (!amdhv_lkd_fd_is_nonblock_io(gt->task, static_cast<int>(pre_a0)))
        return false;
      require_fast_bypass = true;
      nargs = 3;
      break;
    }
    case LKD_NR_fcntl: {
      pre_a1 = Rreg(v, HV_X86_RSI);
      have_a1 = true;
      if (pre_a1 == 7 /* F_SETLKW */ || pre_a1 == 38 /* F_OFD_SETLKW */)
        return false;
      require_fast_bypass = true;
      nargs = 3;
      break;
    }
    case LKD_NR_tgkill: {
      pre_a0 = Rreg(v, HV_X86_RDI);
      have_a0 = true;
      // Keep self-process tgkill on task pthread so immediate signal delivery runs cleanly.
      if (static_cast<int32_t>(pre_a0) == amdhv_lkd_task_pid(gt->task))
        return false;
      require_fast_bypass = true;
      nargs = 3;
      break;
    }
    case LKD_NR_poll: {
      pre_a2 = Rreg(v, HV_X86_RDX);
      have_a2 = true;
      if (static_cast<int>(pre_a2) != 0)
        return false;
      require_fast_bypass = true;
      nargs = 3;
      break;
    }
    case LKD_NR_getcpu:
    case LKD_NR_lseek:
      nargs = 3;
      break;
    case LKD_NR_ioctl: {
      pre_a1 = Rreg(v, HV_X86_RSI);
      have_a1 = true;
      const uint32_t cmd = static_cast<uint32_t>(pre_a1);
      if (cmd == 0xC0284E82U /* NTSYNC_IOC_WAIT_ANY */ ||
          cmd == 0xC0284E83U /* NTSYNC_IOC_WAIT_ALL */) {
        ntsync_wait_try_inline = true;
        break;
      }
      if (!IsNonBlockingIoctl(cmd)) return false;
      nargs = 3;
      break;
    }
    case LKD_NR_ptrace: {
      pre_a0 = Rreg(v, HV_X86_RDI);
      have_a0 = true;
      if (!IsInlinePtraceReq(pre_a0)) return false;
      require_fast_bypass = true;
      nargs = 4;
      break;
    }
    case LKD_NR_wait4: {
      pre_a2 = Rreg(v, HV_X86_RDX);
      have_a2 = true;
      if ((pre_a2 & 1ULL /* WNOHANG */) == 0) return false;
      require_fast_bypass = true;
      nargs = 4;
      break;
    }
    case LKD_NR_rt_sigprocmask:
    case LKD_NR_epoll_ctl:
    case LKD_NR_futex_wake:
    case LKD_NR_futex_requeue:
      nargs = 4;
      break;
    case LKD_NR_getsockopt:
      nargs = 5;
      break;
    case LKD_NR_epoll_wait:
    case LKD_NR_epoll_pwait:
    case LKD_NR_epoll_pwait2:
      epoll_wait_try_inline = true;
      break;
    case LKD_NR_futex: {
      pre_a1 = Rreg(v, HV_X86_RSI);
      have_a1 = true;
      futex_op = static_cast<int>(pre_a1);
      futex_cmd = futex_op & LX_FUTEX_CMD_MASK;
      switch (futex_cmd) {
        case LX_FUTEX_WAKE:
          nargs = 3;
          break;
        case LX_FUTEX_TRYLOCK_PI:
        case LX_FUTEX_UNLOCK_PI:
          nargs = 2;
          break;
        case LX_FUTEX_WAKE_BITSET:
        case LX_FUTEX_REQUEUE:
        case LX_FUTEX_CMP_REQUEUE:
        case LX_FUTEX_WAKE_OP:
          nargs = 6;
          break;
        case LX_FUTEX_WAIT:
        case LX_FUTEX_WAIT_BITSET:
          if (futex_cmd == LX_FUTEX_WAIT && (futex_op & LX_FUTEX_CLOCK_REALTIME))
            return false;
          futex_wait_try_inline = true;
          break;
        default:
          return false;
      }
      break;
    }
    default:
      return false;
  }

  const uint64_t flags = Rreg(v, HV_X86_RFLAGS);
  if ((flags & RFLAGS_TF) || gt->single_step || !amdhv_lkd_can_inline(gt->task))
    return false;

  const uint64_t rip = Rreg(v, HV_X86_RIP);
  uint8_t insn[2];
  lkd_set_current(gt->task);
  if (lkd_user_read(rip, insn, 2) || insn[0] != 0x0f || insn[1] != 0x05) {
    lkd_mm_guard_close_all();
    lkd_set_current(nullptr);
    return false;
  }

  if (ntsync_wait_try_inline) {
    if (!amdhv_lkd_fast_bypass_ok(gt->task, rip + 2)) {
      lkd_mm_guard_close_all();
      lkd_set_current(nullptr);
      return false;
    }
    const int fd = static_cast<int>(Rreg(v, HV_X86_RDI));
    const uint32_t cmd = static_cast<uint32_t>(pre_a1);
    const uint64_t arg = Rreg(v, HV_X86_RDX);
    const int64_t ret = lkd_ntsync_try_inline(gt->task, fd, cmd, arg);
    lkd_mm_guard_close_all();
    lkd_set_current(nullptr);
    if (ret == LKD_NTSYNC_NEED_BLOCK)
      return false;
    if (g_profile) CountSyscall(nr, true);
    Wreg(v, HV_X86_RIP, rip + 2);
    Wreg(v, HV_X86_RCX, rip + 2);
    Wreg(v, HV_X86_R11, flags);
    Wreg(v, HV_X86_RAX, static_cast<uint64_t>(ret));
    return true;
  }

  if (epoll_wait_try_inline) {
    if (!amdhv_lkd_fast_bypass_ok(gt->task, rip + 2)) {
      lkd_mm_guard_close_all();
      lkd_set_current(nullptr);
      return false;
    }
    const int epfd = static_cast<int>(Rreg(v, HV_X86_RDI));
    const uint64_t evp = Rreg(v, HV_X86_RSI);
    const int maxevents = static_cast<int>(Rreg(v, HV_X86_RDX));
    const int64_t tmo = static_cast<int64_t>(Rreg(v, HV_X86_R10));
    const bool has_sig = (nr != LKD_NR_epoll_wait);
    const uint64_t sigmask = has_sig ? Rreg(v, HV_X86_R8) : 0;
    const uint64_t sigsz = has_sig ? Rreg(v, HV_X86_R9) : 0;
    const int is_pwait2 = (nr == LKD_NR_epoll_pwait2) ? 1 : 0;
    const int64_t ret = lkd_epoll_try_inline(gt->task, epfd, evp, maxevents, tmo, sigmask, sigsz, is_pwait2);
    lkd_mm_guard_close_all();
    lkd_set_current(nullptr);
    if (ret == LKD_EPOLL_NEED_BLOCK)
      return false;
    if (g_profile) CountSyscall(nr, true);
    Wreg(v, HV_X86_RIP, rip + 2);
    Wreg(v, HV_X86_RCX, rip + 2);
    Wreg(v, HV_X86_R11, flags);
    Wreg(v, HV_X86_RAX, static_cast<uint64_t>(ret));
    return true;
  }

  if (futex_wait_try_inline) {
    // Direct-on-vCPU fast path for FUTEX_WAIT / FUTEX_WAIT_BITSET:
    //  - When eligible (private, uncontended pool, utime==0 or absolute bitset,
    //    >=2 workers), perform a bounded preemptible short-wait right on the vCPU
    //    (eliminating reg/FP save+restore and VcpuPool handoff for hot waits).
    //  - Otherwise perform the zero-wait EAGAIN fast-miss check.
    const uint64_t uaddr = Rreg(v, HV_X86_RDI);
    const uint32_t expected = static_cast<uint32_t>(Rreg(v, HV_X86_RDX));
    const uint64_t utime = Rreg(v, HV_X86_R10);
    const bool is_bitset = (futex_cmd == LX_FUTEX_WAIT_BITSET);
    const bool is_private = (futex_op & LX_FUTEX_PRIVATE_FLAG) != 0;
    const bool clockrt = (futex_op & LX_FUTEX_CLOCK_REALTIME) != 0;
    const uint32_t bitset = is_bitset ? static_cast<uint32_t>(Rreg(v, HV_X86_R9))
                                      : LX_FUTEX_BITSET_MATCH_ANY;

    if (!amdhv_lkd_fast_bypass_ok(gt->task, rip + 2)) {
      lkd_mm_guard_close_all();
      lkd_set_current(nullptr);
      return false;
    }

    int64_t ret = LKD_FUTEX_SHORT_FALLBACK;
    uint64_t rem_ns = 0;
    if (is_private && g_short_wait_ns > 0 && g_worker_limit > 1 &&
        (utime == 0 || is_bitset) && !backlogged &&
        !fork_pending.load(std::memory_order_acquire)) {
      const uint64_t now_ticks = mach_absolute_time();
      if (deadline > now_ticks)
        rem_ns = (deadline - now_ticks) * g_tb_numer / g_tb_denom;
    }

    if (rem_ns >= kMinShortWaitRemNs) {
      const uint64_t budget_ns = std::min<uint64_t>(g_short_wait_ns, rem_ns);
      // Mark active_vcpu=-1 only while not inside VMRUN; publish sw.task under
      // sw.lk before seq_cst check so OpKick / RunSlice / PauseForFork cannot miss us.
      sw.preempt.store(0, std::memory_order_relaxed);
      os_unfair_lock_lock(&sw.lk);
      sw.task = gt->task;
      sw.active.store(true, std::memory_order_release);
      os_unfair_lock_unlock(&sw.lk);
      std::atomic_thread_fence(std::memory_order_seq_cst);

      if (!fork_pending.load(std::memory_order_seq_cst) &&
          queued.load(std::memory_order_seq_cst) == 0 &&
          !gt->kick_requested.load(std::memory_order_seq_cst) &&
          !lkd_signal_pending(gt->task)) {
        ret = lkd_futex_try_short_wait(
            gt->task, uaddr, expected, bitset, utime,
            is_bitset ? 1 : 0, clockrt ? 1 : 0, budget_ns,
            reinterpret_cast<const uint32_t*>(&sw.preempt));
      }

      os_unfair_lock_lock(&sw.lk);
      sw.active.store(false, std::memory_order_relaxed);
      sw.task = nullptr;
      os_unfair_lock_unlock(&sw.lk);
    } else if ((uaddr & 3ULL) == 0 && bitset != 0) {
      // Zero-wait EAGAIN fast-miss fallback (e.g. AMDHV_VCPUS=1, relative timeout, or backlogged).
      bool ts_ok = true;
      if (utime) {
        struct lx_timespec ts{};
        if (lkd_user_read(utime, &ts, sizeof(ts)) != 0 ||
            ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1'000'000'000LL) {
          ts_ok = false;
        }
      }
      uint32_t cur = 0;
      if (ts_ok && lkd_user_read(uaddr, &cur, sizeof(cur)) == 0 && cur != expected)
        ret = -LX_EAGAIN;
    }

    lkd_mm_guard_close_all();
    lkd_set_current(nullptr);
    if (ret == LKD_FUTEX_SHORT_FALLBACK)
      return false;
    if (g_profile) CountSyscall(nr, true);
    Wreg(v, HV_X86_RIP, rip + 2);
    Wreg(v, HV_X86_RCX, rip + 2);
    Wreg(v, HV_X86_R11, flags);
    Wreg(v, HV_X86_RAX, static_cast<uint64_t>(ret));
    return true;
  }

  if (require_fast_bypass && !amdhv_lkd_fast_bypass_ok(gt->task, rip + 2)) {
    lkd_mm_guard_close_all();
    lkd_set_current(nullptr);
    return false;
  }

  // Run the normal LKD entry including syscall user dispatch. Its SUD check
  // obtains post-SYSCALL RIP from OpGetRegs. No allowlisted call can replace
  // the context, install a tracer, restart or exit.
  lkd_sysreq rq{};
  rq.nr = nr;
  if (nargs >= 1) rq.a[0] = have_a0 ? pre_a0 : Rreg(v, HV_X86_RDI);
  if (nargs >= 2) rq.a[1] = have_a1 ? pre_a1 : Rreg(v, HV_X86_RSI);
  if (nargs >= 3) rq.a[2] = have_a2 ? pre_a2 : Rreg(v, HV_X86_RDX);
  if (nargs >= 4) rq.a[3] = Rreg(v, HV_X86_R10);
  if (nargs >= 5) rq.a[4] = Rreg(v, HV_X86_R8);
  if (nargs >= 6) rq.a[5] = Rreg(v, HV_X86_R9);

  gt->regs.rip = rip + 2;
  gt->regs.orig_rax = nr;
  tls_gt = gt;
  int64_t ret;
  const auto disp = lkd_syscall(gt->task, &rq, &ret);
  tls_gt = nullptr;
  lkd_set_current(nullptr);
  if (disp == LKD_RESTART) {
    return false;
  }
  if (disp != LKD_RETURN) {
    fprintf(stderr, "[amdhv] unexpected inline syscall %llu disposition %d\n", nr, disp);
    abort();
  }
  if (g_profile) CountSyscall(nr, true);
  Wreg(v, HV_X86_RIP, rip + 2);
  Wreg(v, HV_X86_RCX, rip + 2);
  Wreg(v, HV_X86_R11, flags);
  Wreg(v, HV_X86_RAX, static_cast<uint64_t>(ret));
  return true;
}

// Fast exits remain on the owning worker. Check the same absolute deadline
// across CPUID/EPT loops too, so neither compute nor exit storms starve the FIFO.
SliceExit ExecuteVcpuSlice(GuestThread* gt, hv_vcpuid_t v, unsigned slot,
                           WorkerVcpuCache& cache, ShortWaitSlot& sw,
                           const std::atomic<bool>& fork_pending,
                           const std::atomic<unsigned>& queued) {
  SliceExit out{};
  if (gt->kick_requested.load() || lkd_signal_pending(gt->task)) {
    out.kind = SliceKind::SignalCheck;
    return out;
  }
  VmMem& mem = Engine::Instance().Mem();
  if (mem.VvarGva())
    SyncVdsoData(mem.VvarPage(), false);

  if (gt->tls_desc[0] != cache.tls_desc[0] ||
      gt->tls_desc[1] != cache.tls_desc[1] ||
      gt->tls_desc[2] != cache.tls_desc[2]) {
    mem.LoadTls(slot, gt->tls_desc);
    memcpy(cache.tls_desc, gt->tls_desc, sizeof(cache.tls_desc));
  }
  FlushRegsToVcpu(gt, v, cache);
  const bool fp_cached = (cache.last_gt_uid == gt->uid && cache.last_fp_gen == gt->fp_gen);
  if (!fp_cached) {
    const auto rc = hv_vcpu_write_fpstate(v, gt->fp_buf, sizeof(gt->fp_buf));
    if (rc != HV_SUCCESS) {
      cache.last_gt_uid = 0;
      return {.kind = SliceKind::RunError, .hv_rc = rc};
    }
  }
  cache.last_gt_uid = gt->uid;
  cache.last_fp_gen = gt->fp_gen;
  cache.last_reg_gen = gt->single_step ? 0 : gt->reg_gen;

  uint64_t spin_count = 0;
  const uint64_t slice_start = mach_absolute_time();
  const uint64_t deadline = slice_start + g_slice_ticks;
  for (;;) {
    if (++spin_count == 50000) {
      fprintf(stderr, "[amdhv] warn: tid %d spun 50000 exits in ExecuteVcpuSlice rip=%#llx reason=%llu gpa=%#llx qual=%#llx\n",
              gt->tid, (unsigned long long)Rreg(v, HV_X86_RIP),
              (unsigned long long)(Rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFFULL),
              (unsigned long long)Rvmcs(v, VMCS_GUEST_PHYSICAL_ADDRESS),
              (unsigned long long)Rvmcs(v, VMCS_RO_EXIT_QUALIFIC));
    }
    // Publish before rechecking the flag. A racing kick either sees the
    // vCPU or is observed here, including kicks received while queued.
    gt->active_vcpu.store(static_cast<int>(v));
    if (gt->kick_requested.load() || lkd_signal_pending(gt->task)) {
      gt->active_vcpu.store(-1);
      out.kind = SliceKind::SignalCheck;
      if (spin_count == 1) return out; // no VM entry, snapshot still current
      break;
    }
    if (spin_count > 1 && (fork_pending.load() || mach_absolute_time() >= deadline)) {
      gt->active_vcpu.store(-1);
      break;
    }
    auto rc = hv_vcpu_run_until(v, deadline);
    if (rc == HV_UNSUPPORTED)
      rc = hv_vcpu_run(v); // AMDHV also bounds a plain run to 10 ms.
    gt->active_vcpu.store(-1);
    if (rc != HV_SUCCESS)
      return {.kind = SliceKind::RunError, .hv_rc = rc};

    const uint64_t reason = Rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFFULL;
    if (reason == VMX_REASON_VMX_TIMER_EXPIRED)
      break;
    if (reason == VMX_REASON_IRQ) {
      // If kicked while in VMRUN, break immediately without re-entering guest.
      if (gt->kick_requested.load(std::memory_order_acquire) || lkd_signal_pending(gt->task)) {
        out.kind = SliceKind::SignalCheck;
        break;
      }
      continue;
    }

    if (reason == VMX_REASON_EPT_VIOLATION) {
      const uint64_t gpa  = Rvmcs(v, VMCS_GUEST_PHYSICAL_ADDRESS);
      const uint64_t qual = Rvmcs(v, VMCS_RO_EXIT_QUALIFIC);
      const bool is_write = (qual & 2ULL) != 0;
      const bool is_exec  = (qual & 4ULL) != 0;

      const FaultResult fr = mem.HandleEptViolation(gt->task, gpa, is_write, is_exec);
      if (fr == FaultResult::MappedOk)
        continue;

      out.kind = SliceKind::EptFault;
      out.gpa = gpa;
      out.qual = qual;
      out.fault_res = fr;
      break;
    }

    if (reason == VMX_REASON_CPUID) {
      const uint32_t leaf    = static_cast<uint32_t>(Rreg(v, HV_X86_RAX));
      const uint32_t subleaf = static_cast<uint32_t>(Rreg(v, HV_X86_RCX));
      uint32_t r[4] = {};
      Engine::FillGuestCpuid(leaf, subleaf, r);
      Wreg(v, HV_X86_RAX, r[0]);
      Wreg(v, HV_X86_RBX, r[1]);
      Wreg(v, HV_X86_RCX, r[2]);
      Wreg(v, HV_X86_RDX, r[3]);
      uint64_t ilen = Rvmcs(v, VMCS_RO_VMEXIT_INSTR_LEN);
      Wreg(v, HV_X86_RIP, Rreg(v, HV_X86_RIP) + (ilen ? ilen : 2));
      continue;
    }

    if (reason == VMX_REASON_XSETBV) {
      // XSETBV is privileged. A CPL3 task cannot change Linux's XCR0.
      out.kind = SliceKind::Exception;
      out.vec = 13;
      out.err = 0;
      break;
    }

    if (reason == VMX_REASON_RDMSR) {
      const uint32_t msr = static_cast<uint32_t>(Rreg(v, HV_X86_RCX));
      uint64_t val = (msr == MSR_TSC_AUX) ? static_cast<uint64_t>(slot) : 0ULL;
      Wreg(v, HV_X86_RAX, val & 0xFFFFFFFFULL);
      Wreg(v, HV_X86_RDX, val >> 32);
      uint64_t ilen = Rvmcs(v, VMCS_RO_VMEXIT_INSTR_LEN);
      Wreg(v, HV_X86_RIP, Rreg(v, HV_X86_RIP) + (ilen ? ilen : 2));
      continue;
    }

    if (reason == VMX_REASON_EXC_NMI) {
      const uint64_t intr = Rvmcs(v, VMCS_RO_VMEXIT_IRQ_INFO);
      if ((intr & 0xFFU) == 6 && g_inline &&
          TryInlineSyscall(gt, v, sw, deadline, fork_pending, queued))
        continue; // Same slice deadline. Recheck kicks and signals before entry.
      out.kind = SliceKind::Exception;
      out.vec  = static_cast<uint32_t>(intr & 0xFFU);
      out.err  = Rvmcs(v, VMCS_RO_VMEXIT_IRQ_ERROR);
      if (out.vec == 14)
        out.cr2 = Rvmcs(v, VMCS_RO_GUEST_LIN_ADDR);
      break;
    }

    out.kind   = SliceKind::RunError;
    out.reason = reason;
    out.qual   = Rvmcs(v, VMCS_RO_EXIT_QUALIFIC);
    break;
  }

  const bool debug_exit = (out.kind == SliceKind::Exception && out.vec == 1);
  SyncRegsFromVcpu(gt, v, debug_exit, cache);
  const auto rc = hv_vcpu_read_fpstate(v, gt->fp_buf, sizeof(gt->fp_buf));
  if (rc != HV_SUCCESS) {
    cache.last_gt_uid = 0;
    return {.kind = SliceKind::RunError, .hv_rc = rc};
  }
  ++gt->fp_gen;
  ++gt->reg_gen;
  cache.last_gt_uid = gt->uid;
  cache.last_fp_gen = gt->fp_gen;
  cache.last_reg_gen = (debug_exit || gt->single_step) ? 0 : gt->reg_gen;
  gt->last_slice_short = (out.kind == SliceKind::Exception &&
                          (mach_absolute_time() - slice_start) < g_short_slice_ticks);
  return out;
}

// Single sender and single receiver. Publish with release, park only if the
// other side hasn't arrived. A kick may interrupt the wait at any time.
class PoolEvent {
public:
  void Wait(unsigned spins) {
    for (unsigned i = 0; i < spins; ++i) {
      if (state_.load(std::memory_order_acquire) == kReady) {
        state_.store(0, std::memory_order_relaxed);
        return;
      }
      _mm_pause();
    }
    uint32_t expected = 0;
    if (state_.compare_exchange_strong(expected, kParked, std::memory_order_acquire)) {
      while (state_.load(std::memory_order_acquire) != kReady)
        os_sync_wait_on_address(&state_, kParked, sizeof(state_), OS_SYNC_WAIT_ON_ADDRESS_NONE);
    }
    state_.store(0, std::memory_order_relaxed);
  }

  void Post() {
    // The receiver may retire its stack frame as soon as it sees kReady.
    // After publication only the address (kernel wake key) may be used.
    void* key = &state_;
    if (state_.exchange(kReady, std::memory_order_release) == kParked)
      os_sync_wake_by_address_any(key, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
  }

private:
  static constexpr uint32_t kParked = 1, kReady = 2;
  std::atomic<uint32_t> state_{0};
};

struct PoolJob {
  GuestThread* gt;
  PoolJob* next = nullptr;
  SliceExit result{};
  PoolEvent ready{};
};

struct IdleWorker {
  IdleWorker* next = nullptr;
  PoolJob* job = nullptr;
  PoolEvent assigned{};
};

class VcpuPool {
public:
  SliceExit RunSlice(GuestThread* gt) {
    PoolJob job{.gt = gt};
    IdleWorker* target = nullptr;
    bool need_preempt = false;
    {
      std::lock_guard lock(mtx_);
      if (idle_ && !fork_pending_) {
        target = AssignLocked(&job);
      } else {
        if (tail_) tail_->next = &job;
        else head_ = &job;
        tail_ = &job;
        queued_.fetch_add(1, std::memory_order_seq_cst);
        if (!fork_pending_) {
          StartWorkersLocked();
          need_preempt = (workers_ + starting_ >= g_worker_limit) || (starting_ == 0);
        }
      }
    }
    if (target) target->assigned.Post();
    else if (need_preempt) PreemptOneShortWaiter();
    // Spin briefly only when handed off immediately and the thread's recent
    // slices completed rapidly; long compute slices and queued jobs park immediately.
    job.ready.Wait((target && gt->last_slice_short) ? 256 : 0);
    return job.result;
  }

  void PauseForFork() {
    std::unique_lock lock(mtx_);
    fork_cv_.wait(lock, [&] { return !fork_pending_; });
    fork_pending_.store(true, std::memory_order_seq_cst);
    PreemptAllShortWaiters();
    fork_cv_.wait(lock, [&] { return !running_ && !starting_; });
  }

  bool PreemptTask(lkd_task* target) {
    for (unsigned i = 0; i < g_worker_limit; ++i) {
      auto& sw = short_wait_[i];
      if (!sw.active.load(std::memory_order_seq_cst)) continue;
      os_unfair_lock_lock(&sw.lk);
      if (sw.task == target) {
        sw.preempt.store(1, std::memory_order_seq_cst);
        lkd_futex_preempt_wake(target);
        os_unfair_lock_unlock(&sw.lk);
        return true;
      }
      os_unfair_lock_unlock(&sw.lk);
    }
    return false;
  }

  void ResumeParent() {
    std::lock_guard lock(mtx_);
    fork_pending_ = false;
    while (idle_ && head_) AssignLocked(PopLocked())->assigned.Post();
    StartWorkersLocked();
    fork_cv_.notify_all();
  }

  void Shutdown() {
    // Group exit can precede the last sibling pthread. Block new entries
    // permanently, then retire each HVF handle on its creating pthread.
    PauseForFork();
    std::unique_lock lock(mtx_);
    while (idle_) {
      auto* w = idle_;
      idle_ = w->next;
      w->job = nullptr;
      w->assigned.Post();
    }
    fork_cv_.wait(lock, [&] { return !workers_; });
  }

private:
  static void* WorkerMain(void* arg) {
    static_cast<VcpuPool*>(arg)->WorkerLoop();
    return nullptr;
  }

  // Prefer the thread's last vCPU worker (warm register/FP cache + VMCS locality),
  // falling back to most recently idle worker. Overflow jobs stay FIFO.
  IdleWorker* AssignLocked(PoolJob* job) {
    IdleWorker** pp = &idle_;
    if (void* pref = job->gt->last_worker) {
      for (IdleWorker** cur = &idle_; *cur; cur = &(*cur)->next) {
        if (*cur == pref) {
          pp = cur;
          break;
        }
      }
    }
    auto* target = *pp;
    *pp = target->next;
    target->job = job;
    ++running_; // Includes work assigned but not yet received at fork.
    return target;
  }

  PoolJob* PopLocked() {
    auto* job = head_;
    head_ = job->next;
    if (!head_) tail_ = nullptr;
    queued_.fetch_sub(1, std::memory_order_release);
    return job;
  }

  void StartWorkersLocked() {
    while (workers_ + starting_ < g_worker_limit && starting_ < queued_) {
      pthread_t th;
      int e = pthread_create(&th, nullptr, WorkerMain, this);
      if (e) {
        fprintf(stderr, "[amdhv] worker pthread_create: %s\n", strerror(e));
        if (!workers_ && !starting_) FailQueueLocked(HV_ERROR);
        break;
      }
      ++starting_;
      pthread_detach(th);
    }
  }

  void FailQueueLocked(hv_return_t rc) {
    while (head_) {
      auto* job = PopLocked();
      job->result = {.kind = SliceKind::RunError, .hv_rc = rc};
      job->ready.Post();
    }
  }

  void PreemptOneShortWaiter() {
    const unsigned start = preempt_cursor_.fetch_add(1, std::memory_order_relaxed);
    for (unsigned step = 0; step < g_worker_limit; ++step) {
      const unsigned i = (start + step) % g_worker_limit;
      auto& sw = short_wait_[i];
      if (!sw.active.load(std::memory_order_seq_cst)) continue;
      bool claimed = false;
      os_unfair_lock_lock(&sw.lk);
      if (lkd_task* t = sw.task) {
        if (sw.preempt.exchange(1, std::memory_order_seq_cst) == 0) {
          lkd_futex_preempt_wake(t);
          claimed = true;
        }
      }
      os_unfair_lock_unlock(&sw.lk);
      if (claimed) return;
    }
  }

  void PreemptAllShortWaiters() {
    for (unsigned i = 0; i < g_worker_limit; ++i) {
      auto& sw = short_wait_[i];
      if (!sw.active.load(std::memory_order_seq_cst)) continue;
      os_unfair_lock_lock(&sw.lk);
      if (lkd_task* t = sw.task) {
        sw.preempt.store(1, std::memory_order_seq_cst);
        lkd_futex_preempt_wake(t);
      }
      os_unfair_lock_unlock(&sw.lk);
    }
  }

  void WorkerLoop() {
    IdleWorker self;
    hv_vcpuid_t v = 0;
    hv_return_t rc = Engine::Instance().Mem().EnsureVmCreated();
    if (rc == HV_SUCCESS)
      rc = hv_vcpu_create(&v, HV_VCPU_DEFAULT);
    std::unique_lock lock(mtx_);
    --starting_;
    if (rc != HV_SUCCESS) {
      fprintf(stderr, "[amdhv] worker vm/vcpu create failed: %#x\n", (unsigned)rc);
      if (!workers_ && !starting_) FailQueueLocked(rc);
      else if (head_) PreemptAllShortWaiters();
      fork_cv_.notify_all();
      return;
    }
    const unsigned slot = workers_++;
    ConfigureVcpuCommon(v, slot);
    WorkerVcpuCache cache{};
    if (Engine::Instance().Opt().trace)
      fprintf(stderr, "[amdhv] pid=%d vCPU worker %u/%u id=%u\n",
              getpid(), workers_, g_worker_limit, v);

    PoolJob* completed = nullptr;
    bool completed_fast_host = false;
    for (;;) {
      PoolJob* next = nullptr;
      if (head_ && !fork_pending_) {
        next = PopLocked();
        ++running_;
      } else {
        self.next = idle_;
        idle_ = &self;
        if (fork_pending_ && !running_ && !starting_) fork_cv_.notify_all();
      }
      lock.unlock();
      if (completed) completed->ready.Post();
      if (!next) {
        // Spin briefly only if the thread we just handed off has been doing
        // fast non-blocking host syscalls; park immediately for sleeping threads.
        self.assigned.Wait((completed && completed_fast_host) ? 256 : 0);
        next = self.job;
        if (!next) {
          hv_vcpu_destroy(v);
          lock.lock();
          if (!--workers_) fork_cv_.notify_all();
          return;
        }
      }
      next->gt->last_worker = &self;
      next->result = ExecuteVcpuSlice(next->gt, v, slot, cache, short_wait_[slot], fork_pending_, queued_);
      completed_fast_host = next->gt->last_host_fast;
      completed = next;
      lock.lock();
      --running_;
    }
  }

  std::mutex mtx_;
  std::condition_variable fork_cv_;
  IdleWorker* idle_ = nullptr;
  PoolJob* head_ = nullptr;
  PoolJob* tail_ = nullptr;
  unsigned workers_ = 0, starting_ = 0, running_ = 0;
  std::atomic<unsigned> queued_{0};
  std::atomic<bool> fork_pending_{false};
  std::atomic<unsigned> preempt_cursor_{0};
  ShortWaitSlot short_wait_[kMaxPoolWorkers]{};
};

// Lifetime is the VM's. The last LKD task exits the process via _exit().
VcpuPool g_pool;

[[noreturn]] void EndGuestThread(GuestThread* gt) {
  {
    std::lock_guard lock(g_kick_lock);
    lkd_task_set_engine_data(gt->task, nullptr);
  }
  int status = 0;
  if (lkd_task_release(gt->task, &status)) {
    g_pool.Shutdown();
    Engine::Instance().Mem().Shutdown();
    fflush(nullptr);
    _exit(status);
  }
  tls_gt = nullptr;
  delete gt;
  pthread_exit(nullptr);
}

void DeliverPendingSignals(GuestThread* gt) {
  gt->kick_requested.exchange(false);
  while (lkd_signal_pending(gt->task)) {
    const int r = lkd_signal_next(gt->task);
    if (Engine::Instance().Opt().trace_signals) {
      fprintf(stderr, "[amdhv] tid %d lkd_signal_next = %d, rip=%#llx\n",
              gt->tid, r, (unsigned long long)gt->regs.rip);
    }
    if (r == 0)
      break;
    if (r < 0)
      EndGuestThread(gt);
  }
}

void KickSignalHandler(int, siginfo_t*, void*) {
  // No-op: exists solely to interrupt blocking host syscalls (EINTR) in liblkd.
}

// ---- lkd_engine_ops implementations ----

int OpGetRegs(lkd_task* t, lkd_regs* out) {
  GuestThread* gt = GT(t);
  if (!gt || gt != tls_gt) return -LX_ESRCH;
  *out = gt->regs;
  return 0;
}

int OpSetRegs(lkd_task* t, const lkd_regs* in) {
  GuestThread* gt = GT(t);
  if (!gt || gt != tls_gt) return -LX_ESRCH;
  gt->regs = *in;
  ++gt->reg_gen;
  return 0;
}

int OpGetFp(lkd_task* t, int kind, void* buf, size_t* len) {
  GuestThread* gt = GT(t);
  if (!gt || gt != tls_gt) return -LX_ESRCH;
  const size_t full = (kind == LKD_FP_FXSAVE) ? sizeof(Linux::FxSave)
                    : (kind == LKD_FP_XSAVE)  ? kXsaveBytes
                                              : 0;
  if (!full) return -LX_EINVAL;
  Linux::XState xs;
  SaveLinuxXState(gt, &xs);
  memcpy(buf, &xs, std::min(*len, full));
  *len = full;
  return 0;
}

int OpSetFp(lkd_task* t, int kind, const void* buf, size_t len) {
  GuestThread* gt = GT(t);
  if (!gt || gt != tls_gt) return -LX_ESRCH;
  const size_t full = (kind == LKD_FP_FXSAVE) ? sizeof(Linux::FxSave)
                    : (kind == LKD_FP_XSAVE)  ? kXsaveBytes
                                              : 0;
  if (!full) return -LX_EINVAL;
  Linux::XState xs;
  SaveLinuxXState(gt, &xs);
  memcpy(&xs, buf, std::min(len, full));
  RestoreLinuxXState(gt, &xs);
  ++gt->fp_gen;
  return 0;
}

void OpKick(lkd_task* t) {
  // Serialize retirement with pthread_kill: an exited pthread's handle
  // may already refer to another task. A late vCPU IRQ is harmless, since
  // a worker checks only its current task's pending flags.
  std::lock_guard lock(g_kick_lock);
  GuestThread* gt = GT(t);
  if (!gt || gt == tls_gt) return;
  gt->kick_requested.store(true, std::memory_order_seq_cst);
  const int vid = gt->active_vcpu.load(std::memory_order_seq_cst);
  if (vid >= 0) {
    hv_vcpuid_t v = static_cast<hv_vcpuid_t>(vid);
    hv_vcpu_interrupt(&v, 1);
  }
  (void)g_pool.PreemptTask(t);
  pthread_kill(gt->host_pthread, kKickSignal);
}

void* SpawnedThreadMain(void* arg) {
  Engine::Instance().RunThreadLoop(static_cast<GuestThread*>(arg));
  return nullptr;
}

int OpSpawnThread(lkd_task* child, const lkd_regs* start) {
  auto* gt = new GuestThread();
  gt->uid = NextGuestThreadUid();
  gt->task = child;
  gt->tid = lkd_task_tid(child);
  gt->regs = *start; // includes CLONE_SETTLS and the child's stack
  gt->xcr0 = tls_gt->xcr0;
  memcpy(gt->fp_buf, tls_gt->fp_buf, sizeof(gt->fp_buf));
  memcpy(gt->tls_desc, tls_gt->tls_desc, sizeof(gt->tls_desc));
  memcpy(gt->tls_base, tls_gt->tls_base, sizeof(gt->tls_base));
  memcpy(gt->tls_limit, tls_gt->tls_limit, sizeof(gt->tls_limit));

  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 8ULL << 20);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_t th;
  int e = pthread_create(&th, &attr, SpawnedThreadMain, gt);
  pthread_attr_destroy(&attr);
  if (e != 0) {
    delete gt;
    return -LX_EAGAIN;
  }
  return 0;
}

void OpInvalidateCode(uint64_t /*gva*/, uint64_t /*len*/) {
  // Native x86-64 hardware snoops D-cache -> I-cache; NPT updates happen via mm hooks.
}

int OpFrameBuild(lkd_task* t, const lkd_delivery* d) {
  GuestThread* gt = GT(t);
  if (!gt || gt != tls_gt) return -LX_ESRCH;
  lkd_regs& r = gt->regs;

  const bool fault = (gt->fault_signal == d->signo) &&
                     gt->fault_trapno != Linux::TRAP_DB &&
                     gt->fault_trapno != Linux::TRAP_BP &&
                     gt->fault_trapno != Linux::TRAP_OF;
  const uint64_t eflags = (r.eflags & ~RFLAGS_RF) | (fault ? RFLAGS_RF : 0);

  uint64_t sp = d->use_altstack ? (d->altstack.ss_sp + d->altstack.ss_size) : (r.rsp - 128);
  sp -= sizeof(Linux::XState);
  sp &= ~63ULL;
  const uint64_t fp_addr = sp;
  sp -= sizeof(Linux::RtSigFrame);
  sp = (sp & ~15ULL) - 8;
  const uint64_t frame_addr = sp;

  Linux::RtSigFrame fr{};
  fr.pretcode = (d->flags & LX_SA_RESTORER) ? d->restorer : 0;
  fr.uc.uc_flags = Linux::UC_FP_XSTATE | Linux::UC_SIGCONTEXT_SS | Linux::UC_STRICT_RESTORE_SS;
  fr.uc.uc_stack.Sp = d->altstack.ss_sp;
  fr.uc.uc_stack.Flags = d->altstack.ss_flags;
  fr.uc.uc_stack.Size = d->altstack.ss_size;

  auto& sc = fr.uc.uc_mcontext;
  sc.r8 = r.r8; sc.r9 = r.r9; sc.r10 = r.r10; sc.r11 = r.r11;
  sc.r12 = r.r12; sc.r13 = r.r13; sc.r14 = r.r14; sc.r15 = r.r15;
  sc.rdi = r.rdi; sc.rsi = r.rsi; sc.rbp = r.rbp; sc.rbx = r.rbx;
  sc.rdx = r.rdx; sc.rax = r.rax; sc.rcx = r.rcx; sc.rsp = r.rsp;
  sc.rip = r.rip;
  sc.eflags = eflags;
  sc.cs = static_cast<uint16_t>(r.cs);
  sc.gs = static_cast<uint16_t>(r.gs);
  sc.fs = static_cast<uint16_t>(r.fs);
  sc.ss = static_cast<uint16_t>(r.ss);
  sc.err = gt->fault_err;
  sc.trapno = gt->fault_trapno;
  sc.cr2 = (gt->fault_trapno == Linux::TRAP_PF) ? gt->fault_addr : 0;
  sc.fpstate = fp_addr;
  fr.uc.uc_sigmask = d->old_mask;
  static_assert(sizeof(fr.info) == sizeof(d->info));
  memcpy(&fr.info, &d->info, sizeof(fr.info));

  Linux::XState xs;
  SaveLinuxXState(gt, &xs);
  if (lkd_user_write(fp_addr, &xs, sizeof(xs)) != 0 ||
      lkd_user_write(frame_addr, &fr, sizeof(fr)) != 0) {
    return -LX_EFAULT;
  }

  r.rip = d->handler;
  r.rsp = frame_addr;
  r.rax = 0;
  r.rdi = static_cast<uint64_t>(d->signo);
  r.rsi = frame_addr + offsetof(Linux::RtSigFrame, info);
  r.rdx = frame_addr + offsetof(Linux::RtSigFrame, uc);
  r.cs = kLinuxUserCs64;
  r.ss = kLinuxUserDs;
  r.eflags &= ~(RFLAGS_DF | RFLAGS_RF | RFLAGS_TF);

  InitCleanFpState(gt->fp_buf);
  ++gt->fp_gen;
  ++gt->reg_gen;

  gt->fault_err = gt->fault_trapno = gt->fault_addr = 0;
  gt->fault_signal = 0;
  return 0;
}

int OpFrameRestore(lkd_task* t, uint64_t* saved_mask, struct lx_stack_t* saved_stack) {
  GuestThread* gt = GT(t);
  if (!gt || gt != tls_gt) return -LX_ESRCH;
  lkd_regs& r = gt->regs;

  const uint64_t frame_addr = r.rsp - sizeof(uint64_t);
  Linux::RtSigFrame fr{};
  if (lkd_user_read(frame_addr, &fr, sizeof(fr)) != 0)
    return -LX_EFAULT;
  const auto& sc = fr.uc.uc_mcontext;

  Linux::XState xs{};
  if (sc.fpstate && lkd_user_read(sc.fpstate, &xs, sizeof(xs)) != 0)
    return -LX_EFAULT;

  r.r8 = sc.r8; r.r9 = sc.r9; r.r10 = sc.r10; r.r11 = sc.r11;
  r.r12 = sc.r12; r.r13 = sc.r13; r.r14 = sc.r14; r.r15 = sc.r15;
  r.rdi = sc.rdi; r.rsi = sc.rsi; r.rbp = sc.rbp; r.rbx = sc.rbx;
  r.rdx = sc.rdx; r.rax = sc.rax; r.rcx = sc.rcx; r.rsp = sc.rsp;
  r.rip = sc.rip;
  r.cs = sc.cs ? sc.cs : kLinuxUserCs64;
  r.ss = sc.ss ? sc.ss : kLinuxUserDs;
  r.fs = sc.fs;
  r.gs = sc.gs;
  r.eflags = (sc.eflags & 0x254dd5ULL) | 0x202ULL;

  if (sc.fpstate) {
    RestoreLinuxXState(gt, &xs);
    ++gt->fp_gen;
  }
  ++gt->reg_gen;

  *saved_mask = fr.uc.uc_sigmask;
  saved_stack->ss_sp = fr.uc.uc_stack.Sp;
  saved_stack->ss_flags = fr.uc.uc_stack.Flags;
  saved_stack->ss_size = fr.uc.uc_stack.Size;
  return 0;
}

int OpExecImage(lkd_task* t, const struct lkd_exec_image* img) {
  GuestThread* gt = GT(t);
  if (!gt || gt != tls_gt) return -LX_ESRCH;

  Engine& eng = Engine::Instance();
  eng.Mem().SetVvarGva(0);
  eng.Mem().UnmapAllGuest();

  LoadRequest req;
  req.guest_path = img->guest_path;
  req.exec_fn = img->original_path ? img->original_path : img->guest_path;
  for (int i = 0; i < img->argc && img->argv[i]; ++i)
    req.argv.emplace_back(img->argv[i]);
  for (char** e = img->envp; e && *e; ++e)
    req.envp.emplace_back(*e);
  req.stack_top = eng.StackTop();
  req.hwcap = Engine::GuestHwCap();
  req.enable_vdso = eng.VdsoEnabled();

  LoadResult res{};
  std::string err;
  if (!LoadProgram(t, req, &res, &err)) {
    fprintf(stderr, "[amdhv] execve %s: %s\n", img->guest_path, err.c_str());
    return -LX_ENOEXEC;
  }
  eng.Mem().SetVvarGva(res.vvar_gva);
  if (res.vvar_gva)
    SyncVdsoData(eng.Mem().VvarPage(), true);

  memset(&gt->regs, 0, sizeof(gt->regs));
  gt->regs.rip = res.entry_rip;
  gt->regs.rsp = res.initial_rsp;
  gt->regs.cs = kLinuxUserCs64;
  gt->regs.ss = kLinuxUserDs;
  gt->regs.ds = kLinuxUserDs;
  gt->regs.es = kLinuxUserDs;
  gt->regs.eflags = 0x202ULL;

  InitCleanFpState(gt->fp_buf);
  ++gt->fp_gen;
  ++gt->reg_gen;
  gt->xcr0 = kGuestXcr0;
  gt->single_step = false;
  memset(gt->dr, 0, sizeof(gt->dr));
  gt->dr[6] = 0xffff0ff0;
  gt->dr[7] = 0x400;
  memset(gt->tls_desc, 0, sizeof(gt->tls_desc));
  memset(gt->tls_base, 0, sizeof(gt->tls_base));
  memset(gt->tls_limit, 0, sizeof(gt->tls_limit));
  gt->fault_err = gt->fault_trapno = gt->fault_addr = 0;
  gt->fault_signal = 0;
  return 0;
}

void OpForkPrepare(lkd_task*) {
  // Once workers drain, only shadow invalidations are possible. Do not
  // hold the NPT mutex while LKD takes its VMA locks in the opposite order.
  g_pool.PauseForFork();
  Engine::Instance().Mem().UnmapAllGuest();
}

void OpForkParent(lkd_task*, pid_t) {
  g_pool.ResumeParent();
}

void OpForkChild(lkd_task* t) {
  // Darwin's inherited condition variables may contain vanished waiters.
  // No worker, queue link, or HVF identifier is valid in this process.
  new (&g_pool) VcpuPool();
  new (&g_kick_lock) std::mutex();
  if (!Engine::Instance().Mem().ResetAfterForkChild())
    _exit(127);
  GuestThread* gt = GT(t);
  gt->tid = lkd_task_tid(t);
  gt->host_pthread = pthread_self();
  gt->active_vcpu.store(-1);
  gt->kick_requested.store(false);
  gt->last_worker = nullptr;
  ++gt->fp_gen;
  ++gt->reg_gen;
}

int OpSetSingleStep(lkd_task* t, int enable) {
  GuestThread* gt = GT(t);
  if (!gt || gt != tls_gt) return -LX_ESRCH;
  if (gt->single_step && !enable)
    gt->regs.eflags &= ~RFLAGS_TF;
  gt->single_step = (enable != 0);
  ++gt->reg_gen;
  return 0;
}

int OpSudShortcut(lkd_task* t, uint64_t nr) {
  if (static_cast<uint32_t>(nr) != 0xffffffffU)
    return 0;
  GuestThread* gt = GT(t);
  if (!gt || (gt->regs.eflags & RFLAGS_TF))
    return 0;
  const uint64_t teb = gt->regs.gs_base;
  if (!teb)
    return 0;
  uint64_t cb_ptr = 0, cb = 0, sys_frame = 0;
  if (lkd_user_read(teb + 0x330, &cb_ptr, sizeof(cb_ptr)) != 0 ||
      (cb_ptr && lkd_user_read(cb_ptr, &cb, sizeof(cb)) != 0) ||
      (cb && lkd_user_read(teb + 0x378, &sys_frame, sizeof(sys_frame)) != 0)) {
    return 0;
  }
  const uint64_t ret_rip = gt->regs.rip;
  gt->regs.rax = 0xc000001cULL;
  gt->regs.r11 = gt->regs.eflags;
  if (cb) {
    gt->regs.r10 = ret_rip;
    gt->regs.rcx = sys_frame;
    gt->regs.rdx = 0x10000ULL;
    gt->regs.rip = cb;
  } else {
    gt->regs.rcx = ret_rip;
    gt->regs.rdx = 0;
  }
  ++gt->reg_gen;
  return 1;
}

void HandleIa32Int80(GuestThread* gt) {
  struct UserDesc32 {
    uint32_t entry_number;
    uint32_t base_addr;
    uint32_t limit;
    uint32_t flags;
  };
  const uint32_t nr = static_cast<uint32_t>(gt->regs.rax);
  const uint64_t ptr = static_cast<uint32_t>(gt->regs.rbx);
  int64_t ret = -LX_ENOSYS;

  if (nr == 243 /* set_thread_area */) {
    UserDesc32 ud{};
    if (lkd_user_read(ptr, &ud, sizeof(ud)) != 0) {
      ret = -LX_EFAULT;
    } else {
      int entry = static_cast<int>(ud.entry_number);
      if (entry == -1) {
        entry = 12;
        for (int i = 0; i < 3; ++i) {
          if (gt->tls_base[i] == 0 && gt->tls_limit[i] == 0) {
            entry = 12 + i;
            break;
          }
        }
        ud.entry_number = static_cast<uint32_t>(entry);
        lkd_user_write(ptr, &ud, sizeof(ud));
      }
      if (entry >= 12 && entry <= 14) {
        const unsigned idx = static_cast<unsigned>(entry);
        gt->tls_base[idx - 12] = ud.base_addr;
        gt->tls_limit[idx - 12] = ud.limit;
        const uint32_t base = ud.base_addr;
        const uint32_t lim  = ud.limit & 0xFFFFFU;
        const uint64_t gran = (ud.flags & (1U << 3)) ? (1ULL << 55) : 0;
        const uint64_t db   = (ud.flags & (1U << 0)) ? (1ULL << 54) : 0;
        const uint64_t desc =
            (lim & 0xFFFFULL) |
            ((static_cast<uint64_t>(base) & 0xFFFFFFULL) << 16) |
            (0xF3ULL << 40) |
            ((static_cast<uint64_t>(lim >> 16) & 0xFULL) << 48) |
            db | gran |
            ((static_cast<uint64_t>(base >> 24) & 0xFFULL) << 56);
        gt->tls_desc[idx - 12] = desc;
        ret = 0;
      } else {
        ret = -LX_EINVAL;
      }
    }
  } else if (nr == 244 /* get_thread_area */) {
    UserDesc32 ud{};
    if (lkd_user_read(ptr, &ud, sizeof(ud)) != 0) {
      ret = -LX_EFAULT;
    } else if (ud.entry_number >= 12 && ud.entry_number <= 14) {
      ud.base_addr = static_cast<uint32_t>(gt->tls_base[ud.entry_number - 12]);
      ud.limit     = gt->tls_limit[ud.entry_number - 12];
      lkd_user_write(ptr, &ud, sizeof(ud));
      ret = 0;
    } else {
      ret = -LX_EINVAL;
    }
  }

  gt->regs.rax = static_cast<uint64_t>(ret);
  gt->regs.rip += 2;
  ++gt->reg_gen;
}

const lkd_engine_ops kEngineOps = {
  .size            = sizeof(lkd_engine_ops),
  .get_regs        = OpGetRegs,
  .set_regs        = OpSetRegs,
  .get_fp          = OpGetFp,
  .set_fp          = OpSetFp,
  .kick            = OpKick,
  .spawn_thread    = OpSpawnThread,
  .invalidate_code = OpInvalidateCode,
  .frame_build     = OpFrameBuild,
  .frame_restore   = OpFrameRestore,
  .exec_image      = OpExecImage,
  .fork_prepare    = OpForkPrepare,
  .fork_parent     = OpForkParent,
  .fork_child      = OpForkChild,
  .set_single_step = OpSetSingleStep,
  .sud_shortcut    = OpSudShortcut,
};

} // namespace

Engine& Engine::Instance() {
  static Engine eng;
  return eng;
}

uint32_t Engine::GuestHwCap() {
  uint32_t r[4] = {};
  FillGuestCpuid(1, 0, r);
  return r[3];
}

void Engine::FillGuestCpuid(uint32_t leaf, uint32_t subleaf, uint32_t out[4]) {
  unsigned a = 0, b = 0, c = 0, d = 0;
  __cpuid_count(leaf, subleaf, a, b, c, d);

  if (leaf == 1) {
    c &= ~((1U << 31) | (1U << 5) | (1U << 6) | (1U << 17) | (1U << 18) | (1U << 21));
    c |= (1U << 27);
  } else if (leaf == 7 && subleaf == 0) {
    b &= ~((1U << 2) | (1U << 10) |
           (1U << 16) | (1U << 17) | (1U << 21) | (1U << 26) |
           (1U << 27) | (1U << 28) | (1U << 30) | (1U << 31));
    c &= ~((1U << 1) | (1U << 3) | (1U << 4) | (1U << 6) |
           (1U << 7) | (1U << 11) | (1U << 12) | (1U << 14) | (1U << 22));
    d &= ~((1U << 2) | (1U << 3) | (1U << 8) | (1U << 20) | (1U << 23));
  } else if (leaf == 7 && subleaf == 1) {
    a &= ~(1U << 5);
  } else if (leaf == 0xD && subleaf == 0) {
    a = static_cast<uint32_t>(kGuestXcr0);
    b = 832;
    c = 832;
    d = 0;
  } else if (leaf == 0xD && subleaf == 1) {
    a &= ~(1U << 3);
    b = 832;
    c = 0;
    d = 0;
  } else if (leaf == 0x80000001U) {
    c &= ~(1U << 2);
  }

  out[0] = a;
  out[1] = b;
  out[2] = c;
  out[3] = d;
}

bool Engine::Init(const EngineOptions& opt, uint64_t stack_top) {
  mach_timebase_info_data_t tb{};
  mach_timebase_info(&tb);
  g_tb_numer = tb.numer ? tb.numer : 1;
  g_tb_denom = tb.denom ? tb.denom : 1;
  g_slice_ticks = kSliceNs * g_tb_denom / g_tb_numer;
  g_short_slice_ticks = kShortSliceNs * g_tb_denom / g_tb_numer;
  g_fast_host_ticks = kFastHostNs * g_tb_denom / g_tb_numer;
  if (const char* env = getenv("AMDHV_VCPUS")) {
    char* end = nullptr;
    unsigned long n = strtoul(env, &end, 10);
    if (*end || !n || n > kMaxPoolWorkers) {
      fprintf(stderr, "[amdhv] AMDHV_VCPUS must be 1..%u\n", kMaxPoolWorkers);
      return false;
    }
    g_worker_limit = static_cast<unsigned>(n);
  }
  if (const char* env = getenv("AMDHV_INLINE_SYSCALLS")) g_inline = strcmp(env, "0") != 0;
  if (const char* env = getenv("AMDHV_SHORT_WAIT_US")) {
    char* end = nullptr;
    unsigned long us = strtoul(env, &end, 10);
    if (!*end && us <= 2000)
      g_short_wait_ns = static_cast<uint64_t>(us) * 1000ULL;
  }
  if (const char* env = getenv("AMDHV_VDSO")) vdso_enabled_ = strcmp(env, "0") != 0;
  if (const char* env = getenv("AMDHV_PROFILE")) g_profile = strcmp(env, "1") == 0;
  opt_ = opt;
  stack_top_ = stack_top;

  struct sigaction sa{};
  sa.sa_sigaction = KickSignalHandler;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  sigaction(kKickSignal, &sa, nullptr);
  signal(SIGPIPE, SIG_IGN);

  if (!mem_.Init())
    return false;

  const int e = lkd_init(&kEngineOps);
  if (e != 0) {
    fprintf(stderr, "[amdhv] lkd_init failed: %d\n", e);
    return false;
  }

  static const lkd_mm_shadow_ops kShadowOps = {
    .size       = sizeof(lkd_mm_shadow_ops),
    .on_map     = [](uint64_t gva, void* hva, uint64_t len, uint32_t prot) {
      Engine::Instance().Mem().OnMap(gva, hva, len, prot);
    },
    .on_protect = [](uint64_t gva, uint64_t len, uint32_t prot) {
      Engine::Instance().Mem().OnProtect(gva, len, prot);
    },
    .on_unmap   = [](uint64_t gva, uint64_t len) {
      Engine::Instance().Mem().OnUnmap(gva, len);
    },
  };
  lkd_mm_set_shadow_ops(&kShadowOps);
  return true;
}

GuestThread* Engine::CreateMainThread(lkd_task* task, uint64_t entry_rip, uint64_t initial_rsp) {
  auto* gt = new GuestThread();
  gt->uid = NextGuestThreadUid();
  gt->task = task;
  gt->tid = lkd_task_tid(task);
  gt->regs.rip = entry_rip;
  gt->regs.rsp = initial_rsp;
  gt->regs.cs = kLinuxUserCs64;
  gt->regs.ss = kLinuxUserDs;
  gt->regs.ds = kLinuxUserDs;
  gt->regs.es = kLinuxUserDs;
  gt->regs.eflags = 0x202ULL;
  InitCleanFpState(gt->fp_buf);

  return gt;
}

void Engine::RunThreadLoop(GuestThread* gt) {
  tls_gt = gt;
  lkd_set_current(gt->task);
  {
    std::lock_guard<std::mutex> lock(g_kick_lock);
    gt->host_pthread = pthread_self();
    lkd_task_set_engine_data(gt->task, gt);
  }

  for (;;) {
    SliceExit ex = g_pool.RunSlice(gt);

    switch (ex.kind) {
    case SliceKind::Yield:
      gt->last_host_fast = true;
      break;

    case SliceKind::SignalCheck:
      gt->regs.orig_rax = static_cast<uint64_t>(-1);
      DeliverPendingSignals(gt);
      break;

    case SliceKind::EptFault: {
      const bool is_write = (ex.qual & 2ULL) != 0;
      const bool is_exec  = (ex.qual & 4ULL) != 0;
      gt->regs.orig_rax = static_cast<uint64_t>(-1);
      const uint64_t err = Linux::PF_USER | (is_write ? Linux::PF_WRITE : 0) |
                           (is_exec ? Linux::PF_INSTR : 0) |
                           (ex.fault_res == FaultResult::AccErr ? Linux::PF_PROT : 0);
      const int si_code = (ex.fault_res == FaultResult::AccErr) ? Linux::SEGV_ACCERR_ : Linux::SEGV_MAPERR_;
      gt->fault_err    = err;
      gt->fault_trapno = Linux::TRAP_PF;
      gt->fault_addr   = ex.gpa;
      gt->fault_signal = LX_SIGSEGV;

      if (opt_.trace_signals) {
        fprintf(stderr, "[amdhv] tid %d EPT fault gpa=%#llx rip=%#llx %s%s -> SIGSEGV (%s)\n",
                gt->tid, (unsigned long long)ex.gpa, (unsigned long long)gt->regs.rip,
                is_write ? "W" : "R", is_exec ? "X" : "",
                si_code == Linux::SEGV_ACCERR_ ? "ACCERR" : "MAPERR");
      }

      lkd_fault(gt->task, LX_SIGSEGV, si_code, ex.gpa, err, Linux::TRAP_PF);
      DeliverPendingSignals(gt);
      break;
    }

    case SliceKind::Exception: {
      if (ex.vec == 6 /* #UD */) {
        uint8_t insn[2] = {};
        if (lkd_user_read(gt->regs.rip, insn, 2) == 0 && insn[0] == 0x0F && insn[1] == 0x05) {
          lkd_sysreq rq;
          rq.nr   = gt->regs.rax;
          rq.a[0] = gt->regs.rdi;
          rq.a[1] = gt->regs.rsi;
          rq.a[2] = gt->regs.rdx;
          rq.a[3] = gt->regs.r10;
          rq.a[4] = gt->regs.r8;
          rq.a[5] = gt->regs.r9;

          gt->regs.rip += 2;
          gt->regs.rcx = gt->regs.rip;
          gt->regs.r11 = gt->regs.eflags;
          gt->regs.orig_rax = rq.nr;

          int64_t ret = 0;
          if (g_profile) CountSyscall(rq.nr, false);
          const uint64_t t_host = mach_absolute_time();
          const lkd_disp disp = lkd_syscall(gt->task, &rq, &ret);
          gt->last_host_fast = (mach_absolute_time() - t_host) < g_fast_host_ticks;
          switch (disp) {
          case LKD_RETURN:
            gt->regs.rax = static_cast<uint64_t>(ret);
            break;
          case LKD_CONTEXT_REPLACED:
            ++gt->reg_gen;
            ++gt->fp_gen;
            break;
          case LKD_RESTART:
            gt->regs.rip -= 2;
            gt->regs.rax = static_cast<uint64_t>(ret);
            break;
          case LKD_EXIT_THREAD:
          case LKD_EXIT_GROUP:
            EndGuestThread(gt);
          }
          DeliverPendingSignals(gt);
          break;
        }

        gt->regs.orig_rax = static_cast<uint64_t>(-1);
        gt->fault_err = 0;
        gt->fault_trapno = Linux::TRAP_UD;
        gt->fault_addr = gt->regs.rip;
        gt->fault_signal = LX_SIGILL;
        lkd_fault(gt->task, LX_SIGILL, Linux::ILL_ILLOPC_, gt->regs.rip, 0, Linux::TRAP_UD);
        DeliverPendingSignals(gt);
        break;
      }

      if (ex.vec == 13 /* #GP */) {
        uint8_t insn[2] = {};
        if (lkd_user_read(gt->regs.rip, insn, 2) == 0 && insn[0] == 0xCD && insn[1] == 0x80) {
          HandleIa32Int80(gt);
          break;
        }
        gt->regs.orig_rax = static_cast<uint64_t>(-1);
        gt->fault_err = ex.err;
        gt->fault_trapno = Linux::TRAP_GP;
        gt->fault_addr = 0;
        gt->fault_signal = LX_SIGSEGV;
        lkd_fault(gt->task, LX_SIGSEGV, Linux::SI_KERNEL_, 0, ex.err, Linux::TRAP_GP);
        DeliverPendingSignals(gt);
        break;
      }

      if (ex.vec == 3 /* #BP / INT3 */) {
        uint8_t b = 0;
        if (lkd_user_read(gt->regs.rip, &b, 1) == 0 && b == 0xCC) {
          gt->regs.rip += 1;
        }
        gt->regs.orig_rax = static_cast<uint64_t>(-1);
        gt->fault_err = 0;
        gt->fault_trapno = Linux::TRAP_BP;
        gt->fault_addr = 0;
        gt->fault_signal = LX_SIGTRAP;
        lkd_fault(gt->task, LX_SIGTRAP, Linux::SI_KERNEL_, 0, 0, Linux::TRAP_BP);
        DeliverPendingSignals(gt);
        break;
      }

      if (ex.vec == 1 /* #DB */) {
        gt->regs.orig_rax = static_cast<uint64_t>(-1);
        gt->fault_err = 0;
        gt->fault_trapno = Linux::TRAP_DB;
        gt->fault_addr = gt->regs.rip;
        gt->fault_signal = LX_SIGTRAP;
        lkd_fault(gt->task, LX_SIGTRAP, Linux::TRAP_TRACE_, gt->regs.rip, 0, Linux::TRAP_DB);
        DeliverPendingSignals(gt);
        break;
      }

      if (ex.vec == 0 /* #DE */) {
        gt->regs.orig_rax = static_cast<uint64_t>(-1);
        gt->fault_err = 0;
        gt->fault_trapno = Linux::TRAP_DE;
        gt->fault_addr = gt->regs.rip;
        gt->fault_signal = LX_SIGFPE;
        lkd_fault(gt->task, LX_SIGFPE, Linux::FPE_INTDIV_, gt->regs.rip, 0, Linux::TRAP_DE);
        DeliverPendingSignals(gt);
        break;
      }

      if (ex.vec == 14 /* #PF */) {
        gt->regs.orig_rax = static_cast<uint64_t>(-1);
        gt->fault_err = ex.err;
        gt->fault_trapno = Linux::TRAP_PF;
        gt->fault_addr = ex.cr2;
        gt->fault_signal = LX_SIGSEGV;
        const int si_code = (ex.err & Linux::PF_PROT) ? Linux::SEGV_ACCERR_ : Linux::SEGV_MAPERR_;
        lkd_fault(gt->task, LX_SIGSEGV, si_code, ex.cr2, ex.err, Linux::TRAP_PF);
        DeliverPendingSignals(gt);
        break;
      }

      fprintf(stderr, "[amdhv] tid %d unhandled exception vec=%u err=%#llx rip=%#llx\n",
              gt->tid, ex.vec, (unsigned long long)ex.err, (unsigned long long)gt->regs.rip);
      EndGuestThread(gt);
    }

    case SliceKind::RunError:
      if (ex.hv_rc != HV_SUCCESS) {
        fprintf(stderr, "[amdhv] tid %d vCPU slice failed: %#x\n", gt->tid, (unsigned)ex.hv_rc);
      } else {
        fprintf(stderr, "[amdhv] tid %d unexpected VM exit reason=%llu rip=%#llx qual=%#llx\n",
                gt->tid, (unsigned long long)ex.reason,
                (unsigned long long)gt->regs.rip, (unsigned long long)ex.qual);
      }
      _exit(70);
    }
  }
}

} // namespace amdhv_run
