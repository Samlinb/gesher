// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <functional>
#include <string>
#include <string_view>
#include <vector>
#include <span>
#include <cstddef>
namespace gesher::usb_storage {
class PortableDataKey;
struct PrivateDataMigration {
  // Trusted authority derives these from the actual desktop token/profile and
  // sealed private realm. None is a guest-controlled privileged source path.
  std::wstring source_data, target_data, journal_directory;
  HANDLE desktop_token = nullptr;
  HANDLE private_token = nullptr;  // Loaded, stable private service profile.
  // Optional identity transition overrides. Filesystem ownership and recovery
  // ACLs ALWAYS use private_token, even when output DPAPI belongs to desktop.
  HANDLE crypto_source_token = nullptr, crypto_target_token = nullptr;
  HANDLE source_authorization_token = nullptr;
  // The source directory sits below a parent only this service may open (the
  // sealed private realm), which the caller already verified. The source
  // authorization identity then has to prove read access to the source directory
  // itself, opened relative to the service's pinned parent, instead of traversing
  // every ancestor from the drive root. Default false: the full ancestor chain.
  bool source_parent_private = false;
  bool elevated_consent = false;
  PSID system_server_sid = nullptr; // Exact authenticated per-realm profile SID.
  // Stops exact old-runtime jobs and retains their native launch fence until
  // MigratePrivateData returns. Failure forbids sealing/copying/admission.
  std::function<DWORD()> stop_legacy;
  // Optional authority-owned literal phase receipt. Never contains user data.
  const char** diagnostic_stage = nullptr;
};
// Originals are copied exactly to a sealed private recovery archive; source
// leaves are retired with classical delete-pending only after verified publish.
// A private phase journal prevents a failed/partial copy from authorizing boot.
// Source is pinned, bounded, no-follow, single-link and writer-exclusive. Target
// is atomically published only after stream/EA verification and DPAPI rewrap.
DWORD MigratePrivateData(const PrivateDataMigration& migration);
// Real user-scoped DPAPI operation, useful independently for Windows contract
// probes. No plaintext file or machine-scope protection is used.
DWORD RewrapPrivateDataBlob(HANDLE desktop_token, HANDLE private_token,
    const std::vector<BYTE>& record, std::vector<BYTE>* result);

// LocalSystem authority only, after stopping every writer of this private
// profile. Source is derived by the authority, never a desktop-selected dump
// path. The output is already opened under the desktop token and receives only
// ciphertext. This creates a snapshot; the caller owns atomic publication.
DWORD WritePortablePrivateData(const std::wstring& source_data, HANDLE private_token, PSID system_server_sid,
    HANDLE encrypted_output, const PortableDataKey& key, const std::function<bool()>& cancelled = {},
    const std::function<DWORD(std::wstring_view, HANDLE*)>& key_identity = {});
// Destination is a fresh, empty authority-private staging directory. Success
// authenticates the complete archive but does not publish or admit it. Failure
// invalidates the whole staging generation, including any verified prefix.
DWORD ReadPortablePrivateData(HANDLE encrypted_input, const PortableDataKey& key, HANDLE private_token,
    PSID system_server_sid, const std::wstring& staging_data);
enum class PrivatePackageMode { kPrivate, kDesktop, kPendingPrivate, kPendingDesktop };
struct PrivatePackageTransition {
  std::wstring data_root, package, owner, journal_directory;
  HANDLE private_token = nullptr, desktop_token = nullptr;
  PSID system_server_sid = nullptr;
  bool to_desktop = false;
  // Caller retains its native installation/launch/network retirement fence.
  std::function<DWORD()> stop_installation;
  // Optional authority-only literal failure phase; no paths or caller data.
  const char** diagnostic_stage = nullptr;
};
DWORD QueryPrivatePackageTransition(const PrivatePackageTransition&, PrivatePackageMode*);
DWORD PreparePrivatePackageTransition(const PrivatePackageTransition&);
// Backend validates the durable Java receipt and applies ONLY this package's
// final desktop ACL change before this acknowledgement. Failure keeps its fence.
DWORD CommitPrivatePackageTransition(const PrivatePackageTransition&);
// Trusted native maintenance ONLY, while the exact installation is stopped and
// its durable native revoke fence is held; rebase roots replaced by clear-data.
// A pending isolation journal defers admission. Do not refresh its identities.
DWORD RefreshPrivatePackageTransition(const PrivatePackageTransition&, bool& deferred);
}  // namespace gesher::usb_storage
