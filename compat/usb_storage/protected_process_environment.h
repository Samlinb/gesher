// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace gesher::usb_storage {
// A realm's initial display also reaches SystemServer. Its independently
// authorized per-process display replaces that one presentation entry, rather
// than creating a duplicate Windows environment name. All identity, filesystem
// and other trusted entries remain intact; the launch validator still rejects
// arbitrary duplicate names.
inline std::wstring PrivateProcessEnvironmentBase(const std::wstring& base,
    const std::vector<std::wstring>& additions) {
  constexpr std::wstring_view display = L"GESHER_DISPLAY=";
  std::wstring result = base;
  if (std::none_of(additions.begin(), additions.end(),
      [&](const auto& value) { return value.starts_with(display); })) return result;
  for (size_t at = 0; at < result.size();) {
    const auto end = result.find(L'\0', at);
    if (end == result.npos) break;
    if (std::wstring_view(result).substr(at, end - at).starts_with(display))
      result.erase(at, end - at + 1);
    else at = end + 1;
  }
  return result;
}
}  // namespace gesher::usb_storage
