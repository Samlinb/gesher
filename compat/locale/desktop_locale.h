// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../net/desktop_resources_snapshot.h"
namespace gesher::locale {
// Values are queried by a closed process running as the real WTS user, then
// sealed by SYSTEM. Do not read the private service account's locale on failure.
inline net::desktop_resources::Result DesktopValue(const std::string& key, std::wstring* result) {
  namespace resources = net::desktop_resources;
  std::map<std::wstring, std::string> files;
  const auto status = resources::Snapshot({L"locale.properties"}, &files);
  if (status != resources::Result::kReady) return status;
  std::map<std::string, std::wstring> values;
  if (!resources::Properties(files[L"locale.properties"], &values)) return resources::Result::kInvalid;
  const auto found = values.find(key);
  if (found == values.end()) return resources::Result::kInvalid;
  *result = found->second;
  return resources::Result::kReady;
}
}
