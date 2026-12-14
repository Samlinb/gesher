// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <string>
#include <vector>
namespace gesher::usb_storage {
struct CompilerAdmission {
  std::vector<std::wstring> read_only_files;
  std::vector<std::wstring> writable_directories;
};
// Pure argument/grant planning. The authority MUST no-follow pin every returned
// object and retain its handles/profile until the real compiler has terminated.
DWORD AdmitCompiler(const std::wstring& runtime, const std::wstring& data,
    const std::wstring& package, const std::wstring& base_apk,
    const std::wstring& tool, const std::vector<std::wstring>& arguments,
    CompilerAdmission* result, const std::wstring& system_view = {});
}
