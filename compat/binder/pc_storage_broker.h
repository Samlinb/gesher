// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "desktop_filesystem_wire.h"
#include "shared_storage_broker.h"
#include <functional>
namespace gesher::pc_storage_broker {
using Call =
    std::function<DWORD(uint32_t, const std::vector<std::wstring> &, uint32_t,
                        HANDLE *, std::vector<std::wstring> *)>;
inline int Dispatch(const wchar_t *data, const binder_peer::Peer &guest,
                    const rooted_storage_wire::Request &request,
                    const std::wstring &path, const std::wstring &target,
                    binder_peer::OwnedHandle *opened, bool *created,
                    const Call &call) {
  namespace rooted = rooted_storage;
  namespace wire = rooted_storage_wire;
  namespace media = shared_storage_broker;
  if (!data || !*data || request.source_area != wire::kInstalledPc ||
      !media::Valid(request) || !media::ValidPackage(guest.package))
    return EACCES;
  binder_peer::OwnedHandle device(CreateFileW(
      data, FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (device.get() == INVALID_HANDLE_VALUE)
    return EACCES;
  rooted::Roots roots{device.get(), INVALID_HANDLE_VALUE};
  shared_storage_policy::StorageMode mode{};
  int mask = 0;
  if (!media::Load(roots, guest,
                   std::wstring(guest.package.begin(), guest.package.end()),
                   &mode, &mask))
    return EACCES;
  binder_peer::OwnedHandle settings;
  rooted::OpenRequest read;
  const wchar_t *snapshot = _wgetenv(L"GESHER_DESKTOP_RESOURCES");
  if (snapshot && *snapshot) {
    settings.reset(CreateFileW(
        (std::wstring(snapshot) + L"\\pc-storage.properties").c_str(),
        GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (settings.get() == INVALID_HANDLE_VALUE)
      return EACCES;
  } else if (media::OpenUnder(roots, L"system/pc-storage.properties", read,
                              &settings))
    return EACCES;
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(settings.get(), &size) || size.QuadPart < 0 ||
      size.QuadPart > 65536)
    return EACCES;
  std::string content(static_cast<size_t>(size.QuadPart), '\0');
  DWORD received = 0;
  if (!ReadFile(settings.get(), content.data(),
                static_cast<DWORD>(content.size()), &received, nullptr) ||
      received != content.size())
    return EACCES;
  bool enabled = false;
  uint32_t drives = 0;
  const auto trim = [](std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
      value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                              value.back() == '\r'))
      value.remove_suffix(1);
    return value;
  };
  size_t position = 0;
  while (position < content.size()) {
    auto end = content.find('\n', position);
    auto line = trim(std::string_view(content).substr(
        position,
        end == content.npos ? content.size() - position : end - position));
    position = end == content.npos ? content.size() : end + 1;
    auto equals = line.find('=');
    if (equals == line.npos)
      continue;
    auto key = trim(line.substr(0, equals)),
         value = trim(line.substr(equals + 1));
    if (key == "pc_storage_enabled")
      enabled = value == "true";
    else if (key == "pc_drives") {
      while (!value.empty()) {
        auto comma = value.find(',');
        auto drive = trim(value.substr(0, comma));
        if (drive.size() == 1 || (drive.size() == 2 && drive[1] == ':')) {
          char upper =
              drive[0] >= 'a' && drive[0] <= 'z' ? drive[0] - 32 : drive[0];
          if (upper >= 'A' && upper <= 'Z')
            drives |= 1u << (upper - 'A');
        }
        if (comma == value.npos)
          break;
        value.remove_prefix(comma + 1);
      }
    }
  }
  if (!enabled)
    return EACCES;
  wchar_t image[32768]{};
  DWORD length = GetModuleFileNameW(nullptr, image, 32768);
  if (!length || length >= 32768)
    return EIO;
  std::wstring runtime(image, length);
  auto slash = runtime.find_last_of(L'\\');
  if (slash == runtime.npos)
    return EIO;
  runtime.resize(slash);
  std::vector<std::wstring> arguments{
      path,
      target,
      std::to_wstring(static_cast<uint32_t>(request.operation)),
      std::to_wstring(request.flags),
      std::to_wstring(static_cast<uint32_t>(mode)),
      std::to_wstring(mask),
      std::to_wstring(drives),
      data,
      runtime};
  HANDLE raw = nullptr;
  std::vector<std::wstring> values;
  const DWORD status = call(binder::desktop_filesystem_wire::kPcRooted,
                            arguments, 0, &raw, &values);
  opened->reset(raw);
  if (status)
    return status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND
               ? ENOENT
           : status == ERROR_ALREADY_EXISTS || status == ERROR_FILE_EXISTS
               ? EEXIST
           : status == ERROR_NOT_SAME_DEVICE  ? EXDEV
           : status == ERROR_DIRECTORY        ? ENOTDIR
           : status == ERROR_DIR_NOT_EMPTY    ? ENOTEMPTY
           : status == ERROR_CANT_ACCESS_FILE ? ELOOP
                                              : EACCES;
  if (created)
    *created = !values.empty() && values[0] == L"1";
  return 0;
}
} // namespace gesher::pc_storage_broker
