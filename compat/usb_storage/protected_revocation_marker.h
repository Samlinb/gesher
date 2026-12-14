// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <string>

namespace gesher::usb_storage {
// The authority supplies its verified, pinned owner-state directory and already
// validated package/installation owner. Do not use this with a desktop path.
inline std::wstring ProtectedStateFilePath(const std::wstring& directory, const std::wstring& leaf) {
  const std::wstring root = directory.starts_with(L"\\\\?\\") ? directory : L"\\\\?\\" + directory;
  return root + L"\\" + leaf;
}
inline std::wstring ProtectedRevocationPath(const std::wstring& directory,
    const std::wstring& owner, const std::wstring& package) {
  return ProtectedStateFilePath(directory, L"revoked." + owner + L"." + package);
}
inline DWORD ProtectedRevocationMarker(const std::wstring& path, bool create) {
  const HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | (create ? GENERIC_WRITE : DELETE),
      0, nullptr, create ? OPEN_ALWAYS : OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    // Only the optional leaf can be absent. Missing/redirected state parents
    // or access failures are not evidence of a cleared installation fence.
    return !create && error == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : error;
  }
  struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(file, &info)) return GetLastError();
  if (GetFileType(file) != FILE_TYPE_DISK ||
      (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
      info.nNumberOfLinks != 1 || info.nFileSizeLow || info.nFileSizeHigh) return ERROR_INVALID_DATA;
  if (create) return FlushFileBuffers(file) ? ERROR_SUCCESS : GetLastError();
  FILE_DISPOSITION_INFO remove{TRUE};
  return SetFileInformationByHandle(file, FileDispositionInfo, &remove, sizeof(remove)) ? ERROR_SUCCESS : GetLastError();
}
} // namespace gesher::usb_storage
