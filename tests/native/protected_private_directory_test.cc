// Copyright (C) 2026 The Gesher Authors. All Rights Reserved. See LICENSE.
//
// Real NTFS directories, real security descriptors parsed from SDDL, a real
// file and a real junction, all checked by the production PrivateDirectory
// validator and its fixed diagnostic reasons. SYSTEM-owned fixtures and
// owner normalization need an elevated administrator with SeRestorePrivilege
// (the Windows CI runner). The privilege is enabled in this test process only.
// This does not install, start or qualify the protected runtime, and it never
// changes a directory outside its own fresh fixture root.
#include "../../compat/usb_storage/protected_private_directory.h"

#include <winioctl.h>

#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace gesher::usb_storage;
using Reason = PrivateDirectoryReason;

namespace {
int checks = 0, failures = 0, skipped = 0;

void Expect(bool okay, const char* name, const char* what) {
  ++checks;
  if (!okay) {
    ++failures;
    std::printf("FAIL %s: %s\n", name, what);
  }
}
[[noreturn]] void Fatal(const char* what, DWORD error) {
  std::printf("private directory fixture failure: %s win32=%lu\n", what, static_cast<unsigned long>(error));
  std::fflush(stdout);
  ExitProcess(2);
}
void Need(bool okay, const char* what) { if (!okay) Fatal(what, GetLastError()); }

struct Local {
  void* value = nullptr;
  Local() = default;
  Local(const Local&) = delete;
  Local& operator=(const Local&) = delete;
  ~Local() { if (value) LocalFree(value); }
};
struct File {
  HANDLE value = INVALID_HANDLE_VALUE;
  explicit File(HANDLE handle) : value(handle) {}
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  ~File() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

// Composes fixture SDDL only; SID text is never printed.
std::wstring Text(PSID sid) {
  Local raw;
  Need(ConvertSidToStringSidW(sid, reinterpret_cast<LPWSTR*>(&raw.value)) != FALSE, "convert fixture SID");
  return static_cast<const wchar_t*>(raw.value);
}
std::vector<BYTE> Sid(const wchar_t* text) {
  Local raw;
  Need(ConvertStringSidToSidW(text, &raw.value) != FALSE, "parse fixture SID");
  return std::vector<BYTE>(static_cast<BYTE*>(raw.value), static_cast<BYTE*>(raw.value) + GetLengthSid(raw.value));
}

class RestorePrivilege {
 public:
  RestorePrivilege() {
    Need(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES, &token_) != FALSE, "open process token");
    Need(LookupPrivilegeValueW(nullptr, L"SeRestorePrivilege", &luid_) != FALSE, "look up SeRestorePrivilege");
  }
  ~RestorePrivilege() { Set(false); CloseHandle(token_); }
  void Set(bool enabled) {
    TOKEN_PRIVILEGES request{};
    request.PrivilegeCount = 1;
    request.Privileges[0].Luid = luid_;
    request.Privileges[0].Attributes = enabled ? SE_PRIVILEGE_ENABLED : 0;
    SetLastError(ERROR_SUCCESS);
    if (!AdjustTokenPrivileges(token_, FALSE, &request, sizeof(request), nullptr, nullptr) ||
        GetLastError() == ERROR_NOT_ALL_ASSIGNED) {
      Fatal("adjust SeRestorePrivilege (run as an elevated administrator)", GetLastError());
    }
  }
 private:
  HANDLE token_ = nullptr;
  LUID luid_{};
};

struct Snapshot {
  bool exists = false;
  bool dacl_present = false;
  std::vector<BYTE> owner;
  BYTE acl_revision = 0;
  SECURITY_DESCRIPTOR_CONTROL dacl_control = 0;
  std::vector<std::vector<BYTE>> aces;
  bool operator==(const Snapshot&) const = default;
};
// Compare authorization data, not ACL allocation slack or reserved header
// bytes, which Windows may rebuild when only the owner is normalized. Keep
// every ACE byte in order, the ACL revision, and DACL inheritance controls.
Snapshot Take(HANDLE object) {
  Snapshot result;
  result.exists = true;
  PSID owner = nullptr;
  PACL dacl = nullptr;
  Local descriptor;
  Need(GetSecurityInfo(object, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
      &owner, nullptr, &dacl, nullptr, &descriptor.value) == ERROR_SUCCESS && owner, "read fixture owner and DACL");
  result.owner.assign(static_cast<BYTE*>(owner), static_cast<BYTE*>(owner) + GetLengthSid(owner));
  result.dacl_present = dacl != nullptr;
  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  Need(GetSecurityDescriptorControl(descriptor.value, &control, &revision) != FALSE, "read fixture DACL controls");
  result.dacl_control = control & (SE_DACL_PRESENT | SE_DACL_PROTECTED | SE_DACL_AUTO_INHERITED | SE_DACL_AUTO_INHERIT_REQ);
  if (dacl) {
    result.acl_revision = dacl->AclRevision;
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
      void* entry = nullptr;
      Need(GetAce(dacl, i, &entry) != FALSE, "read fixture ACE");
      const auto* header = static_cast<const ACE_HEADER*>(entry);
      result.aces.emplace_back(static_cast<BYTE*>(entry), static_cast<BYTE*>(entry) + header->AceSize);
    }
  }
  return result;
}
Snapshot Take(const std::wstring& path) {
  File object(CreateFileW(path.c_str(), READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (object.value == INVALID_HANDLE_VALUE) {
    Need(GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND, "open fixture for READ_CONTROL");
    return {};
  }
  return Take(object.value);
}
bool SameDacl(const Snapshot& left, const Snapshot& right) {
  return left.dacl_present == right.dacl_present && left.acl_revision == right.acl_revision &&
      left.dacl_control == right.dacl_control && left.aces == right.aces;
}
// Print structure and the first changed byte position, never trustee SID text.
// A real Windows owner update may rebuild security data; preserve the strict
// assertion below while making a failure actionable on the actual filesystem.
void DiagnoseDacl(const char* name, const Snapshot& before, const Snapshot& after) {
  std::printf("DACL difference %s: present=%d/%d revision=%u/%u control=0x%04x/0x%04x aces=%zu/%zu\n",
      name, before.dacl_present ? 1 : 0, after.dacl_present ? 1 : 0,
      static_cast<unsigned>(before.acl_revision), static_cast<unsigned>(after.acl_revision),
      static_cast<unsigned>(before.dacl_control), static_cast<unsigned>(after.dacl_control),
      before.aces.size(), after.aces.size());
  for (size_t i = 0; i < before.aces.size() && i < after.aces.size(); ++i) {
    if (before.aces[i] == after.aces[i]) continue;
    size_t byte = 0;
    while (byte < before.aces[i].size() && byte < after.aces[i].size() &&
           before.aces[i][byte] == after.aces[i][byte]) ++byte;
    std::printf("DACL difference %s: ace=%zu bytes=%zu/%zu first-changed-byte=%zu\n",
        name, i, before.aces[i].size(), after.aces[i].size(), byte);
    // Header type/flags and access mask only; the trustee SID stays unprinted.
    if (before.aces[i].size() >= 8 && after.aces[i].size() >= 8) {
      DWORD before_mask = 0, after_mask = 0;
      std::memcpy(&before_mask, &before.aces[i][4], sizeof(before_mask));
      std::memcpy(&after_mask, &after.aces[i][4], sizeof(after_mask));
      std::printf("DACL difference %s: ace=%zu type=0x%02x/0x%02x flags=0x%02x/0x%02x mask=0x%08lx/0x%08lx\n",
          name, i, static_cast<unsigned>(before.aces[i][0]), static_cast<unsigned>(after.aces[i][0]),
          static_cast<unsigned>(before.aces[i][1]), static_cast<unsigned>(after.aces[i][1]),
          static_cast<unsigned long>(before_mask), static_cast<unsigned long>(after_mask));
    }
  }
}
// Windows documents that an owner change converts each explicit (not
// inherited) OWNER RIGHTS ACE into an inherit-only ACE, so it stops limiting
// the new owner. The production validator never edits the DACL; it only sets
// the owner. Expect exactly that system-made change and nothing else: same
// ACE count, order, types, masks and trustees, with INHERIT_ONLY_ACE added
// only to explicit OWNER RIGHTS ACEs.
Snapshot AfterOwnerChange(Snapshot expected) {
  for (auto& ace : expected.aces) {
    if (ace.size() < 8 + sizeof(SID)) continue;
    if (!IsValidSid(&ace[8]) || !IsWellKnownSid(&ace[8], WinCreatorOwnerRightsSid)) continue;
    if (ace[1] & INHERITED_ACE) continue;
    ace[1] = static_cast<BYTE>(ace[1] | INHERIT_ONLY_ACE);
  }
  return expected;
}
bool OwnerIs(const Snapshot& snapshot, WELL_KNOWN_SID_TYPE type) {
  return !snapshot.owner.empty() && IsWellKnownSid(const_cast<BYTE*>(snapshot.owner.data()), type);
}

class Fixtures {
 public:
  explicit Fixtures(std::wstring root) : root_(std::move(root)) {}
  ~Fixtures() {
    for (auto it = created_.rbegin(); it != created_.rend(); ++it) {
      if (!RemoveDirectoryW(it->c_str())) DeleteFileW(it->c_str());
    }
  }
  const std::wstring& root() const { return root_; }
  std::wstring Path(const wchar_t* name) const { return root_ + L"\\" + name; }
  void Track(const std::wstring& path) { created_.push_back(path); }
  // Returns false only when NTFS refuses the descriptor itself.
  bool Directory(const std::wstring& path, const std::wstring& sddl, DWORD* refused = nullptr) {
    Local descriptor;
    Need(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
        &descriptor.value, nullptr) != FALSE, "parse fixture SDDL");
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.value, FALSE};
    if (!CreateDirectoryW(path.c_str(), &attributes)) {
      const DWORD error = GetLastError();
      if (refused && (error == ERROR_INVALID_ACL || error == ERROR_INVALID_SECURITY_DESCR ||
                      error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_PARAMETER)) {
        *refused = error;
        return false;
      }
      Fatal("create fixture directory", error);
    }
    Track(path);
    return true;
  }
  void RegularFile(const std::wstring& path) {
    File file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    Need(file.value != INVALID_HANDLE_VALUE, "create fixture file");
    Track(path);
  }
  void Junction(const std::wstring& path, const std::wstring& target) {
    Need(CreateDirectoryW(path.c_str(), nullptr) != FALSE, "create fixture junction");
    Track(path);
    File file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    Need(file.value != INVALID_HANDLE_VALUE, "open fixture junction");
    const std::wstring native = L"\\??\\" + target;
    struct Header {
      DWORD tag;
      WORD length, reserved, substitute_offset, substitute_length, print_offset, print_length;
    } header{IO_REPARSE_TAG_MOUNT_POINT, 0, 0, 0, static_cast<WORD>(native.size() * sizeof(wchar_t)),
        static_cast<WORD>((native.size() + 1) * sizeof(wchar_t)), static_cast<WORD>(target.size() * sizeof(wchar_t))};
    std::vector<BYTE> buffer(sizeof(header) + (native.size() + target.size() + 2) * sizeof(wchar_t));
    header.length = static_cast<WORD>(buffer.size() - 8);
    std::memcpy(buffer.data(), &header, sizeof(header));
    std::memcpy(&buffer.at(sizeof(header)), native.c_str(), header.substitute_length);
    std::memcpy(&buffer.at(sizeof(header) + header.print_offset), target.c_str(), header.print_length);
    DWORD returned = 0;
    Need(DeviceIoControl(file.value, FSCTL_SET_REPARSE_POINT, buffer.data(), static_cast<DWORD>(buffer.size()),
        nullptr, 0, &returned, nullptr) != FALSE, "set fixture junction");
  }
 private:
  std::wstring root_;
  std::vector<std::wstring> created_;
};

