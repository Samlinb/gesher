// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Actual subprocess/pipe/file test. PROCESS_DUP_HANDLE to the helper is an
// isolated fixture boundary; production redeems through the SYSTEM authority.
#include "../../compat/binder/desktop_filesystem_wire.h"
#include "../../compat/binder/desktop_media_wire.h"
#include "../../compat/binder/launch_channel.h"
#include "desktop_location_fixture.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
namespace fs = gesher::binder::desktop_filesystem_wire;
namespace launch = gesher::binder_launch;
using File = gesher::binder_peer::OwnedHandle;
void Need(bool okay, const char *message) {
  if (!okay) {
    std::fprintf(stderr, "FAIL %s win32=%lu\n", message, GetLastError());
    std::exit(1);
  }
}
int wmain(int argc, wchar_t **argv) {
  Need(argc == 2, "arguments");
  Need(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "test-com");
  location_fixture::Check(Need);
  CoUninitialize();
  File data, data_child, policy, policy_child;
  Need(launch::PrivatePipe(&data, &data_child) &&
           launch::PrivatePipe(&policy, &policy_child),
       "actual-pipes");
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  Need(SetNamedPipeHandleState(data.get(), &mode, nullptr, nullptr) &&
           SetNamedPipeHandleState(policy.get(), &mode, nullptr, nullptr),
       "pipe-mode");
  HANDLE inherited[3]{};
  Need(DuplicateHandle(GetCurrentProcess(), data_child.get(),
                       GetCurrentProcess(), &inherited[0], 0, TRUE,
                       DUPLICATE_SAME_ACCESS) &&
           DuplicateHandle(GetCurrentProcess(), policy_child.get(),
                           GetCurrentProcess(), &inherited[1], 0, TRUE,
                           DUPLICATE_SAME_ACCESS),
       "child-pipes");
  inherited[2] =
      CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                  nullptr, OPEN_EXISTING, 0, nullptr);
  Need(inherited[2] != INVALID_HANDLE_VALUE &&
           SetHandleInformation(inherited[2], HANDLE_FLAG_INHERIT,
                                HANDLE_FLAG_INHERIT),
       "child-nul");
  SIZE_T bytes = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
  std::vector<BYTE> attributes(bytes);
  auto *list =
      reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
  Need(InitializeProcThreadAttributeList(list, 1, 0, &bytes) &&
           UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                     inherited, sizeof(inherited), nullptr,
                                     nullptr),
       "handle-list");
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.lpAttributeList = list;
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = inherited[0];
  startup.StartupInfo.hStdOutput = inherited[1];
  startup.StartupInfo.hStdError = inherited[2];
  std::wstring command = L"\"" + std::wstring(argv[1]) + L"\"";
  PROCESS_INFORMATION created{};
  Need(CreateProcessW(argv[1], command.data(), nullptr, nullptr, TRUE,
                      EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                      &startup.StartupInfo, &created),
       "actual-helper");
  DeleteProcThreadAttributeList(list);
  for (HANDLE handle : inherited)
    CloseHandle(handle);
  CloseHandle(created.hThread);
  File helper(created.hProcess);
  // This fixture starts the production helper under the calling desktop
  // account. Installed WTS-token selection remains an integration check.
  auto logon = [](HANDLE process) {
    HANDLE raw = nullptr;
    Need(OpenProcessToken(process, TOKEN_QUERY, &raw), "helper-token");
    File token(raw);
    TOKEN_STATISTICS info{};
    DWORD size = 0;
    Need(GetTokenInformation(raw, TokenStatistics, &info, sizeof(info), &size), "logon");
    return info.AuthenticationId;
  };
  const auto desktop = logon(GetCurrentProcess()), child = logon(helper.get());
  Need(desktop.LowPart == child.LowPart && desktop.HighPart == child.HighPart,
       "desktop-location-logon");
  data_child.reset();
  policy_child.reset();
  std::atomic<bool> complete{false};
  std::thread callbacks([&] {
    while (!complete.load()) {
      DWORD available = 0;
      if (!PeekNamedPipe(policy.get(), nullptr, 0, nullptr, &available,
                         nullptr))
        break;
      if (available < sizeof(gesher::binder::desktop_media_wire::Policy)) {
        Sleep(2);
        continue;
      }
      gesher::binder::desktop_media_wire::Policy check{};
      auto deadline = GetTickCount64() + 2000;
      uint32_t live = 1;
      if (!launch::Transfer(policy.get(), &check, sizeof(check), false,
                            deadline) ||
          check.check != gesher::binder::desktop_media_wire::Check::kLive ||
          !launch::Transfer(policy.get(), &live, sizeof(live), true, deadline))
        break;
    }
  });
  const auto query = [&](uint32_t operation,
                         const std::vector<std::wstring> &args, uint32_t flags,
                         HANDLE *file, std::vector<std::wstring> *values) {
    const auto transfer = [&](void *value, DWORD size, bool write) {
      return launch::Transfer(data.get(), value, size, write,
                              GetTickCount64() + 10000);
    };
    fs::Request request;
    request.operation = operation;
    request.flags = flags;
    request.count = static_cast<uint32_t>(args.size());
    Need(transfer(&request, sizeof(request), true), "request");
    for (const auto &arg : args) {
      uint32_t count = static_cast<uint32_t>(arg.size());
      Need(transfer(&count, sizeof(count), true) &&
               transfer(const_cast<wchar_t *>(arg.data()),
                        count * sizeof(wchar_t), true),
           "argument");
    }
    fs::Reply reply;
    Need(transfer(&reply, sizeof(reply), false) && reply.magic == fs::kMagic &&
             reply.count < 65537,
         "reply");
    values->clear();
    for (uint32_t i = 0; i < reply.count; ++i) {
      uint32_t count = 0;
      Need(transfer(&count, sizeof(count), false) && count < 32769,
           "string-size");
      std::wstring text(count, L'\0');
      Need(transfer(text.data(), count * sizeof(wchar_t), false), "string");
      values->push_back(std::move(text));
    }
    if (reply.file) {
      Need(file &&
               DuplicateHandle(
                   helper.get(),
                   reinterpret_cast<HANDLE>(static_cast<uintptr_t>(reply.file)),
                   GetCurrentProcess(), file, 0, FALSE, DUPLICATE_SAME_ACCESS),
           "fixture-only-file-redemption");
    }
    fs::Ack ack;
    Need(transfer(&ack, sizeof(ack), true), "ack");
    SetLastError(reply.status);
    return reply.status;
  };
  wchar_t base[32768]{};
  Need(GetTempPathW(32768, base) > 0, "temporary-directory");
  const std::wstring root = std::wstring(base) + L"gesher-fs-fixture-" +
                            std::to_wstring(GetCurrentProcessId());
  Need(CreateDirectoryW(root.c_str(), nullptr), "fixture-directory");
  std::vector<std::wstring> result;
  // The actual desktop account may allow, deny or lack location. This
  // status operation must never request coordinates or prompt for access.
  Need(query(fs::kLocationStatus, {}, 0, nullptr, &result) == 0 &&
           ((result.size() == 1 && _wtoi(result[0].c_str()) < 0) ||
            (result.size() == 2 && result[0] == L"0" && (result[1] == L"3" || result[1] == L"4"))),
       "desktop-location-status");
  Need(query(fs::kLocationStatus, {L"extra"}, 0, nullptr, &result) == ERROR_INVALID_PARAMETER &&
       query(fs::kLocationFix, {L"1", L"30001"}, 0, nullptr, &result) == ERROR_INVALID_PARAMETER &&
       query(fs::kLocationFix, {L"-1", L"10"}, 0, nullptr, &result) == ERROR_INVALID_PARAMETER &&
       query(fs::kLocationFix, {L"1", L"1"}, 2, nullptr, &result) == ERROR_INVALID_PARAMETER,
       "reject-malformed-location");
  Need(query(fs::kOpenUrl, {L"ms-settings:privacy-location?extra"}, 0, nullptr, &result) == ERROR_INVALID_PARAMETER &&
       query(fs::kOpenUrl, {L"ms-settings:other"}, 0, nullptr, &result) == ERROR_INVALID_PARAMETER,
       "reject-arbitrary-settings");
  const auto a = root + L"\\original.bin", b = root + L"\\renamed.bin",
             dir = root + L"\\folder";
  Need(query(fs::kCreate, {a}, 0, nullptr, &result) == 0, "create-original");
  HANDLE raw = nullptr;
  Need(query(fs::kOpen, {a}, 0x20000000u, &raw, &result) == 0 && raw,
       "open-original");
  File opened(raw);
  DWORD written = 0;
  Need(WriteFile(raw, "real", 4, &written, nullptr) && written == 4,
       "write-actual-original-handle");
  opened.reset();
  raw = nullptr;
  Need(query(fs::kOpen, {a}, 0x22000000u, &raw, &result) == 0 && raw,
       "append-open");
  opened.reset(raw);
  Need(WriteFile(raw, "!", 1, &written, nullptr) && written == 1,
       "append-actual-original-handle");
  opened.reset();
  Need(query(fs::kStat, {a}, 0, nullptr, &result) == 0 && result.size() == 8 &&
           result[1] == L"file" && result[2] == L"5",
       "stat-original");
  for (unsigned i = 0; i < 100; ++i)
    Need(query(fs::kStat, {a}, 0, nullptr, &result) == 0,
         "persistent-metadata-session");
  Need(query(fs::kSame, {a, a}, 0, nullptr, &result) == 0 &&
           result.size() == 1 && result[0] == L"1",
       "actual-file-identity");
  Need(query(fs::kCreate, {a}, 0, nullptr, &result) != 0, "exclusive-create");
  Need(query(fs::kOpen, {a}, 0x18000000u, &raw, &result) != 0,
       "no-open-create");
  Need(query(fs::kMove, {a, b}, 0, nullptr, &result) == 0, "move");
  Need(query(fs::kCreate, {dir}, 1, nullptr, &result) == 0, "create-directory");
  const auto redirected = root + L"\\redirected";
  Need(CreateSymbolicLinkW(redirected.c_str(), dir.c_str(), 3),
       "actual-directory-symlink-negative-control");
  const auto escaped = redirected + L"\\must-not-create.bin";
  Need(query(fs::kCreate, {escaped}, 0, nullptr, &result) == ERROR_CANT_ACCESS_FILE,
       "reject-redirected-ancestor-before-create");
  Need(GetFileAttributesW((dir + L"\\must-not-create.bin").c_str()) == INVALID_FILE_ATTRIBUTES &&
       GetLastError() == ERROR_FILE_NOT_FOUND, "redirected-create-did-not-happen");
  Need(RemoveDirectoryW(redirected.c_str()), "remove-owned-directory-link");
  Need(query(fs::kList, {root}, 0, nullptr, &result) == 0 && result.size() == 2,
       "list-real-directory");
  Need(query(fs::kStat, {L"\\\\.\\NUL"}, 0, nullptr, &result) != 0,
       "reject-device-namespace");
  const auto alias = root + L"\\alias";
  if (CreateSymbolicLinkW(alias.c_str(), b.c_str(), 2)) {
    Need(query(fs::kOpen, {alias}, 0x10000000u, &raw, &result) != 0,
         "reject-reparse-open");
    Need(DeleteFileW(alias.c_str()), "remove-link");
  }
  Need(query(fs::kDelete, {b}, 0, nullptr, &result) == 0 &&
           query(fs::kDelete, {dir}, 0, nullptr, &result) == 0,
       "nonrecursive-delete");
  Need(query(fs::kStat, {b}, 0, nullptr, &result) != 0, "missing-after-delete");
  wchar_t user[32768]{};
  Need(GetEnvironmentVariableW(L"USERPROFILE", user, 32768) > 0,
       "actual-user-profile");
  const auto pc_directory = std::wstring(user) + L"\\GesherPCFixture" +
                            std::to_wstring(GetCurrentProcessId());
  Need(CreateDirectoryW(pc_directory.c_str(), nullptr), "PC-fixture-directory");
  const auto pc_file = pc_directory + L"\\actual.bin";
  const auto pc = [&](const std::wstring &path, const std::wstring &to,
                      uint32_t op, uint32_t bits, uint32_t storage_mode,
                      HANDLE *offered) {
    return query(fs::kPcRooted,
                 {path, to, std::to_wstring(op), std::to_wstring(bits),
                  std::to_wstring(storage_mode), L"0", L"0",
                  L"C:\\GesherPrivateFixture", L"C:\\GesherRuntimeFixture"},
                 0, offered, &result);
  };
  raw = nullptr;
  Need(pc(pc_file, L"", 1, 26, 3, &raw) == 0 && raw, "PC-real-create");
  opened.reset(raw);
  Need(WriteFile(raw, "PC", 2, &written, nullptr) && written == 2,
       "PC-real-write");
  opened.reset();
  raw = nullptr;
  Need(pc(pc_file, L"", 1, 0, 0, &raw) == ERROR_ACCESS_DENIED,
       "PC-scoped-deny");
  Need(pc(pc_file, L"", 1, 1, 2, &raw) == ERROR_ACCESS_DENIED,
       "PC-readonly-write-deny");
  Need(pc(pc_file, L"", 1, 0, 2, &raw) == 0 && raw, "PC-readonly-read");
  opened.reset(raw);
  opened.reset();
  raw = nullptr;
  const auto pc_alias = pc_directory + L"\\alias.bin";
  if (CreateSymbolicLinkW(pc_alias.c_str(), pc_file.c_str(), 2)) {
    Need(pc(pc_alias, L"", 1, 0, 2, &raw) == 0 && raw,
         "PC-allowed-real-symlink-target");
    opened.reset(raw);
    opened.reset();
    raw = nullptr;
    Need(DeleteFileW(pc_alias.c_str()), "PC-alias-cleanup");
  }
  Need(pc(pc_file, L"", 3, 0, 3, nullptr) == 0, "PC-real-remove");
  Need(pc(root, L"", 1, 3, 4, &raw) == ERROR_ACCESS_DENIED, "PC-block-AppData");
  Need(RemoveDirectoryW(pc_directory.c_str()), "PC-fixture-cleanup");
  data.reset();
  complete.store(true);
  callbacks.join();
  policy.reset();
  Need(WaitForSingleObject(helper.get(), 5000) == WAIT_OBJECT_0,
       "EOF-releases-helper");
  DWORD exit = 1;
  Need(GetExitCodeProcess(helper.get(), &exit) && exit == 0, "helper-result");
  Need(RemoveDirectoryW(root.c_str()), "fixture-cleanup");
  std::puts("PASS: actual persistent filesystem helper, original file "
            "handles/write/append, metadata/list/create/move/delete/identity, "
            "namespace/reparse denial and EOF release; SYSTEM redemption "
            "remains separate qualification");
}
