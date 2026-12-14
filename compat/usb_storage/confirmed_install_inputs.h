// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace gesher::usb_storage {
// Run as the desktop caller. Preserve the loose APK snapshot's conventional
// companions in the same private slot; Installer still checks package ownership
// and the complete confirmed digest before publishing anything.
inline DWORD ConfirmedInstallCompanions(const std::wstring& source, std::vector<std::wstring>* paths) {
  paths->clear();
  const auto slash = source.find_last_of(L'\\');
  if (slash == std::wstring::npos) return ERROR_INVALID_NAME;
  const auto directory = source.substr(0, slash + 1);
  const auto leaf = source.substr(slash + 1);
  auto extension = leaf.substr(leaf.find_last_of(L'.') == std::wstring::npos ? leaf.size() : leaf.find_last_of(L'.'));
  for (auto& c : extension) if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
  if (extension != L".apk") return ERROR_SUCCESS; // Bundles already contain their input set.
  std::vector<std::wstring> apks{leaf};
  WIN32_FIND_DATAW entry{};
  HANDLE search = FindFirstFileW((L"\\\\?\\" + directory + L"*").c_str(), &entry);
  if (search == INVALID_HANDLE_VALUE) return GetLastError();
  DWORD status = ERROR_SUCCESS;
  do {
    const std::wstring name(entry.cFileName);
    if (name != leaf && (name.starts_with(L"split_") || name.starts_with(L"config.")) && name.ends_with(L".apk")) {
      if (entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
        status = ERROR_ACCESS_DENIED; break;
      }
      if (apks.size() >= 128) { status = ERROR_TOO_MANY_NAMES; break; }
      apks.push_back(name);
      paths->push_back(directory + name);
    }
  } while (FindNextFileW(search, &entry));
  if (status == ERROR_SUCCESS && GetLastError() != ERROR_NO_MORE_FILES) status = GetLastError();
  FindClose(search);
  if (status != ERROR_SUCCESS) return status;
  for (const auto& apk : apks) {
    const auto metadata = directory + (apk.ends_with(L".apk") ? apk.substr(0, apk.size() - 4) + L".dm" : apk + L".dm");
    const DWORD attributes = GetFileAttributesW((L"\\\\?\\" + metadata).c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
      const DWORD error = GetLastError();
      if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) continue;
      return error;
    }
    // A foreign APK's unusable metadata is irrelevant to HostInstallSnapshot.
    // A relevant missing/invalid companion cannot satisfy the confirmed digest.
    if (attributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) return ERROR_ACCESS_DENIED;
    paths->push_back(metadata);
  }
  return ERROR_SUCCESS;
}
}
