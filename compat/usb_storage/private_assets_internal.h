// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <array>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
namespace gesher::usb_storage::private_assets {
struct Entry { std::wstring relative; HANDLE file = nullptr; bool directory = false; };
struct Snapshot { std::wstring path; std::vector<Entry> entries; std::shared_ptr<void> owner; };
using Omit = std::function<bool(std::wstring_view)>;
DWORD Pin(const std::wstring& path, const Omit&, Snapshot*);
DWORD Hash(const Snapshot&, bool identity, std::array<BYTE,32>*);
DWORD Copy(const Snapshot&, const std::wstring& destination, PSID private_sid, const Omit&);
DWORD Directory(const std::wstring& path, PSID private_sid, PSID parent_server_sid, std::shared_ptr<void>* pin,
                const char** startup_stage = nullptr);
}
