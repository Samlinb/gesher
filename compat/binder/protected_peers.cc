// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include "protected_peers.h"

#include <aclapi.h>

#include <cstddef>
#include <limits>
#include <memory>
#include <new>

namespace gesher::binder {
namespace {

DWORD LiveStatus(HANDLE process) {
  const DWORD wait = WaitForSingleObject(process, 0);
  if (wait == WAIT_TIMEOUT) return ERROR_SUCCESS;
  return wait == WAIT_FAILED ? GetLastError() : ERROR_PROCESS_ABORTED;
}

DWORD ReadProcessSession(HANDLE process, DWORD* session) {
  using QueryProcess = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
  using ToError = ULONG(NTAPI*)(LONG);
  const HMODULE native = GetModuleHandleW(L"ntdll.dll");
  static const auto query = reinterpret_cast<QueryProcess>(reinterpret_cast<void*>(
      GetProcAddress(native, "NtQueryInformationProcess")));
  static const auto to_error = reinterpret_cast<ToError>(reinterpret_cast<void*>(
      GetProcAddress(native, "RtlNtStatusToDosError")));
  if (!query || !to_error) return ERROR_PROC_NOT_FOUND;
  constexpr int kProcessSessionInformation = 24;
  ULONG returned = 0;
  // Query the transferred process object with its existing query-limited
  // access. A PID lookup reopens the SYSTEM-owned process, which the lowbox
  // broker cannot do. Neither a new token handle nor a wider grant is needed.
  const LONG status = query(process, kProcessSessionInformation, session, sizeof(*session), &returned);
  if (status < 0) return to_error(status);
  return returned == sizeof(*session) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

struct FreeSecurity {
  void operator()(void* value) const { LocalFree(value); }
};

DWORD CheckObjectSecurity(HANDLE process, PSID authority) {
  PSID owner = nullptr;
  PACL dacl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  const DWORD error = GetSecurityInfo(process, SE_KERNEL_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl,
      nullptr, &descriptor);
  if (error != ERROR_SUCCESS) return error;
  const std::unique_ptr<void, FreeSecurity> free(descriptor);
  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  if (!owner || !IsValidSid(owner) || !EqualSid(owner, authority) || !dacl ||
      !GetSecurityDescriptorControl(descriptor, &control, &revision) ||
      !(control & SE_DACL_PROTECTED) || !IsValidAcl(dacl) || dacl->AceCount != 1) {
    return ERROR_ACCESS_DENIED;
  }
  void* entry = nullptr;
  if (!GetAce(dacl, 0, &entry)) return GetLastError();
  const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
  if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE || ace->Header.AceFlags != 0 ||
      ace->Header.AceSize < offsetof(ACCESS_ALLOWED_ACE, SidStart) + GetLengthSid(authority) ||
      ace->Mask != PROCESS_ALL_ACCESS) {
    return ERROR_ACCESS_DENIED;
  }
  PSID granted = const_cast<DWORD*>(&ace->SidStart);
  return IsValidSid(granted) && EqualSid(granted, authority) ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
}

}  // namespace

ProtectedPeer::~ProtectedPeer() {
  if (process_) CloseHandle(process_);
}

bool ProtectedPeer::live() const {
  return !revoked_.load(std::memory_order_acquire) &&
      (!installation_lease_ || installation_lease_->live()) && LiveStatus(process_) == ERROR_SUCCESS;
}

DWORD ProtectedPeers::Register(HANDLE launched_process, uint32_t android_uid,
                               PeerRole role, Peer* result, const bootstrap_wire::Installation& installation,
                               std::string package) {
  if ((android_uid >= 10000) != bootstrap_wire::HasInstallation(installation))
    return ERROR_INVALID_PARAMETER;
  alignas(DWORD) std::byte system[SECURITY_MAX_SID_SIZE];
  DWORD size = sizeof(system);
  if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, system, &size)) return GetLastError();
  return RegisterOwned(launched_process, android_uid, role, system, result, installation, std::move(package));
}

#ifdef GESHER_BINDER_PEER_FIXTURE
DWORD ProtectedPeers::RegisterForFixture(HANDLE launched_process, uint32_t android_uid,
                                         PeerRole role, PSID fixture_owner, Peer* result) {
  bootstrap_wire::Installation installation{};
  if (android_uid >= 10000) installation.back() = 1;  // Isolated fixture enrollment only.
  return RegisterOwned(launched_process, android_uid, role, fixture_owner, result, installation);
}
#endif