enum class OwnerAfter { kUnchanged, kSystem };

// Runs the production validator once with diagnostics and, for a refusal,
// again without any diagnostic or desktop-user input: the status must match.
void Validate(const char* name, const std::wstring& path, PSID runtime, bool packages, PSID desktop,
              DWORD want_status, Reason want_reason, OwnerAfter owner_after = OwnerAfter::kUnchanged) {
  const Snapshot before = Take(path);
  PrivateDirectoryDiagnostic diagnostic;
  diagnostic.desktop_user = desktop;
  diagnostic.reason = Reason::kAceRead;  // Must be overwritten, including on success.
  const DWORD status = PrivateDirectory(path, runtime, packages, &diagnostic);
  std::printf("private directory %s: win32=%lu reason=%s\n", name, static_cast<unsigned long>(status),
              PrivateDirectoryReasonCode(diagnostic.reason));
  Expect(status == want_status, name, "returned status");
  Expect(diagnostic.reason == want_reason, name, "diagnostic reason");
  Expect((status == ERROR_SUCCESS) == (diagnostic.reason == Reason::kNone), name, "reason matches success");
  const Snapshot after = Take(path);
  if (before.exists) {
    // No repair: the DACL is never replaced, and only an accepted
    // Administrators owner is normalized to SYSTEM.
    const Snapshot expected = owner_after == OwnerAfter::kSystem ? AfterOwnerChange(before) : before;
    if (!SameDacl(after, expected)) DiagnoseDacl(name, expected, after);
    Expect(after.exists && SameDacl(after, expected), name,
           owner_after == OwnerAfter::kSystem
               ? "DACL unchanged except Windows' inherit-only marking of explicit OWNER RIGHTS ACEs"
               : "DACL ACEs, order, revision and inheritance unchanged");
    if (owner_after == OwnerAfter::kSystem) {
      Expect(OwnerIs(before, WinBuiltinAdministratorsSid) && OwnerIs(after, WinLocalSystemSid), name,
             "Administrators owner normalized to SYSTEM");
    } else {
      Expect(after.owner == before.owner, name, "owner unchanged");
    }
  }
  if (status != ERROR_SUCCESS && before.exists) {
    Expect(PrivateDirectory(path, runtime, packages) == status, name, "status independent of diagnostics");
    Expect(Take(path) == before, name, "repeated refusal changes nothing");
  }
}

