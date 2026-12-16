// Copyright (C) 2026 The Gesher Authors. All Rights Reserved. See LICENSE.
//
// PrivateDirectory's validation and owner normalization below were moved from
// protected_runtime_session.cc, which carries this notice:
//   Copyright (C) 2026 The Gesher Authors
//   SPDX-License-Identifier: Apache-2.0
// The diagnostic reason classification is new. It never changes a returned
// status, an accepted trustee or the directory's owner or DACL.
#pragma once

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <cstring>
#include <memory>
#include <string>

namespace gesher::usb_storage {

// Closed set of fixed reasons for a PrivateDirectory failure. The text of each
// code is a literal from PrivateDirectoryReasonCode: never a path, SID, account
// name, SDDL or token value.
enum class PrivateDirectoryReason : unsigned char {
  kNone,
  kPolicyDescriptor,          // the fixed creation descriptor could not be built
  kCreate,                    // CreateDirectoryW failed (other than already-exists)
  kOpen,                      // opening the directory for validation failed
  kQueryAttributes,           // GetFileInformationByHandle failed
  kNotDirectory,              // the object is not a directory
  kReparsePoint,              // the directory is a reparse point
  kQuerySecurity,             // GetSecurityInfo(owner, DACL) failed
  kOwnerUntrusted,            // owner absent or neither SYSTEM nor Administrators
  kDaclNull,                  // null DACL (no access control)
  kAceRead,                   // GetAce failed
  kAceDeny,                   // an access-denied ACE
  kAceObject,                 // an object ACE
  kAceOtherType,              // another non-access-allowed ACE type
  kAceDesktopUser,            // an allow ACE for the authenticated desktop user
  kAceOwnerRights,            // OWNER RIGHTS broader than READ_CONTROL
  kAcePackage,                // an AppContainer package where none is accepted
  kAceCapability,             // an AppContainer capability
  kAceOtherAccount,           // another local, domain or Microsoft Entra account/group
  kAceOtherTrustee,           // any other trustee (well-known group, service, ...)
  kOwnerNormalizeDescriptor,  // the SYSTEM owner could not be taken from the policy
  kOwnerNormalizeSet,         // setting the SYSTEM owner failed
  kOwnerNormalizeQuery,       // reading the owner back failed
  kOwnerNormalizeVerify,      // the owner read back is not SYSTEM
};
inline constexpr PrivateDirectoryReason kLastPrivateDirectoryReason = PrivateDirectoryReason::kOwnerNormalizeVerify;

inline const char* PrivateDirectoryReasonCode(PrivateDirectoryReason reason) noexcept {
  switch (reason) {
    case PrivateDirectoryReason::kNone: return "none";
    case PrivateDirectoryReason::kPolicyDescriptor: return "policy_descriptor";
    case PrivateDirectoryReason::kCreate: return "create";
    case PrivateDirectoryReason::kOpen: return "open";
    case PrivateDirectoryReason::kQueryAttributes: return "query_attributes";
    case PrivateDirectoryReason::kNotDirectory: return "not_directory";
    case PrivateDirectoryReason::kReparsePoint: return "reparse_point";
    case PrivateDirectoryReason::kQuerySecurity: return "query_security";
    case PrivateDirectoryReason::kOwnerUntrusted: return "owner_untrusted";
    case PrivateDirectoryReason::kDaclNull: return "dacl_null";
    case PrivateDirectoryReason::kAceRead: return "ace_read";
    case PrivateDirectoryReason::kAceDeny: return "ace_deny";
    case PrivateDirectoryReason::kAceObject: return "ace_object";
    case PrivateDirectoryReason::kAceOtherType: return "ace_other_type";
    case PrivateDirectoryReason::kAceDesktopUser: return "ace_desktop_user";
    case PrivateDirectoryReason::kAceOwnerRights: return "ace_owner_rights";
    case PrivateDirectoryReason::kAcePackage: return "ace_package";
    case PrivateDirectoryReason::kAceCapability: return "ace_capability";
    case PrivateDirectoryReason::kAceOtherAccount: return "ace_other_account";
    case PrivateDirectoryReason::kAceOtherTrustee: return "ace_other_trustee";
    case PrivateDirectoryReason::kOwnerNormalizeDescriptor: return "owner_normalize_descriptor";
    case PrivateDirectoryReason::kOwnerNormalizeSet: return "owner_normalize_set";
    case PrivateDirectoryReason::kOwnerNormalizeQuery: return "owner_normalize_query";
    case PrivateDirectoryReason::kOwnerNormalizeVerify: return "owner_normalize_verify";
  }
  return "none";
}

struct PrivateDirectoryDiagnostic {
  // In: the currently authenticated desktop user, or null. Only classifies an
  // already rejected allow ACE; it is never accepted as a trustee.
  PSID desktop_user = nullptr;
  // Out: why PrivateDirectory did not return ERROR_SUCCESS.
  PrivateDirectoryReason reason = PrivateDirectoryReason::kNone;
};

namespace private_directory_internal {
inline PrivateDirectoryReason RejectedAceType(BYTE type) {
  switch (type) {
    case ACCESS_DENIED_ACE_TYPE:
    case ACCESS_DENIED_CALLBACK_ACE_TYPE: return PrivateDirectoryReason::kAceDeny;
    case ACCESS_ALLOWED_OBJECT_ACE_TYPE:
    case ACCESS_DENIED_OBJECT_ACE_TYPE:
    case ACCESS_ALLOWED_CALLBACK_OBJECT_ACE_TYPE:
    case ACCESS_DENIED_CALLBACK_OBJECT_ACE_TYPE:
    case SYSTEM_AUDIT_OBJECT_ACE_TYPE:
    case SYSTEM_ALARM_OBJECT_ACE_TYPE:
    case SYSTEM_AUDIT_CALLBACK_OBJECT_ACE_TYPE:
    case SYSTEM_ALARM_CALLBACK_OBJECT_ACE_TYPE: return PrivateDirectoryReason::kAceObject;
    default: return PrivateDirectoryReason::kAceOtherType;
  }
}
// Called only for an allow ACE the policy has already rejected.
inline PrivateDirectoryReason RejectedTrustee(PSID principal, PSID desktop_user) {
  if (!IsValidSid(principal)) return PrivateDirectoryReason::kAceOtherTrustee;
  if (desktop_user && IsValidSid(desktop_user) && EqualSid(principal, desktop_user)) {
    return PrivateDirectoryReason::kAceDesktopUser;
  }
  if (IsWellKnownSid(principal, WinCreatorOwnerRightsSid)) return PrivateDirectoryReason::kAceOwnerRights;
  const SID_IDENTIFIER_AUTHORITY& authority = *GetSidIdentifierAuthority(principal);
  const DWORD first = *GetSidSubAuthorityCount(principal) ? *GetSidSubAuthority(principal, 0) : 0;
  constexpr SID_IDENTIFIER_AUTHORITY package = SECURITY_APP_PACKAGE_AUTHORITY;
  constexpr SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
  constexpr SID_IDENTIFIER_AUTHORITY entra = {{0, 0, 0, 0, 0, 12}};
  if (!std::memcmp(&authority, &package, sizeof(authority))) {
    if (first == SECURITY_CAPABILITY_BASE_RID) return PrivateDirectoryReason::kAceCapability;
    if (first == SECURITY_APP_PACKAGE_BASE_RID) return PrivateDirectoryReason::kAcePackage;
  }
  if ((!std::memcmp(&authority, &nt, sizeof(authority)) && first == SECURITY_NT_NON_UNIQUE) ||
      (!std::memcmp(&authority, &entra, sizeof(authority)) && first == 1)) {
    return PrivateDirectoryReason::kAceOtherAccount;
  }
  return PrivateDirectoryReason::kAceOtherTrustee;
}
}  // namespace private_directory_internal

// Creates or validates a trusted private directory: SYSTEM or Administrators
// owner, and only SYSTEM, Administrators, runtime_user, OWNER RIGHTS limited
// to READ_CONTROL and, when allowed, exact AppContainer package allow ACEs.
// An Administrators owner is normalized to SYSTEM after full validation; the
// DACL is never replaced. diagnostic only receives a fixed failure reason.
inline DWORD PrivateDirectory(const std::wstring& path, PSID runtime_user = nullptr, bool allow_packages = true,
                              PrivateDirectoryDiagnostic* diagnostic = nullptr) {
  struct CloseFile { void operator()(void* value) const { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); } };
  struct FreeLocal { void operator()(void* value) const { if (value) LocalFree(value); } };
  using File = std::unique_ptr<void, CloseFile>;
  using LocalMemory = std::unique_ptr<void, FreeLocal>;
  using Reason = PrivateDirectoryReason;
  Reason unused = Reason::kNone;
  Reason& reason = diagnostic ? diagnostic->reason : unused;
  const PSID desktop_user = diagnostic ? diagnostic->desktop_user : nullptr;
  reason = Reason::kNone;
  // Each status is computed before the reason is stored; storing it calls no API.
  const auto fail = [&reason](Reason why, DWORD status) { reason = why; return status; };