DWORD ProtectedPeers::RegisterOwned(HANDLE launched_process, uint32_t android_uid,
                                   PeerRole role, PSID owner, Peer* result,
                                   const bootstrap_wire::Installation& installation, std::string package) try {
  if (!launched_process || launched_process == INVALID_HANDLE_VALUE || !result || *result ||
      !owner || !IsValidSid(owner) ||
      android_uid > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()) ||
      !IsAllowedPeerRole(android_uid, role)) {
    return ERROR_INVALID_PARAMETER;
  }
  auto peer = std::shared_ptr<ProtectedPeer>(new ProtectedPeer);
  if (!DuplicateHandle(GetCurrentProcess(), launched_process, GetCurrentProcess(), &peer->process_,
                       PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                       FALSE, 0)) return GetLastError();
  peer->pid_ = GetProcessId(peer->process_);
  if (!peer->pid_) return GetLastError();
  DWORD error = CheckObjectSecurity(launched_process, owner);
  if (error != ERROR_SUCCESS) return error;
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(peer->process_, &created, &exited, &kernel, &user)) return GetLastError();
  peer->creation_time_ = (uint64_t{created.dwHighDateTime} << 32) | created.dwLowDateTime;
  error = ReadProcessSession(peer->process_, &peer->session_);
  if (error != ERROR_SUCCESS) return error;
  peer->uid_ = android_uid;
  peer->role_ = role;
  peer->package_ = std::move(package);
  peer->installation_ = installation;

  std::lock_guard lock(mutex_);
  error = LiveStatus(peer->process_);
  if (error != ERROR_SUCCESS) return error;
  if (bootstrap_wire::HasInstallation(installation)) {
    auto found = installations_.find(installation);
    if (found == installations_.end()) {
      if (installations_.size() >= 32768) return ERROR_NOT_ENOUGH_QUOTA;
      found = installations_.emplace(installation, std::make_shared<ProtectedInstallation>()).first;
    }
    if (!found->second->live()) return ERROR_ACCESS_DENIED;
    peer->installation_lease_ = found->second;
  }
  std::erase_if(peers_, [](const auto& entry) {
    return WaitForSingleObject(entry.second->process(), 0) == WAIT_OBJECT_0;
  });
  if (!peers_.emplace(peer->pid_, peer).second) return ERROR_ALREADY_EXISTS;
  *result = std::move(peer);
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) {
  return ERROR_NOT_ENOUGH_MEMORY;
}

DWORD ProtectedPeers::FindClient(HANDLE server_pipe, Peer* result) const {
  if (!server_pipe || server_pipe == INVALID_HANDLE_VALUE || !result || *result) {
    return ERROR_INVALID_PARAMETER;
  }
  DWORD flags = 0;
  if (!GetNamedPipeInfo(server_pipe, &flags, nullptr, nullptr, nullptr)) return GetLastError();
  if (!(flags & PIPE_SERVER_END)) return ERROR_INVALID_HANDLE;
  ULONG pid = 0, session = 0;
  if (!GetNamedPipeClientProcessId(server_pipe, &pid) ||
      !GetNamedPipeClientSessionId(server_pipe, &session)) return GetLastError();
  std::lock_guard lock(mutex_);
  const auto it = peers_.find(pid);
  if (it == peers_.end() || it->second->session() != session || !it->second->live()) {
    return ERROR_ACCESS_DENIED;
  }
  *result = it->second;
  return ERROR_SUCCESS;
}

void ProtectedPeers::Revoke(const Peer& peer) {
  if (!peer) return;
  std::lock_guard lock(mutex_);
  const auto it = peers_.find(peer->pid());
  if (it != peers_.end() && it->second == peer) {
    it->second->revoked_.store(true, std::memory_order_release);
  }
}

void ProtectedPeers::RevokeInstallation(const bootstrap_wire::Installation& installation) {
  if (!bootstrap_wire::HasInstallation(installation)) return;
  std::lock_guard lock(mutex_);
  auto found = installations_.find(installation);
  if (found == installations_.end()) {
    if (installations_.size() >= 32768) return;  // New owner enrollment also fails at this bound.
    // Keep a tombstone even when the last creating process already exited.
    // Authority retirement must not be bypassed by a later attachment/enroll.
    found = installations_.emplace(installation, std::make_shared<ProtectedInstallation>()).first;
  }
  found->second->revoked_.store(true, std::memory_order_release);
}
void ProtectedPeers::RevokeAllInstallations() {
  std::lock_guard lock(mutex_);
  for (auto& [id, owner] : installations_) owner->revoked_.store(true, std::memory_order_release);
}
DWORD ProtectedPeers::RestoreInstallation(const bootstrap_wire::Installation& installation) {
  if (!bootstrap_wire::HasInstallation(installation)) return ERROR_INVALID_PARAMETER;
  std::lock_guard lock(mutex_);
  auto found = installations_.find(installation);
  if (found != installations_.end() && found->second->live()) return ERROR_SUCCESS;
  if (found == installations_.end() && installations_.size() >= 32768) return ERROR_NOT_ENOUGH_QUOTA;
  // Old endpoints retain their irrevocably retired epoch. Only later verified
  // launches may acquire the new capability ceiling after consent is restored.
  installations_[installation] = std::make_shared<ProtectedInstallation>();
  return ERROR_SUCCESS;
}

}  // namespace gesher::binder
