// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <new>
#include <string>
#include <vector>

namespace gesher::usb_storage {
// Known-folder templates expand these machine variables in the destination
// process. Copy the actual SCM/SYSTEM environment, never a desktop caller's
// profile or a guessed drive. The consumer still opens and validates the real
// common directory; these strings grant no filesystem access.
inline DWORD AppendWindowsMachineEnvironment(std::vector<std::wstring>* environment) try {
  if (!environment) return ERROR_INVALID_PARAMETER;
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return GetLastError();
  struct MachineTokenUserBuffer { TOKEN_USER value; BYTE sid[SECURITY_MAX_SID_SIZE]; } user{};
  DWORD bytes = 0;
  const BOOL queried = GetTokenInformation(token, TokenUser, &user, sizeof(user), &bytes);
  const DWORD status = queried ? ERROR_SUCCESS : GetLastError();
  CloseHandle(token);
  if (status != ERROR_SUCCESS) return status;
  if (!IsValidSid(user.value.User.Sid) || !IsWellKnownSid(user.value.User.Sid, WinLocalSystemSid))
    return ERROR_ACCESS_DENIED;
  std::vector<std::wstring> additions;
  for (const wchar_t* name : {L"ProgramData", L"ALLUSERSPROFILE", L"SystemDrive"}) {
    const size_t name_size = std::char_traits<wchar_t>::length(name);
    for (const auto& entry : *environment) {
      if (entry.size() > name_size && entry[name_size] == L'=' &&
          CompareStringOrdinal(entry.data(), static_cast<int>(name_size), name, -1, TRUE) == CSTR_EQUAL)
        return ERROR_INVALID_PARAMETER;
    }
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (!required) return ERROR_ENVVAR_NOT_FOUND;
    if (required > 32767) return ERROR_BUFFER_OVERFLOW;
    std::vector<wchar_t> value(required);
    const DWORD copied = GetEnvironmentVariableW(name, value.data(), required);
    if (!copied) return ERROR_ENVVAR_NOT_FOUND;
    if (copied >= required) return ERROR_MORE_DATA;
    additions.push_back(std::wstring(name) + L"=" + std::wstring(value.data(), copied));
  }
  environment->insert(environment->end(), additions.begin(), additions.end());
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}  // namespace gesher::usb_storage
