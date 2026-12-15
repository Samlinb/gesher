// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <string>
#include <string_view>

namespace gesher::zygote {
struct HeldCodeResult {
  bool held;
  const char* reason;
  DWORD error = ERROR_SUCCESS;
};
// A directory rename on Windows can fail with ACCESS_DENIED when a child
// file is still open. Require independent evidence of that condition. This
// probe neither changes an ACL nor opens an object under another identity.
inline HeldCodeResult HeldInstallationCode(const std::wstring& code, const std::wstring& trash) {
  constexpr DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  struct File {
    HANDLE value;
    ~File() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    bool regular(bool directory) const {
      BY_HANDLE_FILE_INFORMATION info{};
      return value != INVALID_HANDLE_VALUE && GetFileInformationByHandle(value, &info) &&
          !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
          bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == directory &&
          (directory || (info.nNumberOfLinks == 1 && (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY)));
    }
  };
  constexpr DWORD directory = FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS;
  {
    File source{CreateFileW(code.c_str(), DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        sharing, nullptr, OPEN_EXISTING, directory, nullptr)};
    if (source.value == INVALID_HANDLE_VALUE) return {false, "source-delete", GetLastError()};
    File destination{CreateFileW(trash.c_str(), FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES,
        sharing, nullptr, OPEN_EXISTING, directory, nullptr)};
    if (destination.value == INVALID_HANDLE_VALUE) return {false, "target-create", GetLastError()};
    if (!source.regular(true) || !destination.regular(true)) return {false, "invalid-directory"};
  }  // Directory enumeration need not share DELETE.
  WIN32_FIND_DATAW entry{};
  struct Search {
    HANDLE value;
    ~Search() { if (value != INVALID_HANDLE_VALUE) FindClose(value); }
  } search{FindFirstFileW((code + L"\\*.apk").c_str(), &entry)};
  if (search.value == INVALID_HANDLE_VALUE) return {false, "apk-enumeration", GetLastError()};
  bool held = false, base = false;
  unsigned count = 0;
  do {
    if (++count > 128) return {false, "apk-count"};
    const auto path = code + L"\\" + entry.cFileName;
    {
      File apk{CreateFileW(path.c_str(), GENERIC_READ, sharing, nullptr, OPEN_EXISTING,
          FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
      if (apk.value == INVALID_HANDLE_VALUE) return {false, "apk-read", GetLastError()};
      if (!apk.regular(false)) return {false, "invalid-apk"};
    }
    if (std::wstring_view(entry.cFileName) == L"base.apk") base = true;
    // The ordinary read above must close before testing for other readers.
    File probe{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    if (probe.value == INVALID_HANDLE_VALUE) {
      DWORD error = GetLastError();
      if (error != ERROR_SHARING_VIOLATION) return {false, "apk-probe", error};
      held = true;
    }
  } while (FindNextFileW(search.value, &entry));
  DWORD error = GetLastError();
  if (error != ERROR_NO_MORE_FILES) return {false, "apk-enumeration", error};
  if (!base) return {false, "missing-base"};
  if (!held) return {false, "no-shared-reader"};
  return {true, "shared-reader", ERROR_SHARING_VIOLATION};
}
}  // namespace gesher::zygote
