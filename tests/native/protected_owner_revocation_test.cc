// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Exact-object migration over an owned Windows tree, never real app data.
#include <aclapi.h>
#include <sddl.h>
#include <winioctl.h>

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <vector>

#include "../../compat/framework/app_container.h"
#include "../../compat/usb_storage/protected_revocation_marker.h"
namespace {
void Check(bool v, const char *what) {
  if (!v) {
    std::fprintf(stderr, "FAIL %s Win32=%lu\n", what, GetLastError());
    std::exit(1);
  }
}
void Directory(const std::wstring &p) {
  Check(CreateDirectoryW(p.c_str(), nullptr) ||
            GetLastError() == ERROR_ALREADY_EXISTS,
        "own fixture directory");
}
void File(const std::wstring &p) {
  HANDLE f =
      CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
  Check(f != INVALID_HANDLE_VALUE, "own fixture file");
  DWORD n = 0;
  Check(WriteFile(f, "sentinel", 8, &n, nullptr) && n == 8,
        "actual sentinel bytes");
  CloseHandle(f);
}
bool HasGrant(const std::wstring& path, PSID trustee) {
  HANDLE file = CreateFileW(path.c_str(), READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  PACL acl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  Check(file != INVALID_HANDLE_VALUE &&
        GetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                        &acl, nullptr, &descriptor) == ERROR_SUCCESS && acl, "read actual FIFO ACL");
  bool found = false;
  for (DWORD i = 0; i < acl->AceCount; ++i) {
    void* raw = nullptr;
    Check(GetAce(acl, i, &raw), "read FIFO ACE");
    auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
    if (ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && EqualSid(&ace->SidStart, trustee)) found = true;
  }
  LocalFree(descriptor);
  CloseHandle(file);
  return found;
}
std::vector<BYTE> Dacl(const std::wstring &p) {
  DWORD n = 0;
  GetFileSecurityW(p.c_str(), DACL_SECURITY_INFORMATION, nullptr, 0, &n);
  std::vector<BYTE> bytes(n);
  Check(n && GetFileSecurityW(p.c_str(), DACL_SECURITY_INFORMATION,
                              bytes.data(), n, &n),
        "actual canary DACL snapshot");
  return bytes;
}
} // namespace
int wmain(int argc, wchar_t **argv) {
  namespace container = gesher::appcontainer;
  Check(argc == 2, "explicit disposable tree");
  std::wstring root(32768, L'\0');
  DWORD n = GetFullPathNameW(argv[1], (DWORD)root.size(), root.data(), nullptr);
  Check(n && n < root.size(), "actual fixture absolute path");
  root.resize(n);
  Directory(root);
  Directory(root + L"/current");
  Directory(root + L"/current/child");
  File(root + L"/current/child/private");
  File(root + L"/foreign-canary");
  PSID old = nullptr;
  Check(ConvertStringSidToSidW(L"S-1-15-2-111-222-333-444-555-666-777", &old),
        "fixture old SID");
  Check(container::Grant(root + L"/current", old, FILE_GENERIC_READ, true) == 0,
        "actual recursive explicit legacy grants");
  Directory(root + L"/current/inherited");
  File(root + L"/current/inherited/private");
  // A migrated FIFO can inherit the desktop grant. Do not silently skip it.
  const auto fifo = root + L"/current/inherited/fifo";
  HANDLE pipe_leaf = CreateFileW(fifo.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  struct { DWORD tag; WORD length, reserved; } tag{0x80000024, 0, 0};
  DWORD returned = 0;
  Check(pipe_leaf != INVALID_HANDLE_VALUE &&
        DeviceIoControl(pipe_leaf, FSCTL_SET_REPARSE_POINT, &tag, sizeof(tag), nullptr, 0, &returned, nullptr),
        "create LX FIFO under inherited grant");
  CloseHandle(pipe_leaf);
  Check(HasGrant(fifo, old), "inherited grant reaches FIFO");
  Check(container::RevokeTree(fifo, old) == ERROR_ACCESS_DENIED, "reject a reparse root");
  Check(container::RequireNoGrantTree(root + L"/current/inherited", old) == ERROR_ACCESS_DENIED,
        "inherited grant must remain visible");
  Check(container::RequireNoGrantTree(root + L"/current", old) ==
            ERROR_ACCESS_DENIED,
        "new install cannot attach to old still-canonical userdata");
  Check(container::RequireAppTrusteesTree(root + L"/current", {old}) == 0,
        "same-signer legacy package trustee is allowed for first migration");
  PSID foreign = nullptr;
  Check(
      ConvertStringSidToSidW(L"S-1-15-2-777-666-555-444-333-222-111", &foreign),
      "fixture unknown package SID");
  Check(container::Grant(root + L"/current/child/private", foreign,
                         FILE_GENERIC_READ, false) == 0,
        "actual unknown package trustee control");
  Check(container::RequireAppTrusteesTree(root + L"/current", {old}) ==
            ERROR_ACCESS_DENIED,
        "different-signer first migration cannot adopt old current data");
  Check(container::RevokeTree(root + L"/current", foreign) == 0,
        "remove fixture unknown trustee");
  LocalFree(foreign);
  Check(container::RevokeTree(root + L"/current", old) == 0,
        "exact-tree legacy grant removal");
  Check(container::RequireNoGrantTree(root + L"/current", old) == 0,
        "all explicit descendant legacy grants actually absent");
  Check(!HasGrant(fifo, old), "FIFO inherited grant was revoked");
  Check(container::Grant(root + L"/current", old, FILE_GENERIC_READ, true) == 0 &&
        HasGrant(fifo, old), "grant reaches migrated FIFO");
  Check(container::RevokeTree(root + L"/current", old) == 0 && !HasGrant(fifo, old),
        "revoke existing FIFO grant");
  Check((GetFileAttributesW(fifo.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) && DeleteFileW(fifo.c_str()),
        "revoke preserved FIFO");
  Check(container::Grant(root + L"/current/child/private", old,
                         FILE_GENERIC_READ, false) == 0,
        "actual stale leaf only control");
  Check(container::RequireNoGrantTree(root + L"/current", old) ==
            ERROR_ACCESS_DENIED,
        "old leaf cannot hide beneath a fresh root");
  Check(container::RevokeTree(root + L"/current", old) == 0,
        "clear owned stale-leaf control");
  std::wstring extended = root;
  std::replace(extended.begin(), extended.end(), L'/', L'\\');
  extended = L"\\\\?\\" + extended + L"\\current";
  for (int i = 0; i < 4; ++i) {
    extended += L"\\" + std::wstring(70, static_cast<wchar_t>(L'a' + i));
    Directory(extended);
  }
  File(extended + L"\\long-private");
  Check(container::Grant(extended + L"\\long-private", old, FILE_GENERIC_READ, false) == 0,
        "actual stale grant beyond MAX_PATH");
  Check(container::Grant(root + L"/current", old, FILE_GENERIC_READ, true) == 0,
        "normal root grants actual long descendants without skipping them");
  Check(container::RevokeTree(root + L"/current", old) == 0,
        "normal root revokes actual long descendants without skipping them");
  Check(container::RequireNoGrantTree(root + L"/current", old) == 0,
        "long descendant grant is actually absent after revocation");
  const auto marker = gesher::usb_storage::ProtectedRevocationPath(extended,
      L"12345678-1234-1234-1234-123456789abc", L"com.gesher.fixture");
  Check(marker.size() > MAX_PATH, "actual long protected-state marker path");
  Check(gesher::usb_storage::ProtectedRevocationMarker(marker, false) == 0,
        "missing optional long marker does not invent missing-parent failure");
  Check(gesher::usb_storage::ProtectedRevocationMarker(marker, true) == 0,
        "create and flush actual long revocation marker");
  Check(gesher::usb_storage::ProtectedRevocationMarker(marker, false) == 0,
        "retire exact long marker by its retained handle");
  Check(GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND,
        "long marker actually removed");
  Check(gesher::usb_storage::ProtectedRevocationMarker(extended + L"\\absent-parent\\marker", false) == ERROR_PATH_NOT_FOUND,
        "missing protected state parent remains an error");
  Check(CreateHardLinkW(marker.c_str(), (root + L"\\foreign-canary").c_str(), nullptr),
        "actual redirected marker hardlink control");
  Check(gesher::usb_storage::ProtectedRevocationMarker(marker, true) == ERROR_INVALID_DATA &&
        gesher::usb_storage::ProtectedRevocationMarker(marker, false) == ERROR_INVALID_DATA,
        "create/clear refuse an ambiguous nonempty linked marker");
  Check(DeleteFileW(marker.c_str()) != FALSE, "remove only fixture-owned marker link");
  const auto before = Dacl(root + L"/foreign-canary");
  Check(CreateHardLinkW((root + L"/current/child/alias").c_str(),
                        (root + L"/foreign-canary").c_str(), nullptr),
        "actual foreign-object hardlink canary");
  Check(container::RevokeTree(root + L"/current", old) == ERROR_ACCESS_DENIED,
        "unsupported multiply linked descendant fails migration closed");
  Check(container::RequireNoGrantTree(root + L"/current", old) ==
            ERROR_ACCESS_DENIED,
        "audit cannot claim unvisited linked object safe");
  Check(Dacl(root + L"/foreign-canary") == before,
        "outside canary DACL remains byte-for-byte unchanged");
  LocalFree(old);
  std::puts(
      "PASS actual Windows owner tree guards: stale root/leaf denial, exact "
      "descendant revocation, hardlink failure and unchanged foreign canary");
  return 0;
}
