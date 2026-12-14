// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "private_device_control.h"
namespace gesher::usb_storage {
// Authority-authenticated desktop identity; never starts or changes the realm.
DWORD PrivateDeviceDiagnostics(const PrivateDeviceRequest& request,
    const std::wstring& broker_directory, const std::wstring& desktop_sid,
    HANDLE desktop_token, std::string* report);
}
