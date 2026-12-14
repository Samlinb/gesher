// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include "network_policy.h"
#include "brokered_network.h"

#include <vector>
#include "../posix/include/gesher/windows_process_identity.h"

namespace gesher::network_broker {
namespace {
// This is also part of the POSIX library, whose users need not link the
// framework's AppContainer profile/ACL implementation. Derive the same named
// capability using Windows and retain only a bounded, owned copy of its SID.
process_identity::Sid Capability(const wchar_t* name) {
  process_identity::Sid result;
  using Derive = BOOL(WINAPI*)(LPCWSTR, PSID**, DWORD*, PSID**, DWORD*);
  const HMODULE module = GetModuleHandleW(L"kernelbase.dll");
  const auto derive = module ? reinterpret_cast<Derive>(GetProcAddress(module, "DeriveCapabilitySidsFromName")) : nullptr;
  if (!derive) return result;
  PSID* groups = nullptr;
  PSID* capabilities = nullptr;
  DWORD group_count = 0, capability_count = 0;
  const BOOL derived = derive(name, &groups, &group_count, &capabilities, &capability_count);
  if (derived && capabilities && capability_count) result.CopyFrom(capabilities[0]);
  for (DWORD i = 0; groups && i < group_count; ++i) LocalFree(groups[i]);
  LocalFree(groups);
  for (DWORD i = 0; capabilities && i < capability_count; ++i) LocalFree(capabilities[i]);
  LocalFree(capabilities);
  return result;
}
}
network_policy::Grants ReadGrants(HANDLE process) {
  network_policy::Grants grants;
  std::vector<BYTE> bytes;
  if (!process_identity::ReadCapabilities(process, &bytes)) return grants;
  const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(bytes.data());
  if (groups->GroupCount > 256 ||
      bytes.size() < offsetof(TOKEN_GROUPS, Groups) + groups->GroupCount * sizeof(SID_AND_ATTRIBUTES)) return grants;
  // Native Windows network capabilities are governed separately by WFP. Only
  // the logical Android grants authorize the retained broker endpoints.
  static const auto internet = Capability(network_policy::kInternetCapability);
  static const auto local = Capability(network_policy::kLanCapability);
  static const auto host = Capability(network_policy::kHostLoopbackCapability);
  if (!internet.size || !local.size || !host.size) return grants;
  for (DWORD i = 0; i < groups->GroupCount; ++i) {
    const auto& group = groups->Groups[i];
    if (!(group.Attributes & SE_GROUP_ENABLED) || (group.Attributes & SE_GROUP_USE_FOR_DENY_ONLY)) continue;
    grants.internet |= internet.Matches(group.Sid);
    grants.private_network |= local.Matches(group.Sid);
    grants.host_loopback |= host.Matches(group.Sid);
  }
  return grants;
}
bool HasInternetCapabilities(HANDLE process) { return ReadGrants(process).internet; }

}  // namespace gesher::network_broker
