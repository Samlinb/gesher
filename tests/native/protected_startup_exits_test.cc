// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// The protected startup record keeps the exit code of a process whose end
// stopped the startup. Without it, a system server that dies before writing
// its first log line leaves only "win32=1067" (ERROR_PROCESS_ABORTED).

#include "../../compat/usb_storage/protected_startup_exits.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

using gesher::usb_storage::ExitCodeIfEnded;
using gesher::usb_storage::StartupExitFields;
using gesher::usb_storage::StartupExits;

constexpr DWORD kDllNotFound = 0xC0000135;  // STATUS_DLL_NOT_FOUND
int failures = 0;

void Expect(bool condition, const char* what) {
  if (!condition) {
    std::printf("FAIL: %s\n", what);
    ++failures;
  }
}

// Starts this program again with one argument; the child acts on it in main.
HANDLE StartSelf(const wchar_t* argument) {
  wchar_t path[MAX_PATH]{};
  if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return nullptr;
  std::wstring command = L"\"" + std::wstring(path) + L"\" " + argument;
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(path, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
    return nullptr;
  }
  CloseHandle(process.hThread);
  return process.hProcess;
}

void CheckFields() {
  Expect(StartupExitFields({}).empty(), "no ended process adds no field");
  Expect(StartupExitFields({1, std::nullopt}) == " broker_exit=0x00000001",
         "the broker's field keeps its format");
  Expect(StartupExitFields({std::nullopt, kDllNotFound}) == " system_server_exit=0xc0000135",
         "the system server's exit code is recorded");
  Expect(StartupExitFields({0xC0000005, 1}) == " broker_exit=0xc0000005 system_server_exit=0x00000001",
         "both codes, broker first");
}

void CheckEndedProcess() {
  const HANDLE ended = StartSelf(L"--exit-dll-not-found");
  Expect(ended != nullptr, "child started");
  if (!ended) return;
  WaitForSingleObject(ended, 10000);
  const auto code = ExitCodeIfEnded(ended);
  Expect(code.has_value() && *code == kDllNotFound, "an ended process reports its own exit code");
  CloseHandle(ended);
}

void CheckRunningProcess() {
  const HANDLE running = StartSelf(L"--wait");
  Expect(running != nullptr, "child started");
  if (!running) return;
  Expect(!ExitCodeIfEnded(running).has_value(), "a running process reports nothing (not STILL_ACTIVE)");
  TerminateProcess(running, 0);
  WaitForSingleObject(running, 10000);
  CloseHandle(running);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::strcmp(argv[1], "--exit-dll-not-found") == 0) ExitProcess(kDllNotFound);
  if (argc == 2 && std::strcmp(argv[1], "--wait") == 0) {
    Sleep(60000);
    return 0;
  }
  CheckFields();
  CheckEndedProcess();
  CheckRunningProcess();
  std::printf("protected startup exits: %d failures\n", failures);
  return failures ? 1 : 0;
}
