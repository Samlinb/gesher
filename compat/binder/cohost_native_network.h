// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "peer_registry.h"
#include "brokered_network.h"
#include "../framework/app_container.h"
#include "../usb_storage/native_network_policy.h"
#include <map>
#include <mutex>

namespace gesher::binder {
// Only the authenticated launch authority supplies these jobs. Native Windows
// capabilities never become usable until Admit succeeds for the suspended child.
class CohostNativeNetworks {
 public:
  DWORD Admit(const binder_peer::Registry::Lease& peer, binder_peer::OwnedHandle job) {
    if (!peer || peer->role != binder_peer::Role::kApplication) return ERROR_ACCESS_DENIED;
    std::lock_guard lock(mutex_);
    DWORD error = PruneStopped();
    if (error) return error;
    bool internet = false, lan = false;
    error = NativeCapabilities(peer->process.get(), &internet, &lan);
    if (error) return error;
    if (!internet && !lan) return job ? ERROR_ACCESS_DENIED : ERROR_SUCCESS;
    const auto grants = network_broker::ReadGrants(peer->process.get());
    if (!internet || !grants.internet || lan != grants.private_network || !job ||
        !peer->generation.principal.container.size || peer->package.empty()) return ERROR_ACCESS_DENIED;
    BOOL member = FALSE;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    if (!IsProcessInJob(peer->process.get(), job.get(), &member) || !member ||
        !QueryInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits), nullptr) ||
        !(limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE)) return ERROR_ACCESS_DENIED;
    // Query AND terminate rights are retained only by this trusted broker.
    // A failed WFP route refresh must stop every native client of this policy.
    binder_peer::OwnedHandle retained;
    HANDLE duplicate = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), job.get(), GetCurrentProcess(), &duplicate,
                         JOB_OBJECT_QUERY | JOB_OBJECT_TERMINATE, FALSE, 0)) return GetLastError();
    retained.reset(duplicate);
    wchar_t image[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, image, static_cast<DWORD>(std::size(image)));
    if (!length || length >= std::size(image)) return ERROR_FILENAME_EXCED_RANGE;
    auto key = Key(peer->generation.principal.container);
    auto found = policies_.find(key);
    if (found != policies_.end()) {
      using Compare = BOOL(WINAPI*)(HANDLE, HANDLE);
      static auto compare = reinterpret_cast<Compare>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles"));
      if (!compare || !compare(found->second.job.get(), job.get()) ||
          found->second.installation != peer->installation) return ERROR_NOT_SAME_OBJECT;
    } else if (policies_.size() >= 4096) return ERROR_NOT_ENOUGH_QUOTA;
    std::unique_ptr<usb_storage::NativeNetworkPolicy> policy;
    error = usb_storage::NativeNetworkPolicy::Create(
        const_cast<BYTE*>(peer->generation.principal.container.bytes.data()),
        const_cast<BYTE*>(peer->generation.principal.account.bytes.data()), image, grants, job.get(), &policy);
    if (error) {
      // No admission ACK follows, and the source launcher also terminates the
      // still-suspended child. Retire the whole exact job if a policy failed.
      TerminateJobObject(job.get(), error);
      return error;
    }
    if (found == policies_.end()) {
      policies_.emplace(std::move(key), Entry{std::move(retained), peer->installation, std::move(policy)});
    } else found->second.policy = std::move(policy);
    return ERROR_SUCCESS;
  }

  DWORD RetireInstallation(const std::array<uint8_t, 16>& installation) {
    std::lock_guard lock(mutex_);
    // Validate every matching exact job first. Never remove a still-live
    // installation's restrictions/exemption because a caller asserted stop.
    for (const auto& [sid, entry] : policies_) {
      (void)sid;
      if (entry.installation != installation) continue;
      JOBOBJECT_BASIC_ACCOUNTING_INFORMATION usage{};
      if (!QueryInformationJobObject(entry.job.get(), JobObjectBasicAccountingInformation,
                                    &usage, sizeof(usage), nullptr)) return GetLastError();
      if (usage.ActiveProcesses) return ERROR_BUSY;
    }
    for (auto it = policies_.begin(); it != policies_.end();) {
      if (it->second.installation != installation) { ++it; continue; }
      const DWORD error = usb_storage::NativeNetworkPolicy::Retire(const_cast<BYTE*>(it->first.data()));
      if (error) return error;
      it = policies_.erase(it);
    }
    return ERROR_SUCCESS;
  }

  bool Contains(const process_identity::Sid& package, const std::array<uint8_t, 16>& installation) {
    std::lock_guard lock(mutex_);
    if (!package.size) return false;
    const auto found = policies_.find(Key(package));
    return found != policies_.end() && found->second.installation == installation && Active(found->second.job.get());
  }
  DWORD OwnEndpoint(const process_identity::Sid& package, const loopback_relay::Endpoint& endpoint,
                    bool stream, bool acquired, const std::array<uint8_t, 16>& installation) {
    std::lock_guard lock(mutex_);
    if (!package.size) return ERROR_SUCCESS;
    const auto found = policies_.find(Key(package));
    if (found == policies_.end() || found->second.installation != installation ||
        (acquired && !Active(found->second.job.get()))) return ERROR_SUCCESS;
    return usb_storage::NativeNetworkPolicy::OwnEndpoint(
        const_cast<BYTE*>(package.bytes.data()), endpoint, stream, acquired);
  }

 private:
  struct Entry {
    binder_peer::OwnedHandle job;
    std::array<uint8_t, 16> installation;
    std::unique_ptr<usb_storage::NativeNetworkPolicy> policy;
  };
  static std::vector<BYTE> Key(const process_identity::Sid& sid) {
    return {sid.bytes.begin(), sid.bytes.begin() + sid.size};
  }
  static DWORD NativeCapabilities(HANDLE process, bool* internet, bool* lan) {
    std::vector<BYTE> bytes;
    if (!process_identity::ReadCapabilities(process, &bytes)) return ERROR_ACCESS_DENIED;
    const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(bytes.data());
    if (groups->GroupCount > 256 || bytes.size() < offsetof(TOKEN_GROUPS, Groups) +
        groups->GroupCount * sizeof(SID_AND_ATTRIBUTES)) return ERROR_ACCESS_DENIED;
    appcontainer::Sid internet_sid, lan_sid;
    DWORD error = appcontainer::CapabilitySid(L"internetClient", &internet_sid);
    if (!error) error = appcontainer::CapabilitySid(L"privateNetworkClientServer", &lan_sid);
    if (error) return error;
    for (DWORD i = 0; i < groups->GroupCount; ++i) {
      const auto& group = groups->Groups[i];
      if (!(group.Attributes & SE_GROUP_ENABLED) || (group.Attributes & SE_GROUP_USE_FOR_DENY_ONLY)) continue;
      *internet |= EqualSid(group.Sid, internet_sid.value) != FALSE;
      *lan |= EqualSid(group.Sid, lan_sid.value) != FALSE;
    }
    return ERROR_SUCCESS;
  }
  static bool Active(HANDLE job) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION usage{};
    return QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &usage, sizeof(usage), nullptr) &&
        usage.ActiveProcesses != 0;
  }
  DWORD PruneStopped() {
    for (auto it = policies_.begin(); it != policies_.end();) {
      JOBOBJECT_BASIC_ACCOUNTING_INFORMATION usage{};
      if (!QueryInformationJobObject(it->second.job.get(), JobObjectBasicAccountingInformation,
                                     &usage, sizeof(usage), nullptr)) return GetLastError();
      if (usage.ActiveProcesses) { ++it; continue; }
      const DWORD error = usb_storage::NativeNetworkPolicy::Retire(const_cast<BYTE*>(it->first.data()));
      if (error) return error;
      it = policies_.erase(it);
    }
    return ERROR_SUCCESS;
  }
  std::mutex mutex_;
  std::map<std::vector<BYTE>, Entry> policies_;
};
}  // namespace gesher::binder
