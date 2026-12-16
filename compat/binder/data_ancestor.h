// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <gesher/rooted_storage.h>
#include <algorithm>
#include <cerrno>

namespace gesher::data_ancestor {
// The only selectors are exact directory prefixes of the broker's own data
// location and the two fixed parents under it. No application package name,
// arbitrary child, PC volume or guest-provided environment variable is used.
inline int Query(const wchar_t* trusted_data, std::wstring_view requested,
                 rooted_storage_wire::DataAncestor* result) {
  if (!trusted_data || !result || requested.size() <= 3 || requested.size() > 4096) return EACCES;
  std::wstring root(trusted_data);
  if (root.starts_with(L"\\\\?\\")) root.erase(0, 4);
  if (root.size() <= 3 || root[1] != L':' || root[2] != L'\\' ||
      !((root[0] >= L'A' && root[0] <= L'Z') || (root[0] >= L'a' && root[0] <= L'z'))) return EACCES;
  const std::wstring credential = root + L"\\data";
  const std::wstring device = root + L"\\user_de\\0";
  const auto prefix = [&](const std::wstring& path) {
    return requested.size() <= path.size() &&
        (requested.size() == path.size() || path[requested.size()] == L'\\') &&
        requested.substr(1) == std::wstring_view(path).substr(1, requested.size() - 1) &&
        CompareStringOrdinal(requested.data(), 1, path.data(), 1, TRUE) == CSTR_EQUAL;
  };
  const std::wstring* path = prefix(credential) ? &credential : prefix(device) ? &device : nullptr;
  if (!path) return EACCES;

  // Rebuild the path solely from the trusted root. Rooted Open holds each
  // intermediate directory and refuses reparse points including the leaf.
  const HANDLE drive = CreateFileW(root.substr(0, 3).c_str(), FILE_READ_ATTRIBUTES | FILE_TRAVERSE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (drive == INVALID_HANDLE_VALUE) return EACCES;
  std::wstring relative = path->substr(3, requested.size() - 3);
  std::replace(relative.begin(), relative.end(), L'\\', L'/');
  HANDLE directory = INVALID_HANDLE_VALUE;
  rooted_storage::OpenRequest metadata;
  metadata.access = rooted_storage::Access::kMetadata;
  metadata.directory = true;
  const int error = rooted_storage::Open({drive, INVALID_HANDLE_VALUE}, rooted_storage::Area::kCredential,
      relative, metadata, &directory);
  CloseHandle(drive);
  if (error) return error;
  BY_HANDLE_FILE_INFORMATION info{};
  FILE_BASIC_INFO basic{};
  FILE_STANDARD_INFO standard{};
  const bool ok = GetFileInformationByHandle(directory, &info) &&
      GetFileInformationByHandleEx(directory, FileBasicInfo, &basic, sizeof(basic)) &&
      GetFileInformationByHandleEx(directory, FileStandardInfo, &standard, sizeof(standard)) &&
      standard.Directory && !standard.DeletePending && !(basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
  CloseHandle(directory);
  if (!ok) return EACCES;
  *result = {(uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow,
      static_cast<uint64_t>(standard.AllocationSize.QuadPart), basic.LastAccessTime.QuadPart,
      basic.LastWriteTime.QuadPart, basic.ChangeTime.QuadPart, info.dwVolumeSerialNumber, info.nNumberOfLinks};
  return 0;
}
}  // namespace gesher::data_ancestor
