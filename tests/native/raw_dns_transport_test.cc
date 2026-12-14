// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Actual Windows UDP/TCP execution with isolated configured-server fixtures.
// This does not establish real adapter configuration or lowbox admission.
#include <winsock2.h>
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

constexpr uint32_t sdk_fionbio = static_cast<uint32_t>(FIONBIO);
static_assert(sdk_fionbio == 0x8004667eu, "actual WinSDK nonblocking ioctl");
// Reproduce binderd's Winsock-before-Linux Binder include boundary. These
// undefinitions avoid redefinition warnings in this isolated fixture only;
// production keeps every Linux ioctl macro unchanged.
#undef _IO
#undef _IOR
#undef _IOW
#include "../../compat/posix/include/linux/ioctl.h"
static_assert(static_cast<uint32_t>(FIONBIO) == 0x4004667eu,
              "lazy Winsock macro now uses the real Linux ioctl encoding");
static_assert(_IOW('x', 7, unsigned int) == 0x40047807u,
              "Linux ioctl requests retain their actual encoding");

void Check(bool ok, const char* stage) {
  if (!ok) { std::fprintf(stderr, "raw DNS transport: %s win32=%lu wsa=%d\n", stage, GetLastError(), WSAGetLastError()); std::exit(1); }
}
std::vector<SOCKET> observed;
SOCKET ObserveSocket(int family, int type, int protocol, LPWSAPROTOCOL_INFOW info, GROUP group, DWORD flags) {
  SOCKET result = WSASocketW(family, type, protocol, info, group, flags);
  if (result != INVALID_SOCKET) {
    DWORD actual = 0;
    Check(GetHandleInformation(reinterpret_cast<HANDLE>(result), &actual) && !(actual & HANDLE_FLAG_INHERIT),
          "actual broker client socket is not inheritable");
    observed.push_back(result);
  }
  return result;
}
// Observe actual API output, never replace a kernel result with fixture data.
#define WSASocketW ObserveSocket
#include "../../compat/binder/raw_dns.h"
#undef WSASocketW

namespace dns = gesher::raw_dns;
static_assert(static_cast<uint32_t>(dns::kNativeFionbio) == sdk_fionbio,
              "native DNS ioctl remains the SDK value after Linux includes");
static_assert(AF_INET == 2 && AF_INET6 == 23 && SOL_SOCKET == 0xffff && SO_ERROR == 0x1007 &&
              IP_UNICAST_IF == 31 && IPV6_UNICAST_IF == 31,
              "other native socket constants retain their SDK values");