void CodesAreFixedLiterals() {
  std::set<std::string_view> seen;
  for (unsigned value = 0; value <= static_cast<unsigned>(kLastPrivateDirectoryReason); ++value) {
    const std::string_view code = PrivateDirectoryReasonCode(static_cast<Reason>(value));
    const bool shape = !code.empty() && code.size() <= 32 && code.front() != '-' && code.back() != '-' &&
        code.find_first_not_of("abcdefghijklmnopqrstuvwxyz_") == std::string_view::npos;
    Expect(shape, "reason-codes", "lowercase letters and underscores only, at most 32 characters");
    Expect(seen.insert(code).second, "reason-codes", "unique code");
  }
  Expect(seen.size() == static_cast<size_t>(kLastPrivateDirectoryReason) + 1, "reason-codes", "closed set size");
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  HANDLE raw = nullptr;
  Need(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw) != FALSE, "query process token");
  File token(raw);
  TOKEN_ELEVATION elevation{};
  DWORD bytes = 0;
  Need(GetTokenInformation(token.value, TokenElevation, &elevation, sizeof(elevation), &bytes) != FALSE, "query elevation");
  if (!elevation.TokenIsElevated) {
    std::printf("private directory test requires an elevated administrator\n");
    return 2;
  }
  alignas(TOKEN_USER) BYTE user_buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  Need(GetTokenInformation(token.value, TokenUser, user_buffer, sizeof(user_buffer), &bytes) != FALSE, "query token user");
  // The currently authenticated user of this process stands for the desktop user.
  const PSID desktop = reinterpret_cast<TOKEN_USER*>(user_buffer)->User.Sid;
  const std::wstring desktop_text = Text(desktop);

  CodesAreFixedLiterals();

  // Synthetic trustees: never real accounts on the runner.
  auto runtime = Sid(L"S-1-5-80-1111111111-2222222222-3333333333-444444444-555555555");
  auto package = Sid(L"S-1-15-2-1111111111-2222222222-3333333333-444444444-555555555-666666666-777777777");
  const std::wstring runtime_text = Text(runtime.data()), package_text = Text(package.data());
  const std::wstring other_account = L"S-1-5-21-1111111111-2222222222-3333333333-1001";
  const std::wstring capability = L"S-1-15-3-1";  // internetClient

  std::wstring base;
  if (argc > 1) {
    base = argv[1];
  } else {
    wchar_t temporary[MAX_PATH + 1]{};
    Need(GetTempPathW(MAX_PATH + 1, temporary) != 0, "temporary directory");
    base = std::wstring(temporary) + L"gesher-private-directory-test";
  }
  if (!CreateDirectoryW(base.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) Fatal("create base", GetLastError());
  // A fresh child per run, so a retried check never meets an earlier fixture.
  const std::wstring root = base + L"\\run-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
  Need(CreateDirectoryW(root.c_str(), nullptr) != FALSE, "create fresh fixture root");

  RestorePrivilege restore;
  {
    Fixtures fixtures(root);
    restore.Set(true);
    const std::wstring trusted = L"(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
    const std::wstring accepted = trusted + L"(A;OICI;FA;;;" + runtime_text + L")(A;;RC;;;OW)(A;OICI;FA;;;" + package_text + L")";

    // Accepted trustees, unchanged.
    auto path = fixtures.Path(L"accept-system");
    fixtures.Directory(path, L"O:SYG:SYD:P" + accepted);
    Validate("accept-system-owner", path, runtime.data(), true, desktop, ERROR_SUCCESS, Reason::kNone);
    path = fixtures.Path(L"accept-admin");
    fixtures.Directory(path, L"O:BAG:SYD:P" + accepted);
    Validate("accept-admin-owner-normalized", path, runtime.data(), true, desktop, ERROR_SUCCESS, Reason::kNone,
             OwnerAfter::kSystem);
    path = fixtures.Path(L"create-new");
    fixtures.Track(path);
    Validate("create-new", path, runtime.data(), true, desktop, ERROR_SUCCESS, Reason::kNone);
    {
      const Snapshot created = Take(path);
      Expect(created.exists && OwnerIs(created, WinLocalSystemSid), "create-new", "created with SYSTEM owner");
    }

    // Trustees the policy refuses, each with its fixed reason.
    path = fixtures.Path(L"desktop-user");
    fixtures.Directory(path, L"O:SYG:SYD:P" + accepted + L"(A;OICI;FA;;;" + desktop_text + L")");
    Validate("reject-desktop-user", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kAceDesktopUser);
    {
      // Without the authenticated desktop SID the same ACE is only "another
      // account"; the decision and status do not depend on classification.
      PrivateDirectoryDiagnostic unclassified;
      const DWORD status = PrivateDirectory(path, runtime.data(), true, &unclassified);
      Expect(status == ERROR_ACCESS_DENIED && unclassified.reason != Reason::kAceDesktopUser &&
             unclassified.reason != Reason::kNone, "reject-desktop-user-unclassified", "same refusal, generic reason");
    }
    path = fixtures.Path(L"users-group");
    fixtures.Directory(path, L"O:SYG:SYD:P" + trusted + L"(A;OICI;FA;;;BU)");
    Validate("reject-users-group", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kAceOtherTrustee);
    path = fixtures.Path(L"everyone");
    fixtures.Directory(path, L"O:SYG:SYD:P" + trusted + L"(A;;FR;;;WD)");
    Validate("reject-everyone", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kAceOtherTrustee);
    path = fixtures.Path(L"other-account");
    fixtures.Directory(path, L"O:SYG:SYD:P" + trusted + L"(A;OICI;FA;;;" + other_account + L")");
    Validate("reject-other-account", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kAceOtherAccount);
    path = fixtures.Path(L"deny");
    fixtures.Directory(path, L"O:SYG:SYD:P(D;OICI;FA;;;" + other_account + L")" + trusted);
    Validate("reject-deny", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kAceDeny);
    path = fixtures.Path(L"object");
    DWORD refused = ERROR_SUCCESS;
    if (fixtures.Directory(path, L"O:SYG:SYD:P" + trusted +
            L"(OA;;FA;bf967aba-0de6-11d0-a285-00aa003049e2;;" + other_account + L")", &refused)) {
      Validate("reject-object", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kAceObject);
    } else {
      ++skipped;
      std::printf("private directory reject-object: NTFS refused the object-ACE fixture win32=%lu; validator not reached\n",
                  static_cast<unsigned long>(refused));
    }
    path = fixtures.Path(L"capability");
    fixtures.Directory(path, L"O:SYG:SYD:P" + trusted + L"(A;OICI;FA;;;" + capability + L")");
    Validate("reject-capability", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kAceCapability);
    path = fixtures.Path(L"package-not-allowed");
    fixtures.Directory(path, L"O:SYG:SYD:P" + trusted + L"(A;OICI;FA;;;" + package_text + L")");
    Validate("reject-package-where-not-allowed", path, nullptr, false, desktop, ERROR_ACCESS_DENIED, Reason::kAcePackage);
    Validate("accept-package-where-allowed", path, nullptr, true, desktop, ERROR_SUCCESS, Reason::kNone);
    path = fixtures.Path(L"runtime-not-expected");
    fixtures.Directory(path, L"O:SYG:SYD:P" + trusted + L"(A;OICI;FA;;;" + runtime_text + L")");
    Validate("reject-runtime-where-not-expected", path, nullptr, false, desktop, ERROR_ACCESS_DENIED,
             Reason::kAceOtherTrustee);
    path = fixtures.Path(L"owner-rights-broad");
    fixtures.Directory(path, L"O:SYG:SYD:P" + trusted + L"(A;;FA;;;OW)");
    Validate("reject-broad-owner-rights", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED,
             Reason::kAceOwnerRights);
    path = fixtures.Path(L"null-dacl");
    fixtures.Directory(path, L"O:SYG:SYD:NO_ACCESS_CONTROL");
    Validate("reject-null-dacl", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kDaclNull);
    path = fixtures.Path(L"untrusted-owner");
    fixtures.Directory(path, L"O:" + desktop_text + L"G:SYD:P" + trusted);
    Validate("reject-untrusted-owner", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kOwnerUntrusted);

    // Objects that are not plain directories.
    path = fixtures.Path(L"regular-file");
    fixtures.RegularFile(path);
    Validate("reject-not-directory", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kNotDirectory);
    path = fixtures.Path(L"junction");
    fixtures.Junction(path, fixtures.Path(L"accept-system"));
    Validate("reject-reparse-point", path, runtime.data(), true, desktop, ERROR_ACCESS_DENIED, Reason::kReparsePoint);

    // Windows API failures keep their own status.
    Validate("create-missing-parent", fixtures.Path(L"missing\\child"), runtime.data(), true, desktop,
             ERROR_PATH_NOT_FOUND, Reason::kCreate);
    restore.Set(false);
    path = fixtures.Path(L"create-without-restore");
    fixtures.Track(path);
    {
      PrivateDirectoryDiagnostic diagnostic;
      const DWORD status = PrivateDirectory(path, runtime.data(), true, &diagnostic);
      std::printf("private directory create-without-restore: win32=%lu reason=%s\n",
                  static_cast<unsigned long>(status), PrivateDirectoryReasonCode(diagnostic.reason));
      Expect(status != ERROR_SUCCESS && diagnostic.reason == Reason::kCreate && !Take(path).exists,
             "create-without-restore", "SYSTEM-owned creation refused by Windows");
    }
    path = fixtures.Path(L"normalize-without-restore");
    fixtures.Directory(path, L"O:BAG:SYD:P" + trusted);
    {
      const Snapshot before = Take(path);
      PrivateDirectoryDiagnostic diagnostic;
      const DWORD status = PrivateDirectory(path, runtime.data(), true, &diagnostic);
      std::printf("private directory normalize-without-restore: win32=%lu reason=%s\n",
                  static_cast<unsigned long>(status), PrivateDirectoryReasonCode(diagnostic.reason));
      Expect(status != ERROR_SUCCESS && diagnostic.reason == Reason::kOwnerNormalizeSet,
             "normalize-without-restore", "SetSecurityInfo status and reason");
      Expect(Take(path) == before, "normalize-without-restore", "owner and DACL unchanged");
    }
    path = fixtures.Path(L"open-denied");
    fixtures.Directory(path, L"O:BAG:SYD:P" + trusted);
    {
      // Hold an inspection handle before removing this process's access.
      // Reopening for the before/after snapshot would itself be denied and
      // would prevent the production open-denied case from running at all.
      File held(CreateFileW(path.c_str(), READ_CONTROL | WRITE_DAC,
          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
      Need(held.value != INVALID_HANDLE_VALUE, "pin open-denied fixture");
      Local denied_descriptor;
      Need(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;SY)", SDDL_REVISION_1,
          &denied_descriptor.value, nullptr) != FALSE, "parse open-denied DACL");
      PACL denied_dacl = nullptr;
      BOOL present = FALSE, defaulted = FALSE;
      Need(GetSecurityDescriptorDacl(denied_descriptor.value, &present, &denied_dacl, &defaulted) != FALSE &&
          present && denied_dacl, "read open-denied DACL");
      Need(SetSecurityInfo(held.value, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
          nullptr, nullptr, denied_dacl, nullptr) == ERROR_SUCCESS, "restrict open-denied fixture");
      const Snapshot before = Take(held.value);
      PrivateDirectoryDiagnostic diagnostic;
      const DWORD status = PrivateDirectory(path, runtime.data(), true, &diagnostic);
      std::printf("private directory reject-open: win32=%lu reason=%s\n",
          static_cast<unsigned long>(status), PrivateDirectoryReasonCode(diagnostic.reason));
      Expect(status == ERROR_ACCESS_DENIED && diagnostic.reason == Reason::kOpen,
          "reject-open", "production open refused with its own status and reason");
      Expect(PrivateDirectory(path, runtime.data(), true) == status,
          "reject-open", "status independent of diagnostics");
      Expect(Take(held.value) == before, "reject-open", "held owner and DACL unchanged after both refusals");
      // Restore fixture access solely for cleanup, after the assertions.
      Local cleanup_descriptor;
      Need(ConvertStringSecurityDescriptorToSecurityDescriptorW((L"D:P" + trusted).c_str(), SDDL_REVISION_1,
          &cleanup_descriptor.value, nullptr) != FALSE, "parse cleanup DACL");
      PACL cleanup_dacl = nullptr;
      Need(GetSecurityDescriptorDacl(cleanup_descriptor.value, &present, &cleanup_dacl, &defaulted) != FALSE &&
          present && cleanup_dacl, "read cleanup DACL");
      Need(SetSecurityInfo(held.value, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
          nullptr, nullptr, cleanup_dacl, nullptr) == ERROR_SUCCESS, "restore fixture cleanup access");
    }
    restore.Set(true);
  }
  RemoveDirectoryW(root.c_str());
  if (failures) {
    std::printf("private directory diagnostics: %d of %d checks failed\n", failures, checks);
    return 1;
  }
  std::printf("private directory diagnostics: all passed (%d checks, %d fixtures refused by NTFS)\n", checks, skipped);
  return 0;
}
