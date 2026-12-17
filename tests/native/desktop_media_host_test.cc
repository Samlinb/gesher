// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Executes the production helper without a device. Distinct-service identity,
// successful capture and Windows hardware consent require installed QA.
#include "../../compat/binder/desktop_media_wire.h"
#include "../../compat/binder/launch_channel.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
namespace {
void Check(bool okay, const char* message) {
  if (!okay) { std::fprintf(stderr, "%s (%lu)\n", message, GetLastError()); std::exit(1); }
}
void Refuse(const std::wstring& executable, unsigned kind, unsigned info, unsigned response) {
  namespace launch = gesher::binder_launch;
  namespace media = gesher::binder::desktop_media_wire;
  using gesher::binder_peer::OwnedHandle;
  OwnedHandle data, guest, policy, helper_policy;
  Check(launch::PrivatePipe(&data, &guest) && launch::PrivatePipe(&policy, &helper_policy), "private pipe");
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  Check(SetNamedPipeHandleState(policy.get(), &mode, nullptr, nullptr), "policy nonblocking");
  OwnedHandle null(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, 0, nullptr));
  Check(null.get() != INVALID_HANDLE_VALUE, "null");
  HANDLE inherited[] = {data.get(), helper_policy.get(), null.get()};
  for (HANDLE handle : inherited) Check(SetHandleInformation(handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT), "inherit");
  SIZE_T bytes = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
  std::vector<BYTE> storage(bytes);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
  Check(InitializeProcThreadAttributeList(attributes, 1, 0, &bytes), "attributes");
  Check(UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
      inherited, sizeof(inherited), nullptr, nullptr), "handle list");
  STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = inherited[0]; startup.StartupInfo.hStdOutput = inherited[1];
  startup.StartupInfo.hStdError = inherited[2]; startup.lpAttributeList = attributes;
  // An NFC session names the requesting process (owner); everything else names none.
  const DWORD owner = kind == 8 && info == 0 ? GetCurrentProcessId() : 0;
  std::wstring command = L"\"" + executable + L"\" " + std::to_wstring(kind) + L" " +
      std::to_wstring(info) + L" " + std::to_wstring(owner) + L" \"\"";
  PROCESS_INFORMATION child{};
  const BOOL started = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
      CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &child);
  DeleteProcThreadAttributeList(attributes);
  Check(started, "start actual media helper");
  OwnedHandle process(child.hProcess), thread(child.hThread);
  data.reset(); helper_policy.reset(); null.reset();
  media::Policy query{};
  Check(launch::Transfer(policy.get(), &query, sizeof(query), false, GetTickCount64() + 5000), "initial policy");
  Check(query.magic == media::kMagic && query.check == media::Check::kLive, "hardware preceded by policy");
  if (response == 3) policy.reset();
  else Check(launch::Transfer(policy.get(), &response, sizeof(response), true, GetTickCount64() + 1000), "deny policy");
  const DWORD waited = WaitForSingleObject(process.get(), 5000);
  if (waited != WAIT_OBJECT_0) TerminateProcess(process.get(), ERROR_TIMEOUT);
  Check(waited == WAIT_OBJECT_0, "denied helper exits promptly");
  DWORD code = 0; Check(GetExitCodeProcess(process.get(), &code) && code == ERROR_ACCESS_DENIED, "fail closed status");
  DWORD available = 0;
  const BOOL connected = PeekNamedPipe(guest.get(), nullptr, 0, nullptr, &available, nullptr);
  Check((connected && available == 0) || (!connected && GetLastError() == ERROR_BROKEN_PIPE), "no unauthorized media output");
}
}
int wmain(int argc, wchar_t** argv) {
  if (argc != 2) return ERROR_INVALID_PARAMETER;
  for (unsigned kind : {1u, 2u, 3u})
    for (unsigned answer : {0u, 2u, 3u}) Refuse(argv[1], kind, 1, answer);
  // NFC: the app session (info 0) and the system server's reader count (info 1).
  for (unsigned info : {0u, 1u})
    for (unsigned answer : {0u, 2u, 3u}) Refuse(argv[1], 8, info, answer);
  std::puts("production media helper refused denied, malformed and disconnected policy for camera/capture/render/nfc");
  return 0;
}
