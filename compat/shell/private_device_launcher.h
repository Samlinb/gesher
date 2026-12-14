// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <optional>
#include <string>
namespace gesher::shell {
// nullopt is a public desktop-only operation, such as APK metadata rendering.
std::optional<int> RoutePrivateDevice(int argc, wchar_t** argv);
int CompletePrivateApkInfo(const std::wstring& report);
}
