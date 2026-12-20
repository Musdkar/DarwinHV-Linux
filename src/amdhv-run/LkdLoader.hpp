// SPDX-License-Identifier: MIT
#pragma once

#include <lkd/lkd.h>

#include <cstdint>
#include <string>
#include <vector>

namespace amdhv_run {

struct LoadRequest {
  std::string guest_path;
  std::string exec_fn;
  std::vector<std::string> argv;
  std::vector<std::string> envp;
  std::string cwd;
  uint64_t stack_top = 0;
  uint64_t hwcap = 0;
  uint32_t uid = 1000;
  uint32_t gid = 1000;
  bool enable_vdso = true;
};

struct LoadResult {
  uint64_t entry_rip = 0;
  uint64_t initial_rsp = 0;
  uint64_t vvar_gva = 0;
  uint64_t vdso_gva = 0;
};

bool LoadProgram(lkd_task* task, const LoadRequest& req, LoadResult* out, std::string* err);

} // namespace amdhv_run
