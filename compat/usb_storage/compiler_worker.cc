// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "compiler_worker.h"
#include "protected_owner_jobs.h"
#include "../framework/app_container.h"
#include <algorithm>
#include <cwchar>
#include <new>
#include <mutex>
#include <cstdlib>
#include <string>

namespace gesher::usb_storage {
CompilerWorker::~CompilerWorker() {
  const DWORD status = Stop();
  if (status != ERROR_SUCCESS && launch_ && !Exited()) {
    // Never release code pins or delete a compiler profile while an actual
    // process can still execute. This terminal quarantine lives until service
    // process exit (when Windows closes the kill-on-close job itself).
    struct Quarantine { std::shared_ptr<void> profile; std::vector<HANDLE> pins; HANDLE job; std::unique_ptr<AuthorityLaunch> launch; };
    static auto* mutex = new std::mutex;
    static auto* quarantine = new std::vector<Quarantine*>;
    std::lock_guard lock(*mutex);
    if (quarantine->size() >= 64) std::abort();
    auto* retained = new Quarantine{std::move(profile_), std::move(pins_), job_, std::move(launch_)};
    job_ = nullptr; quarantine->push_back(retained); return;
  }
  launch_.reset();
  if (job_) CloseHandle(job_);
  for (HANDLE pin : pins_) CloseHandle(pin);
}
DWORD CompilerWorker::Create(HANDLE private_token, AuthorityLaunchSpec spec,
    uint32_t memory_mib, uint32_t cpu_rate, std::span<const HANDLE> input_pins,
    std::shared_ptr<void> profile_lifetime, std::unique_ptr<CompilerWorker>* result) try {
  if (!result || *result || !private_token || !profile_lifetime || input_pins.empty() ||
      input_pins.size() > 512 || !spec.executable || !spec.directory ||
      spec.capabilities.CapabilityCount != 1 || !spec.capabilities.Capabilities ||
      !spec.capabilities.AppContainerSid || spec.job) return ERROR_INVALID_PARAMETER;
  const std::wstring executable(spec.executable);
  const auto slash = executable.find_last_of(L"\\/");
  const auto leaf = executable.substr(slash == executable.npos ? 0 : slash + 1);
  if (leaf != L"dex2oat.exe" && leaf != L"profman.exe") return ERROR_ACCESS_DENIED;
  if (memory_mib == 0) memory_mib = 1536;
  if (cpu_rate == 0) cpu_rate = 10000;
  if (memory_mib < 512 || memory_mib > 4096 || cpu_rate > 10000) return ERROR_INVALID_PARAMETER;
  appcontainer::Sid runtime;
  DWORD status = appcontainer::CapabilitySid(appcontainer::kRuntimeFilesCapability, &runtime);
  if (status != ERROR_SUCCESS) return status;
  if (!EqualSid(runtime.value, spec.capabilities.Capabilities[0].Sid)) return ERROR_ACCESS_DENIED;
  for (HANDLE standard : spec.standard_handles) if (!standard) return ERROR_INVALID_HANDLE;
  auto worker = std::unique_ptr<CompilerWorker>(new (std::nothrow) CompilerWorker);
  if (!worker) return ERROR_NOT_ENOUGH_MEMORY;
  worker->profile_ = std::move(profile_lifetime);
  status = CreateProtectedOwnerJob(&worker->job_);
  if (status != ERROR_SUCCESS) return status;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
      JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY;
  limits.BasicLimitInformation.ActiveProcessLimit = 1;
  limits.ProcessMemoryLimit = limits.JobMemoryLimit = static_cast<SIZE_T>(memory_mib) * 1024 * 1024;
  if (!SetInformationJobObject(worker->job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    return GetLastError();
  JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cpu{};
  cpu.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
  cpu.CpuRate = cpu_rate;
  if (!SetInformationJobObject(worker->job_, JobObjectCpuRateControlInformation, &cpu, sizeof(cpu)))
    return GetLastError();
  for (HANDLE pin : input_pins) {
    HANDLE retained = nullptr;
    if (!pin) return ERROR_INVALID_HANDLE;
    if (!DuplicateHandle(GetCurrentProcess(), pin, GetCurrentProcess(), &retained,
        0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
    try { worker->pins_.push_back(retained); }
    catch (...) { CloseHandle(retained); throw; }
  }
  spec.job = worker->job_;
  status = AuthorityLaunch::Create(private_token, spec, &worker->launch_);
  if (status != ERROR_SUCCESS) return status;
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(worker->process(), &created, &exited, &kernel, &user)) return GetLastError();
  worker->birth_ = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
  if (!worker->birth_) return ERROR_INVALID_DATA;
  *result = std::move(worker);
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
DWORD CompilerWorker::Start() { return launch_ ? launch_->Resume() : ERROR_INVALID_HANDLE; }
DWORD CompilerWorker::Stop() {
  if (!job_) return ERROR_SUCCESS;
  return StopProtectedOwnerJob(job_);
}
bool CompilerWorker::Exited() const {
  if (!launch_ || WaitForSingleObject(process(), 0) != WAIT_OBJECT_0) return false;
  JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
  return QueryInformationJobObject(job_, JobObjectBasicAccountingInformation, &accounting,
      sizeof(accounting), nullptr) && !accounting.ActiveProcesses;
}
DWORD CompilerWorker::DuplicateWaitHandle(HANDLE authenticated_server, HANDLE* result) const {
  if (!authenticated_server || !result || *result || !launch_) return ERROR_INVALID_PARAMETER;
  if (!DuplicateHandle(GetCurrentProcess(), process(), authenticated_server, result,
      SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, 0)) return GetLastError();
  return ERROR_SUCCESS;
}
}  // namespace gesher::usb_storage
