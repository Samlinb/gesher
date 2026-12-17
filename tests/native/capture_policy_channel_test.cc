// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// The private system server's capture-policy channel (compat/binder/
// capture_policy_channel.h, binder_wire.h's kOpenCapturePolicy) over real
// Windows pipes and processes: binderd creates the private pipe, keeps the end
// it writes to and offers the overlapped server end to one process; an offer
// that is not acknowledged is closed in that process. The AppContainer part
// impersonates a lowbox token derived from this process's own token (no
// profile, nothing persistent): an AppContainer may not create the named pipe
// itself, but uses an end it was handed. binderd's and the system server's
// own request handling (AOSP build) are not exercised here.
#include "../../compat/binder/launch_channel.h"
#include "../../compat/binder/capture_policy_channel.h"

#include <sddl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>

namespace {

namespace channel = gesher::capture_policy_channel;
namespace launch = gesher::binder_launch;
using gesher::binder_peer::OwnedHandle;

int g_checks = 0;
void Check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s (%lu)\n", what, GetLastError());
    std::exit(1);
  }
}

// The system server's side of one exchange (CapturePolicyServer::Exchange):
// overlapped I/O on the server end with an event.
bool Overlapped(HANDLE pipe, void* data, DWORD size, bool write) {
  OVERLAPPED io{};
  io.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!io.hEvent) return false;
  DWORD moved = 0;
  BOOL done = write ? WriteFile(pipe, data, size, &moved, &io) : ReadFile(pipe, data, size, &moved, &io);
  if (!done && GetLastError() == ERROR_IO_PENDING) {
    done = WaitForSingleObject(io.hEvent, 5000) == WAIT_OBJECT_0 &&
           GetOverlappedResult(pipe, &io, &moved, FALSE);
    if (!done) CancelIoEx(pipe, &io);
  }
  CloseHandle(io.hEvent);
  return done && moved == size;
}

// One policy question as binderd asks it (nonblocking Transfer on its end) and
// the system server answers it on the offered end.
bool RoundTrip(HANDLE broker_end, HANDLE server_end, uint32_t answer_value) {
  unsigned char request[136];
  std::memset(request, 0x5A, sizeof(request));
  const ULONGLONG deadline = GetTickCount64() + 5000;
  unsigned char received[136] = {};
  uint32_t answer = 0;
  return launch::Transfer(broker_end, request, sizeof(request), true, deadline) &&
         Overlapped(server_end, received, sizeof(received), false) &&
         std::memcmp(received, request, sizeof(request)) == 0 &&
         Overlapped(server_end, &answer_value, sizeof(answer_value), true) &&
         launch::Transfer(broker_end, &answer, sizeof(answer), false, deadline) && answer == answer_value;
}

bool Impersonate(HANDLE* impersonation) {
  using CreateLowBox = LONG(NTAPI*)(PHANDLE, HANDLE, ACCESS_MASK, void*, PSID, ULONG,
                                    PSID_AND_ATTRIBUTES, ULONG, HANDLE*);
  const auto create = reinterpret_cast<CreateLowBox>(
      reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateLowBoxToken")));
  PSID package = nullptr;
  HANDLE self = nullptr, lowbox = nullptr;
  bool ok = create != nullptr &&
            ConvertStringSidToSidW(L"S-1-15-2-1111111111-2222222222-3333333333-444444444-"
                                   L"555555555-666666666-777777777", &package) &&
            OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &self) &&
            create(&lowbox, self, TOKEN_ALL_ACCESS, nullptr, package, 0, nullptr, 0, nullptr) >= 0 &&
            DuplicateTokenEx(lowbox, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenImpersonation,
                             impersonation);
  if (package) LocalFree(package);
  if (self) CloseHandle(self);
  if (lowbox) CloseHandle(lowbox);
  return ok;
}

