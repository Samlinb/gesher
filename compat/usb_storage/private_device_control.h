// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace gesher::usb_storage {
enum class PrivateDeviceOperation : uint32_t {
  kEnsureDevice = 1, kStatus, kList, kInstall, kLaunch, kUninstall,
  kClearData, kBackup, kShutdown, kCommand, kPublicShell, kReserveUsbSession, kLogsLocation, kExportLogs, kIsolationStatus,
  kDeviceAdminStatus,
};
struct PrivateDevicePresentation {
  std::u16string display;
  bool surface_trace = false, window_debug = false;
};
// Shared only across the authority's synchronous startup handoff. Clearing the
// secret erases every alias; it is never an argument or environment variable.
struct PortableUnlockSecret final {
  std::u16string value;
  PortableUnlockSecret() = default;
  PortableUnlockSecret(const PortableUnlockSecret&) = delete;
  PortableUnlockSecret& operator=(const PortableUnlockSecret&) = delete;
  void Clear() { if (!value.empty()) SecureZeroMemory(value.data(), value.size() * sizeof(char16_t)); value.clear(); }
  ~PortableUnlockSecret() { Clear(); }
};
struct PrivateDeviceRequest {
  PrivateDeviceOperation operation{};
  std::u16string profile;
  char16_t legacy_documents_drive = 0;
  PrivateDevicePresentation presentation;
  std::shared_ptr<PortableUnlockSecret> portable_unlock;
  std::vector<std::u16string> arguments;
};
enum class PortableUnlockPrompt : uint32_t { kNone, kSetup, kUnlock };
struct PrivateDeviceReply {
  uint32_t status = ERROR_SUCCESS;
  std::string output;
  PortableUnlockPrompt portable_prompt = PortableUnlockPrompt::kNone;
};
inline constexpr wchar_t kPrivateDevicePipe[] = LR"(\\.\pipe\Gesher.PrivateDevice.v1)";
inline constexpr size_t kPrivateDeviceMaximumBytes = 64 * 1024;
inline constexpr size_t kPrivateDeviceMaximumOutputBytes = 4 * 1024 * 1024;

// The client authenticates the actual SCM-owned server PID, never a pipe name
// alone. It never starts an unprotected fallback on failure.
DWORD CallPrivateDevice(const PrivateDeviceRequest& request, PrivateDeviceReply* reply);
// Installed LocalSystem authority only. Every connection is bound to the
// kernel's Windows user/session; sensitive operations require actual elevation.
DWORD RunPrivateDeviceAuthority(const std::wstring& directory,
                               const std::wstring& executable, HANDLE stop);
DWORD CheckPrivateDesktopPortableCommit(const std::wstring& directory,
    const std::wstring& desktop_sid, std::wstring_view profile);

class PrivateDesktopRealm {
 public:
  virtual ~PrivateDesktopRealm() = default;
  virtual DWORD Execute(const PrivateDeviceRequest& request, HANDLE caller_token, HANDLE caller_process,
                        PrivateDeviceReply* reply) = 0;
  virtual bool alive() const = 0;
  virtual DWORD Stop() = 0;
  virtual bool recoverable_stop_error(DWORD) const { return false; }
};
// Creates the complete data-bearing Binder/SystemServer realm under the private
// service identity. caller_token is retained by the caller until creation ends.
DWORD CreatePrivateDesktopRealm(const std::wstring& directory,
    const std::wstring& executable, DWORD session, HANDLE caller_token, HANDLE service_stop,
    std::wstring_view profile, bool elevated_consent, wchar_t desktop_launcher_drive,
    wchar_t legacy_documents_drive, const PrivateDevicePresentation& presentation, HANDLE caller_process,
    const std::shared_ptr<PortableUnlockSecret>& unlock, PortableUnlockPrompt* prompt,
    std::unique_ptr<PrivateDesktopRealm>* result);
}  // namespace gesher::usb_storage
