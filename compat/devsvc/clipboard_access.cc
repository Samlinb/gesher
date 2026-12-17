// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include "devsvc_win32.h"
#include "device_admin_role.h"

#include <windows.h>
#include <shellapi.h>
#include <wtsapi32.h>

namespace gesher::devsvc {

bool DeviceAdminServer() {
  // Captured when WindowsHost natives register, before app bytecode executes.
  // Never derive this authority from a mutable environment variable or Binder UID.
  static const bool system_server = [] {
    int count = 0;
    LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &count);
    if (args == nullptr) return false;
    const bool allowed = GesherDeviceAdminServerMain(count, args);
    LocalFree(args);
    return allowed;
  }();
  return system_server;
}

bool ForegroundProcess(uint32_t* pid, uint64_t* created, const char** stage, unsigned long* error) {
  *pid = 0;
  *created = 0;
  const auto fail = [&](const char* step, DWORD code) {
    if (stage != nullptr) *stage = step;
    if (error != nullptr) *error = code;
    return false;
  };
  HWND window = GetForegroundWindow();
  if (window == nullptr) return fail("no-foreground-window", GetLastError());
  DWORD owner = 0;
  DWORD thread = GetWindowThreadProcessId(window, &owner);
  if (thread == 0 || owner == 0) return fail("window-owner", GetLastError());
  // An AppContainer caller (the protected system server) may not open another
  // container's process: this step then fails with ERROR_ACCESS_DENIED.
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, owner);
  if (process == nullptr) return fail("open-owner-process", GetLastError());
  FILETIME start{}, exit{}, kernel{}, user{};
  DWORD current_owner = 0;
  // A PID alone is insufficient: an exited application's PID can be reused by
  // an unrelated foreground process. Hold its process object while sampling,
  // and reject activation/owner changes during the query.
  bool valid = GetProcessTimes(process, &start, &exit, &kernel, &user)
      && WaitForSingleObject(process, 0) == WAIT_TIMEOUT
      && GetWindowThreadProcessId(window, &current_owner) == thread
      && current_owner == owner && GetForegroundWindow() == window;
  const DWORD sample_error = GetLastError();
  CloseHandle(process);
  uint64_t creation = (static_cast<uint64_t>(start.dwHighDateTime) << 32) | start.dwLowDateTime;
  if (!valid) return fail("sample-changed", sample_error);
  if (creation == 0) return fail("creation-time", ERROR_INVALID_DATA);
  *pid = owner;
  *created = creation;
  return true;
}

int SessionLockState() {
  DWORD session = 0;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return -1;
  LPWSTR data = nullptr;
  DWORD size = 0;
  BOOL queried = WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
      WTSSessionInfoEx, &data, &size);
  int result = -1;
  if (queried && data != nullptr && size >= sizeof(WTSINFOEXW)) {
    const auto* info = reinterpret_cast<const WTSINFOEXW*>(data);
    if (info->Level == 1 && info->Data.WTSInfoExLevel1.SessionId == session) {
      LONG flags = info->Data.WTSInfoExLevel1.SessionFlags;
      if (flags == WTS_SESSIONSTATE_LOCK) result = 1;
      if (flags == WTS_SESSIONSTATE_UNLOCK) result = 0;
    }
  }
  if (data != nullptr) WTSFreeMemory(data);
  return result;
}

bool LockWorkstation() {
  if (!DeviceAdminServer()) return false;
  if (SessionLockState() == 1) return true;
  if (!::LockWorkStation()) return false;
  // LockWorkStation's nonzero return only acknowledges an asynchronous request.
  // Do not turn a rejected/blocked request into an Android lock success.
  const ULONGLONG deadline = GetTickCount64() + 3000;
  do {
    if (SessionLockState() == 1) return true;
    Sleep(20);
  } while (GetTickCount64() < deadline);
  return false;
}

}  // namespace gesher::devsvc
