// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace gesher::net::desktop_resources {
enum class Result { kAbsent, kReady, kInvalid };
inline bool Read(const std::wstring& path, size_t limit, std::string* output) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
      nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION info{}; LARGE_INTEGER size{};
  bool okay = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
      !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
      info.nNumberOfLinks == 1 && GetFileSizeEx(file, &size) && size.QuadPart >= 0 &&
      static_cast<ULONGLONG>(size.QuadPart) <= limit;
  if (okay) {
    output->assign(static_cast<size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    okay = ReadFile(file, output->data(), static_cast<DWORD>(output->size()), &read, nullptr) && read == output->size();
  }
  CloseHandle(file); return okay;
}
inline bool Generation(std::string_view state) {
  if (state.substr(0, sizeof("ready=true\n") - 1) != "ready=true\n") return false;
  constexpr std::string_view prefix = "generation=";
  const auto at = state.find(prefix);
  if (at == std::string_view::npos) return false;
  auto number = state.substr(at + prefix.size());
  const auto end = number.find('\n');
  if (end == std::string_view::npos || end == 0 || end > 20) return false;
  for (char c : number.substr(0, end)) if (c < '0' || c > '9') return false;
  return end + 1 == number.size();
}
// A sealed service-owned publication is a generation, not independently trusted
// files. Never combine a new user root set with an older disallowed list.
inline Result Snapshot(std::initializer_list<const wchar_t*> names,
                       std::map<std::wstring, std::string>* output) {
  constexpr const wchar_t* variable = L"GESHER_DESKTOP_RESOURCES";
  SetLastError(ERROR_SUCCESS);
  const DWORD capacity = GetEnvironmentVariableW(variable, nullptr, 0);
  if (!capacity) {
    const DWORD error = GetLastError();
    return error == ERROR_SUCCESS || error == ERROR_ENVVAR_NOT_FOUND ? Result::kAbsent : Result::kInvalid;
  }
  if (capacity > 32768) return Result::kInvalid;
  std::wstring root(capacity, L'\0');
  const DWORD length = GetEnvironmentVariableW(variable, root.data(), capacity);
  // A concurrently changed or unrepresentable publication root is invalid;
  // it must never enable fallback to the private account's desktop settings.
  if (!length || length >= capacity) return Result::kInvalid;
  root.resize(length);
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    std::string before, after;
    std::map<std::wstring, std::string> files;
    size_t bytes = 0;
    bool okay = Read(root + L"\\state.properties", 1024, &before) && Generation(before);
    for (const auto* name : names) {
      if (!okay) break;
      auto& file = files[name];
      okay = Read(root + L"\\" + name, 16 * 1024 * 1024, &file);
      bytes += file.size(); okay = okay && bytes <= 32 * 1024 * 1024;
    }
    if (okay && Read(root + L"\\state.properties", 1024, &after) && before == after) {
      *output = std::move(files); return Result::kReady;
    }
    Sleep(10);
  }
  return Result::kInvalid;
}
inline bool Properties(std::string_view bytes, std::map<std::string, std::wstring>* output) {
  std::map<std::string, std::wstring> values;
  for (size_t at = 0; at < bytes.size();) {
    const size_t end = bytes.find('\n', at);
    if (end == std::string_view::npos) return false;
    auto line = bytes.substr(at, end - at); at = end + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty() || line[0] == '#') continue;
    const auto equal = line.find('=');
    if (equal == std::string_view::npos || equal == 0) return false;
    std::string key(line.substr(0, equal)); std::wstring value;
    for (size_t i = equal + 1; i < line.size(); ++i) {
      const auto c = static_cast<unsigned char>(line[i]);
      if (c < 32 || c >= 127) return false;
      if (c != '\\') { value.push_back(c); continue; }
      if (++i == line.size()) return false;
      if (line[i] != 'u') { value.push_back(line[i]); continue; }
      if (line.size() - i <= 4) return false;
      unsigned word = 0;
      for (unsigned n = 0; n < 4; ++n) {
        const char digit = line[++i];
        const int part = digit >= '0' && digit <= '9' ? digit - '0' : digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 :
            digit >= 'A' && digit <= 'F' ? digit - 'A' + 10 : -1;
        if (part < 0) return false;
        word = word * 16 + static_cast<unsigned>(part);
      }
      if (!word) return false;
      value.push_back(static_cast<wchar_t>(word));
    }
    if (!values.emplace(std::move(key), std::move(value)).second) return false;
  }
  *output = std::move(values); return true;
}
}