struct Socket {
  SOCKET value = INVALID_SOCKET;
  ~Socket() { if (value != INVALID_SOCKET) closesocket(value); }
};
void Timeout(SOCKET socket) {
  DWORD timeout = 5000;
  Check(!setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout)) &&
        !setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout)), "bound fixture I/O");
}
void Exact(SOCKET socket, uint8_t* bytes, size_t size, bool writing) {
  while (size) {
    int count = writing ? send(socket, reinterpret_cast<const char*>(bytes), static_cast<int>(size), 0)
                        : recv(socket, reinterpret_cast<char*>(bytes), static_cast<int>(size), 0);
    Check(count > 0, "fixture exact TCP bytes"); bytes += count; size -= static_cast<size_t>(count);
  }
}
void Closed() {
  for (SOCKET socket : observed) {
    DWORD flags = 0;
    Check(!GetHandleInformation(reinterpret_cast<HANDLE>(socket), &flags) && GetLastError() == ERROR_INVALID_HANDLE,
          "worker retired each actual DNS socket");
  }
  observed.clear();
}
int main() {
  WSADATA data{}; Check(!WSAStartup(MAKEWORD(2, 2), &data), "Winsock startup");
  {
    Socket control{socket(AF_INET, SOCK_DGRAM, 0)};
    Check(control.value != INVALID_SOCKET, "actual mixed-header ioctl control socket");
    u_long nonblocking = 1;
    const int result = ioctlsocket(control.value, FIONBIO, &nonblocking);
    const int error = WSAGetLastError();
    std::printf("Raw DNS actual ioctl control: sdk=0x%08lx mixed=0x%08lx result=%d error=%d\n",
        static_cast<unsigned long>(sdk_fionbio), static_cast<unsigned long>(FIONBIO), result, error);
    Check(result == SOCKET_ERROR && error == WSAEOPNOTSUPP,
          "old mixed-header command reproduces actual unsupported ioctl");
  }
  sockaddr_in local{}; local.sin_family = AF_INET; local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  DWORD index = 0;
  Check(!GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&local), &index) && index, "actual loopback interface");
  const std::vector<uint8_t> query{0x12,0x34,1,0,0,1,0,0,0,0,0,0,7,'e','x','a','m','p','l','e',3,'c','o','m',0,0,1,0,1};
  dns::Request request; request.interface_index = index; request.flags = 1;
  request.length = static_cast<uint32_t>(query.size()); request.budget_ms = 4000;
  Check(dns::Valid(request, query.data(), query.size()), "exact request validation");
  auto invalid = request; invalid.length++;
  Check(!dns::Valid(invalid, query.data(), query.size()), "malformed length rejected");
  invalid = request; invalid.flags = 8;
  Check(!dns::Valid(invalid, query.data(), query.size()), "unknown resolver flags rejected");
  invalid = request; invalid.budget_ms = dns::kMaxBudgetMs + 1;
  Check(!dns::Valid(invalid, query.data(), query.size()), "oversized budget rejected");
  {
    Socket udp{socket(AF_INET, SOCK_DGRAM, 0)}, tcp{socket(AF_INET, SOCK_STREAM, 0)};
    Check(udp.value != INVALID_SOCKET && tcp.value != INVALID_SOCKET, "actual fixture sockets");
    Check(!bind(udp.value, reinterpret_cast<sockaddr*>(&local), sizeof(local)), "bind isolated DNS UDP receiver");
    int length = sizeof(local);
    Check(!getsockname(udp.value, reinterpret_cast<sockaddr*>(&local), &length) &&
          !bind(tcp.value, reinterpret_cast<sockaddr*>(&local), sizeof(local)) && !listen(tcp.value, 1),
          "matching isolated TCP fallback receiver");
    Timeout(udp.value);
    std::vector<uint8_t> expected(65535, 0x5a);
    std::copy(query.begin(), query.end(), expected.begin()); expected[2] = 0x81; expected[3] = 0x80;
    std::thread peer([&] {
      uint8_t packet[512]{}; sockaddr_in source{}; int size = sizeof(source);
      int count = recvfrom(udp.value, reinterpret_cast<char*>(packet), sizeof(packet), 0, reinterpret_cast<sockaddr*>(&source), &size);
      Check(count == static_cast<int>(query.size()) && !std::memcmp(packet, query.data(), query.size()) &&
            source.sin_addr.s_addr == local.sin_addr.s_addr, "exact UDP query and selected source address");
      auto truncated = query; truncated[2] = 0x83;
      auto wrong = truncated; wrong[1] ^= 1;
      Check(sendto(udp.value, reinterpret_cast<const char*>(wrong.data()), static_cast<int>(wrong.size()), 0,
                   reinterpret_cast<sockaddr*>(&source), size) == static_cast<int>(wrong.size()), "foreign transaction control");
      Check(sendto(udp.value, reinterpret_cast<const char*>(truncated.data()), static_cast<int>(truncated.size()), 0,
                   reinterpret_cast<sockaddr*>(&source), size) == static_cast<int>(truncated.size()), "real truncation response");
      fd_set ready; FD_ZERO(&ready); FD_SET(tcp.value, &ready); timeval bound{5, 0};
      Check(select(0, &ready, nullptr, nullptr, &bound) == 1, "bounded actual TCP fallback arrival");
      Socket accepted{accept(tcp.value, nullptr, nullptr)};
      Check(accepted.value != INVALID_SOCKET, "accept TCP fallback"); Timeout(accepted.value);
      uint8_t prefix[2]; Exact(accepted.value, prefix, 2, false);
      Check(((static_cast<size_t>(prefix[0]) << 8) | prefix[1]) == query.size(), "exact TCP DNS framing");
      Exact(accepted.value, packet, query.size(), false);
      Check(!std::memcmp(packet, query.data(), query.size()), "TCP fallback preserves original raw query");
      prefix[0] = prefix[1] = 255; Exact(accepted.value, prefix, 2, true);
      Exact(accepted.value, expected.data(), expected.size(), true);
    });
    dns::Server server; std::memcpy(&server.address, &local, sizeof(local)); server.length = sizeof(local);
    std::vector<uint8_t> answer;
    const int result = dns::ExecuteConfigured(request, query, index, {server}, GetTickCount64(), [] { return true; }, &answer);
    peer.join();
    Check(result == 0 && answer == expected, "actual UDP truncation/TCP65535 answer remains exact");
    Closed();
  }
  {
    Socket blackhole{socket(AF_INET, SOCK_DGRAM, 0)}; local.sin_port = 0;
    Check(blackhole.value != INVALID_SOCKET && !bind(blackhole.value, reinterpret_cast<sockaddr*>(&local), sizeof(local)), "isolated cancel receiver");
    int size = sizeof(local); Check(!getsockname(blackhole.value, reinterpret_cast<sockaddr*>(&local), &size), "cancel receiver address");
    Timeout(blackhole.value);
    std::atomic<bool> active{true};
    std::thread peer([&] { uint8_t packet[512];
      Check(recv(blackhole.value, reinterpret_cast<char*>(packet), sizeof(packet), 0) == static_cast<int>(query.size()), "real cancel request entered network");
      active = false;
    });
    dns::Server server; std::memcpy(&server.address, &local, sizeof(local)); server.length = sizeof(local);
    std::vector<uint8_t> answer; const auto began = GetTickCount64();
    const int result = dns::ExecuteConfigured(request, query, index, {server}, began, [&] { return active.load(); }, &answer);
    peer.join(); Check(result == WSAEINTR && GetTickCount64() - began < 1500, "actual in-flight cancellation retires bounded worker");
    Closed();
    Check(dns::Exchange(server, index, query, true, GetTickCount64(), [] { return true; }, &answer) == WSAETIMEDOUT &&
          observed.empty(), "expired budget opens no native socket or TCP connection");
  }
  WSACleanup();
  std::puts("PASS raw DNS real Windows UDP/TCP exact bytes, selected source, truncation/65535 payload, cancellation, deadline and noninheritable socket retirement with mixed Winsock/Linux ioctl headers; isolated server configuration");
}
