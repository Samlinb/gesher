// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Real production CloneProcess/fork locks and retained socket workers. The
// separate fixture broker supplies only enrollment/authorization boundaries;
// this does not qualify private service enrollment or an ART application.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <gesher/fork.h>
#include "../../compat/binder/loopback_relay.h"
#include "../../compat/posix/src/socket_internal.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>
namespace relay = gesher::loopback_relay;
namespace {
bool Transfer(HANDLE pipe, void* value, DWORD size, bool writing) {
  auto* bytes = static_cast<unsigned char*>(value);
  while (size) {
    DWORD moved = 0;
    if (!(writing ? WriteFile(pipe, bytes, size, &moved, nullptr) : ReadFile(pipe, bytes, size, &moved, nullptr)) || !moved) return false;
    bytes += moved; size -= moved;
  }
  return true;
}
std::wstring Name(DWORD pid, const wchar_t* suffix) {
  return L"Gesher.RetainedFork.Test." + std::to_wstring(pid) + suffix;
}
std::wstring PipeName(DWORD pid) { return L"\\\\.\\pipe\\" + Name(pid, L".pipe"); }
struct PairRequest { uint64_t first = 0, second = 0; uint32_t kind = 0, reserved = 0; };
HANDLE Connect(DWORD pid) {
  const auto name = PipeName(pid);
  const auto end = GetTickCount64() + 5000;
  do {
    const auto pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) return pipe;
    Sleep(1);
  } while (GetTickCount64() < end);
  return INVALID_HANDLE_VALUE;
}
int Broker(DWORD parent) {
  WSADATA data{}; if (WSAStartup(MAKEWORD(2, 2), &data)) return 10;
  HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, Name(parent, L".ready").c_str());
  HANDLE stop = OpenEventW(SYNCHRONIZE, FALSE, Name(parent, L".stop").c_str());
  if (!ready || !stop) return 11;
  std::vector<std::thread> lanes;
  const auto name = PipeName(parent);
  bool first = true;
  while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
    HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return 12;
    if (first) { SetEvent(ready); first = false; }
    if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) { CloseHandle(pipe); break; }
    if (WaitForSingleObject(stop, 0) != WAIT_TIMEOUT) { CloseHandle(pipe); break; }
    lanes.emplace_back([pipe, stop] {
      ULONG pid = 0;
      HANDLE process = GetNamedPipeClientProcessId(pipe, &pid) ? OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, pid) : nullptr;
      uint32_t operation = 0;
      if (process && Transfer(pipe, &operation, sizeof(operation), false)) {
        const auto copy = [process](uintptr_t source) -> HANDLE {
          HANDLE result = nullptr;
          return source && source <= INTPTR_MAX && DuplicateHandle(process, reinterpret_cast<HANDLE>(source), GetCurrentProcess(),
              &result, 0, FALSE, DUPLICATE_SAME_ACCESS) ? result : nullptr;
        };
        if (operation == 1) {
          relay::Request request;
          if (Transfer(pipe, &request, sizeof(request), false)) {
            HANDLE identity = copy(relay::DatagramObject(request));
            if (identity) relay::ServeDatagram(pipe, request,
                [process, stop] { return WaitForSingleObject(process, 0) == WAIT_TIMEOUT && WaitForSingleObject(stop, 0) == WAIT_TIMEOUT; },
                [](const auto&, bool) { return true; }, {}, identity, [] { return true; }, copy, {},
                {static_cast<int32_t>(pid), 10001, 10001});
          }
        } else if (operation == 2) {
          PairRequest pair;
          if (Transfer(pipe, &pair, sizeof(pair), false)) {
            HANDLE left = copy(pair.first), right = copy(pair.second);
            int32_t error = WSAEACCES;
            if (left && right && !pair.reserved) error = relay::CreateLocalPair(left, right, pair.kind,
                {static_cast<int32_t>(pid), 10001, 10001}, {}, [] { return true; }, {});
            else { if (left) CloseHandle(left); if (right) CloseHandle(right); }
            Transfer(pipe, &error, sizeof(error), true);
          }
        }
      }
      if (process) CloseHandle(process);
      FlushFileBuffers(pipe); DisconnectNamedPipe(pipe); CloseHandle(pipe);
    });
  }
  for (auto& lane : lanes) lane.join();
  CloseHandle(ready); CloseHandle(stop); WSACleanup(); return 0;
}
void Require(bool value, const char* message) {
  if (!value) { std::fprintf(stderr, "FAIL retained fork: %s (%lu/%d)\n", message, GetLastError(), WSAGetLastError()); std::exit(1); }
}
std::shared_ptr<relay::DatagramClient> Client(DWORD broker, SOCKET object, bool local) {
  relay::Request request;
  if (local) relay::SetLocalObject(&request, object);
  else { request.target.family = 4; relay::SetDatagramObject(&request, object); }
  auto client = relay::DatagramClient::Start(request, [broker](const auto& operation) {
    HANDLE pipe = Connect(broker); uint32_t tag = 1;
    // Configure the fixture lane before publishing its request. A fast broker
    // may already have queued Ready when the relay prepares the returned pipe;
    // switching a busy byte pipe from PIPE_WAIT can fail with ERROR_PIPE_BUSY.
    DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
    if (pipe != INVALID_HANDLE_VALUE && !SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) {
      CloseHandle(pipe); return INVALID_HANDLE_VALUE;
    }
    auto request = operation;
    if (pipe != INVALID_HANDLE_VALUE && Transfer(pipe, &tag, sizeof(tag), true) && Transfer(pipe, &request, sizeof(request), true)) return pipe;
    if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
    return INVALID_HANDLE_VALUE;
  }, [] {}, &gesher::ThreadLeaving);
  const int error = client ? client->Ready() : WSAENOBUFS;
  if (error) std::fprintf(stderr, "retained endpoint readiness: local=%d error=%d\n", local, error);
  Require(client && !error, "attach actual retained endpoint"); return client;
}
bool Receive(const std::shared_ptr<relay::DatagramClient>& client, std::byte expected) {
  std::byte value{}; size_t copied = 0, full = 0; relay::DatagramPacket packet;
  for (const auto end = GetTickCount64() + 3000; GetTickCount64() < end;) {
    const auto state = client->State();
    const int error = client->Recv(std::span(&value, 1), &packet, &copied, &full, false);
    if (!error) return copied == 1 && full == 1 && value == expected;
    if (error != WSAEWOULDBLOCK) return false;
    client->WaitForChange(state.revision, 10);
  }
  return false;
}
}  // namespace
int main(int argc, char** argv) {
  if (argc == 3 && std::strcmp(argv[1], "--broker") == 0) return Broker(static_cast<DWORD>(std::strtoul(argv[2], nullptr, 10)));
  Require(argc == 1, "fixture arguments");
  WSADATA data{}; Require(!WSAStartup(MAKEWORD(2, 2), &data), "native socket startup");
  const DWORD self = GetCurrentProcessId();
  HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, Name(self, L".ready").c_str());
  HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, Name(self, L".stop").c_str());
  Require(ready && stop, "fixture broker lifecycle events");
  wchar_t executable[32768]{}; Require(GetModuleFileNameW(nullptr, executable, 32768) != 0, "fixture executable");
  std::wstring command = L"\"" + std::wstring(executable) + L"\" --broker " + std::to_wstring(self);
  STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION broker{};
  Require(CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &broker), "separate real transport owner");
  CloseHandle(broker.hThread);
  Require(WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0, "fixture broker ready");
  SOCKET udp = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, 0);
  SOCKET left = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, 0);
  SOCKET right = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, 0);
  Require(udp != INVALID_SOCKET && left != INVALID_SOCKET && right != INVALID_SOCKET, "actual inheritable identities");
  HANDLE enrollment = Connect(self); uint32_t tag = 2; PairRequest pair{left, right, 1, 0}; int32_t status = 1;
  Require(enrollment != INVALID_HANDLE_VALUE && Transfer(enrollment, &tag, sizeof(tag), true) && Transfer(enrollment, &pair, sizeof(pair), true) &&
      Transfer(enrollment, &status, sizeof(status), false) && !status, "register exact socketpair objects");
  CloseHandle(enrollment);
  auto datagram = Client(self, udp, false), a = Client(self, left, true), b = Client(self, right, true);
  relay::Endpoint bind; bind.family = 4; bind.address[0] = 127; bind.address[3] = 1;
  Require(!datagram->Bind(bind), "real UDP bind before clone");
  const auto address = datagram->State().local;
  SOCKET peer = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, 0);
  sockaddr_in destination{}; destination.sin_family = AF_INET; destination.sin_port = htons(address.port); destination.sin_addr.s_addr = htonl(0x7f000001);
  const std::byte first{31}, second{32}; size_t sent = 0;
  // This peer is a native Winsock socket, outside the POSIX descriptor table.
  // sendto is replaced by the production POSIX library linked into this test.
  WSABUF native_payload{1, const_cast<char*>(reinterpret_cast<const char*>(&first))};
  DWORD native_sent = 0;
  Require(WSASendTo(peer, &native_payload, 1, &native_sent, 0,
      reinterpret_cast<sockaddr*>(&destination), sizeof(destination), nullptr, nullptr) == 0 && native_sent == 1 &&
      !b->SendLocal(std::span(&first, 1), nullptr, &sent) && sent == 1, "queue native UDP and IPC records before cloning");
  // Pull in the production Winsock owner and its one fork registration.
  // Registering the same relay gate twice would prevent every fork.
  Require(gesher::ws::Startup(), "production Winsock owner initialized");
  gesher::StartSpawnBroker(); gesher::PrepareFork();
  Require(!gesher::AcquireForkLocks(nullptr, nullptr, 5000), "actual production fork lock set");
  HANDLE child = nullptr; DWORD pid = 0;
  const int cloned = gesher::CloneProcess(&child, &pid); gesher::ReleaseForkLocks(cloned == 0);
  if (!cloned) {
    bool mode = true;
    bool ok = Receive(datagram, first) && Receive(a, first) && !datagram->Nonblocking(true, &mode) && !a->Nonblocking(true, &mode) &&
        !a->SendLocal(std::span(&second, 1), nullptr, &sent) && sent == 1;
    closesocket(udp); closesocket(left); closesocket(right);
    datagram->CommitClose(); a->CommitClose(); b->CommitClose();
    TerminateProcess(GetCurrentProcess(), ok ? 0 : 1); return 99;
  }
  Require(cloned > 0, "actual Windows clone");
  const DWORD waited = WaitForSingleObject(child, 10000); DWORD result = 1;
  if (waited != WAIT_OBJECT_0) { Require(TerminateProcess(child, 1), "terminate owned failed clone"); WaitForSingleObject(child, 5000); }
  Require(waited == WAIT_OBJECT_0 && GetExitCodeProcess(child, &result) && !result, "child reattaches and consumes shared records");
  CloseHandle(child); gesher::ForgetChildMailbox(pid); gesher::ForgetForkedChild(pid);
  bool udp_mode = false, local_mode = false;
  Require(!datagram->Nonblocking(false, &udp_mode) && udp_mode && !a->Nonblocking(false, &local_mode) && local_mode && Receive(b, second),
      "parent sees child OFD flags and IPC reply");
  relay::DatagramPacket packet; size_t copied = 0, full = 0; std::byte byte{};
  Require(datagram->Recv(std::span(&byte, 1), &packet, &copied, &full, false) == WSAEWOULDBLOCK &&
      a->Recv(std::span(&byte, 1), &packet, &copied, &full, false) == WSAEWOULDBLOCK, "pre-fork buffered records were consumed once across both processes");
  closesocket(peer); closesocket(udp); closesocket(left); closesocket(right);
  datagram->CommitClose(); a->CommitClose(); b->CommitClose(); datagram.reset(); a.reset(); b.reset();
  SetEvent(stop); HANDLE wake = Connect(self); if (wake != INVALID_HANDLE_VALUE) CloseHandle(wake);
  const DWORD ended = WaitForSingleObject(broker.hProcess, 5000);
  if (ended != WAIT_OBJECT_0) { TerminateProcess(broker.hProcess, 1); WaitForSingleObject(broker.hProcess, 5000); }
  Require(ended == WAIT_OBJECT_0 && GetExitCodeProcess(broker.hProcess, &result) && !result, "fixture broker released actual endpoints and lanes");
  CloseHandle(broker.hProcess); CloseHandle(ready); CloseHandle(stop); WSACleanup();
  std::puts("PASS actual Windows fork reattaches retained UDP/UNIX workers, central receive cursors and shared OFD flags"); return 0;
}
