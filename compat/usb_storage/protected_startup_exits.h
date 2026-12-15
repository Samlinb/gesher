// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <windows.h>

#include <cstdio>
#include <optional>
#include <string>

namespace gesher::usb_storage {

// The exit codes of the processes whose end stopped a protected startup. The
// startup status only says that a process ended (ERROR_PROCESS_ABORTED); its own
// code says how: an NTSTATUS such as STATUS_DLL_NOT_FOUND when the process could
// not start, or the status the guest passed to exit().
struct StartupExits {
  std::optional<DWORD> broker;
  std::optional<DWORD> system_server;
};

// The process's exit code once it has ended. Nothing while it still runs, or
// when Windows cannot report the code.
inline std::optional<DWORD> ExitCodeIfEnded(HANDLE process) {
  DWORD code = 0;
  if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0 || !GetExitCodeProcess(process, &code)) {
    return std::nullopt;
  }
  return code;
}

// The startup record's exit fields: " name=0x%08lx" for each known code, in a
// fixed order, so that records stay comparable across releases.
inline std::string StartupExitFields(const StartupExits& exits) {
  std::string fields;
  const auto append = [&fields](const char* name, std::optional<DWORD> code) {
    if (!code) return;
    char field[48]{};
    std::snprintf(field, sizeof(field), " %s=0x%08lx", name, static_cast<unsigned long>(*code));
    fields += field;
  };
  append("broker_exit", exits.broker);
  append("system_server_exit", exits.system_server);
  return fields;
}

}  // namespace gesher::usb_storage