void Ends() {
  OwnedHandle server, kept;
  Check(launch::PrivatePipe(&server, &kept, true), "private pipe");
  Check(channel::IsServerEnd(server.get()) && !channel::IsBrokerEnd(server.get()), "server end");
  Check(channel::IsBrokerEnd(kept.get()) && !channel::IsServerEnd(kept.get()), "broker end");
  Check(!channel::IsServerEnd(nullptr) && !channel::IsServerEnd(INVALID_HANDLE_VALUE), "no handle");
  OwnedHandle message(CreateNamedPipeW(
      (L"\\\\.\\pipe\\gesher-capture-channel-test-" + std::to_wstring(GetCurrentProcessId())).c_str(),
      PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE, 1, 64, 64, 0, nullptr));
  Check(message.get() != INVALID_HANDLE_VALUE, "message pipe");
  Check(!channel::IsServerEnd(message.get()) && !channel::IsBrokerEnd(message.get()),
        "a message-mode pipe is neither end");
  HANDLE offered = nullptr;
  Check(channel::Offer(GetCurrentProcess(), kept.get(), &offered) == ERROR_INVALID_HANDLE && !offered,
        "only a server end is offered");
}

void OfferedToAnotherProcess(const wchar_t* self) {
  OwnedHandle server, kept;
  Check(launch::PrivatePipe(&server, &kept, true), "private pipe");
  std::wstring command = L"\"" + std::wstring(self) + L"\" child";
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION child{};
  Check(CreateProcessW(self, command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW,
                       nullptr, nullptr, &startup, &child), "child process");
  OwnedHandle process(child.hProcess), thread(child.hThread);
  HANDLE offered = nullptr;
  Check(channel::Offer(process.get(), server.get(), &offered) == ERROR_SUCCESS && offered, "offered to the child");
  HANDLE peek = nullptr;
  Check(DuplicateHandle(process.get(), offered, GetCurrentProcess(), &peek, 0, FALSE, DUPLICATE_SAME_ACCESS) &&
            channel::IsServerEnd(peek), "the child holds the server end");
  CloseHandle(peek);
  channel::Reclaim(process.get(), offered);
  peek = nullptr;
  Check(!DuplicateHandle(process.get(), offered, GetCurrentProcess(), &peek, 0, FALSE, DUPLICATE_SAME_ACCESS),
        "an unacknowledged offer is closed in the child");
  TerminateProcess(process.get(), 0);
}

void Exchange() {
  OwnedHandle server, kept;
  Check(launch::PrivatePipe(&server, &kept, true), "private pipe");
  HANDLE offered = nullptr;
  Check(channel::Offer(GetCurrentProcess(), server.get(), &offered) == ERROR_SUCCESS, "offered");
  OwnedHandle served(offered);
  server.reset();  // as binderd does: the offered copy is the only server end
  Check(RoundTrip(kept.get(), served.get(), 1), "a policy question and its answer");
  Check(RoundTrip(kept.get(), served.get(), 0), "a refusal");
  served.reset();
  uint32_t probe = 0;
  Check(!launch::Transfer(kept.get(), &probe, sizeof(probe), true, GetTickCount64() + 1000) ||
            !PeekNamedPipe(kept.get(), nullptr, 0, nullptr, nullptr, nullptr),
        "the broker sees the system server's end go away");
}

void AppContainer() {
  HANDLE impersonation = nullptr;
  if (!Impersonate(&impersonation)) {
    std::puts("capture_policy_channel_test: lowbox tokens unavailable here; AppContainer part skipped");
    return;
  }
  OwnedHandle token(impersonation);
  OwnedHandle server, kept;
  Check(launch::PrivatePipe(&server, &kept, true), "private pipe (broker identity)");
  HANDLE offered = nullptr;
  Check(channel::Offer(GetCurrentProcess(), server.get(), &offered) == ERROR_SUCCESS, "offered");
  OwnedHandle served(offered);
  server.reset();
  Check(SetThreadToken(nullptr, token.get()), "impersonate the lowbox token");
  OwnedHandle denied_server, denied_kept;
  launch::PrivatePipeFailure failure;
  const bool created = launch::PrivatePipe(&denied_server, &denied_kept, true, &failure);
  const bool works = RoundTrip(kept.get(), served.get(), 1);
  RevertToSelf();
  std::printf("capture_policy_channel_test: inside the AppContainer PrivatePipe %s%s%s (%lu)\n",
              created ? "succeeded" : "failed at ", created ? "" : failure.stage, "", failure.error);
  Check(works, "an AppContainer answers on the end it was handed");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc == 2 && std::wcscmp(argv[1], L"child") == 0) return 0;
  Ends();
  OfferedToAnotherProcess(argv[0]);
  Exchange();
  AppContainer();
  std::printf("capture_policy_channel_test all passed: %d checks\n", g_checks);
  return 0;
}
