// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "private_device_control.h"
namespace gesher::usb_storage {
// Authority-authenticated desktop identity; never starts or changes the realm.
// Export also records a bounded, read-only owner/DACL and attributes snapshot
// of the top-level protected root so rejected grants can be diagnosed offline.
DWORD PrivateDeviceDiagnostics(const PrivateDeviceRequest& request,
    const std::wstring& broker_directory, const std::wstring& desktop_sid,
    HANDLE desktop_token, std::string* report);
}