  PSECURITY_DESCRIPTOR raw = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)S:(ML;OICI;NW;;;LW)",
      SDDL_REVISION_1, &raw, nullptr)) return fail(Reason::kPolicyDescriptor, GetLastError());
  const LocalMemory security(raw);
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), raw, FALSE};
  if (!CreateDirectoryW(path.c_str(), &attributes) && GetLastError() != ERROR_ALREADY_EXISTS) {
    return fail(Reason::kCreate, GetLastError());
  }
  const File directory(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_OWNER,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (directory.get() == INVALID_HANDLE_VALUE) return fail(Reason::kOpen, GetLastError());
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(directory.get(), &info)) return fail(Reason::kQueryAttributes, GetLastError());
  if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    return fail(!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? Reason::kNotDirectory : Reason::kReparsePoint,
                ERROR_ACCESS_DENIED);
  }
  PSID owner = nullptr;
  PACL acl = nullptr;
  PSECURITY_DESCRIPTOR actual = nullptr;
  DWORD status = GetSecurityInfo(directory.get(), SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &acl, nullptr, &actual);
  const LocalMemory release(actual);
  if (status != ERROR_SUCCESS) return fail(Reason::kQuerySecurity, status);
  if (!owner || !acl || (!IsWellKnownSid(owner, WinLocalSystemSid) &&
      !IsWellKnownSid(owner, WinBuiltinAdministratorsSid))) {
    const bool trusted_owner = owner && (IsWellKnownSid(owner, WinLocalSystemSid) ||
                                         IsWellKnownSid(owner, WinBuiltinAdministratorsSid));
    return fail(trusted_owner ? Reason::kDaclNull : Reason::kOwnerUntrusted, ERROR_ACCESS_DENIED);
  }
  for (DWORD i = 0; i < acl->AceCount; ++i) {
    void* entry = nullptr;
    if (!GetAce(acl, i, &entry)) return fail(Reason::kAceRead, GetLastError());
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
    if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) {
      return fail(private_directory_internal::RejectedAceType(ace->Header.AceType), ERROR_ACCESS_DENIED);
    }
    PSID principal = const_cast<DWORD*>(&ace->SidStart);
    if (IsWellKnownSid(principal, WinLocalSystemSid) || IsWellKnownSid(principal, WinBuiltinAdministratorsSid) ||
        (runtime_user && EqualSid(principal, runtime_user))) continue;
    // Migrated generations deliberately suppress the owner's implicit WRITE_DAC
    // with an OWNER RIGHTS ACE. Accept that read-control-only restriction;
    // broader OWNER RIGHTS grants still fail the trusted-root validation.
    if (IsWellKnownSid(principal, WinCreatorOwnerRightsSid) && ace->Mask == READ_CONTROL) continue;
    if (!allow_packages) {
      return fail(private_directory_internal::RejectedTrustee(principal, desktop_user), ERROR_ACCESS_DENIED);
    }
    // Previously enrolled exact lowbox packages may own their access. No
    // ordinary desktop user/group ACE is accepted on the protected root.
    constexpr SID_IDENTIFIER_AUTHORITY package = SECURITY_APP_PACKAGE_AUTHORITY;
    if (!IsValidSid(principal) || std::memcmp(GetSidIdentifierAuthority(principal), &package, sizeof(package)) != 0 ||
        *GetSidSubAuthorityCount(principal) < 2 || *GetSidSubAuthority(principal, 0) != SECURITY_APP_PACKAGE_BASE_RID) {
      return fail(private_directory_internal::RejectedTrustee(principal, desktop_user), ERROR_ACCESS_DENIED);
    }
  }
  if (IsWellKnownSid(owner, WinBuiltinAdministratorsSid)) {
    // A trusted elevated importer may have created this private root. Only
    // after validating its entire ACL, normalize its owner on the pinned
    // object to the broker's SYSTEM identity. Do not replace its DACL.
    PSID system_owner = nullptr; BOOL defaulted = FALSE;
    if (!GetSecurityDescriptorOwner(raw, &system_owner, &defaulted) ||
        !system_owner || !IsWellKnownSid(system_owner, WinLocalSystemSid)) {
      return fail(Reason::kOwnerNormalizeDescriptor, ERROR_INVALID_OWNER);
    }
    status = SetSecurityInfo(directory.get(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
        system_owner, nullptr, nullptr, nullptr);
    if (status != ERROR_SUCCESS) return fail(Reason::kOwnerNormalizeSet, status);
    PSID checked_owner = nullptr; PSECURITY_DESCRIPTOR checked = nullptr;
    status = GetSecurityInfo(directory.get(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
        &checked_owner, nullptr, nullptr, nullptr, &checked);
    const LocalMemory checked_security(checked);
    if (status != ERROR_SUCCESS) return fail(Reason::kOwnerNormalizeQuery, status);
    if (!checked_owner || !IsWellKnownSid(checked_owner, WinLocalSystemSid)) {
      return fail(Reason::kOwnerNormalizeVerify, ERROR_ACCESS_DENIED);
    }
  }
  return ERROR_SUCCESS;
}

}  // namespace gesher::usb_storage
