// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "authority_launch.h"
#include <memory>
#include <span>
#include <vector>

namespace gesher::usb_storage {
// Authority-only launch owner. Caller verifies exact package/code generation,
// supplies a DISTINCT compiler profile, grants only code/runtime RX and selected
// output/profile directories RW, and retains its registry/retirement fence.
class CompilerWorker {
 public:
  static DWORD Create(HANDLE private_token, AuthorityLaunchSpec spec,
      uint32_t memory_mib, uint32_t cpu_rate, std::span<const HANDLE> input_pins,
      std::shared_ptr<void> profile_lifetime, std::unique_ptr<CompilerWorker>* result);
  ~CompilerWorker();
  DWORD Start();
  DWORD Stop();
  bool Exited() const;
  AuthorityLaunch& launch() const { return *launch_; }
  HANDLE process() const { return launch_->process(); }
  DWORD pid() const { return launch_->pid(); }
  uint64_t start_time() const { return birth_; }
  // Only the authenticated trusted system server receives this exact compiler's
  // wait/query/terminate capability; no arbitrary application obtains it.
  DWORD DuplicateWaitHandle(HANDLE authenticated_server, HANDLE* result) const;
 private:
  CompilerWorker() = default;
  std::shared_ptr<void> profile_;
  std::vector<HANDLE> pins_;
  HANDLE job_ = nullptr;
  std::unique_ptr<AuthorityLaunch> launch_;
  uint64_t birth_ = 0;
};
}  // namespace gesher::usb_storage
