// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <string>
namespace gesher::usb_storage {
DWORD ResolveDesktopProxy(HANDLE desktop_token, HANDLE requester, HANDLE stop,
    HANDLE service_stop, const std::wstring& url, std::wstring* result);
}
