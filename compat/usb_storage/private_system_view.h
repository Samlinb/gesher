// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <memory>
#include <string>
namespace gesher::usb_storage {
// Immutable per-realm system assets; only its CA certificate leaf is writable
// by the exact trusted SystemServer. Pins live until all realm jobs have exited.
DWORD PreparePrivateSystemView(const std::wstring& runtime, const std::wstring& realm,
    PSID private_sid, PSID server_sid, PSID runtime_capability,
    std::wstring* view, std::shared_ptr<void>* lifetime, const char** startup_stage = nullptr);
// Lets an approved unisolated app, which runs as the desktop account and holds
// no runtime capability, read the same published assets. Read only: writers
// stay exactly those Verify admits.
DWORD GrantPrivateSystemViewReader(const std::wstring& view, PSID reader);
}
