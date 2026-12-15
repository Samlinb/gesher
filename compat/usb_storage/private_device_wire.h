// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "private_device_control.h"
#include "protected_runtime_wire.h"
namespace gesher::usb_storage::private_device_wire {
inline constexpr uint32_t kMagic = 0x31504447; // GDP1
inline constexpr uint32_t kVersion = 5;
// Explicit desktop presentation/diagnostic controls and a bounded portable
// unlock secret cross this wire. No arbitrary environment or security controls.
inline bool ValidDisplay(std::u16string_view display) {
  if (display.empty()) return true;
  if (display.size() > 24) return false;
  size_t at = 0;
  const auto number = [&](uint32_t maximum) {
    uint32_t value = 0;
    const size_t first = at;
    while (at < display.size() && display[at] >= u'0' && display[at] <= u'9') {
      value = value * 10 + (display[at++] - u'0');
      if (value > maximum) return false;
    }
    return at > first && value != 0;
  };
  if (!number(16384) || at == display.size() || (display[at] != u'x' && display[at] != u'X')) return false;
  ++at;
  if (!number(16384)) return false;
  if (at == display.size()) return true;
  return display[at++] == u'@' && number(4096) && at == display.size();
}
struct Request {
  uint32_t magic = kMagic, version = kVersion;
  PrivateDeviceOperation operation{};
  uint32_t count = 0, payload_bytes = 0, reserved = 0;
};
struct Reply {
  uint32_t magic = kMagic, version = kVersion;
  uint32_t status = 0, output_bytes = 0;
  PortableUnlockPrompt portable_prompt = PortableUnlockPrompt::kNone;
  uint32_t reserved = 0;
};
inline bool Valid(PrivateDeviceOperation op, size_t count) {
  switch (op) {
    case PrivateDeviceOperation::kEnsureDevice:
    case PrivateDeviceOperation::kStatus:
    case PrivateDeviceOperation::kList:
    case PrivateDeviceOperation::kShutdown: return count == 0;
    case PrivateDeviceOperation::kReserveUsbSession:
    case PrivateDeviceOperation::kLogsLocation: return count == 0;
    case PrivateDeviceOperation::kIsolationStatus:
    case PrivateDeviceOperation::kDeviceAdminStatus:
    case PrivateDeviceOperation::kExportLogs: return count == 1;
    case PrivateDeviceOperation::kPublicShell: return count <= 1;
    case PrivateDeviceOperation::kInstall: return count >= 1 && count <= 128;
    case PrivateDeviceOperation::kCommand: return count >= 1 && count <= 128;
    case PrivateDeviceOperation::kLaunch: return count >= 1 && count <= 32;
    case PrivateDeviceOperation::kUninstall:
    case PrivateDeviceOperation::kClearData: return count == 1;
    case PrivateDeviceOperation::kBackup: return count == 2;
  }
  return false;
}
inline bool Sensitive(PrivateDeviceOperation op) {
  return op == PrivateDeviceOperation::kUninstall || op == PrivateDeviceOperation::kClearData ||
      op == PrivateDeviceOperation::kBackup || op == PrivateDeviceOperation::kCommand ||
      op == PrivateDeviceOperation::kReserveUsbSession || op == PrivateDeviceOperation::kExportLogs;
}
}  // namespace gesher::usb_storage::private_device_wire
