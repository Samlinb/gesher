// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <algorithm>
#include <cstring>
#include <functional>
#include <mutex>
#include <vector>
#include "raw_dns_wire.h"

namespace gesher::raw_dns {
struct Server { sockaddr_storage address{}; int length = 0; };
// Winsock's FIONBIO expands lazily through _IOW. Binder's Linux ioctl headers
// redefine that helper with Linux direction bits. Keep the native SDK command
// independent of those macros; the mixed-header transport fixture compares it
// with the real SDK expansion captured before the Linux headers are included.
inline constexpr long kNativeFionbio = static_cast<long>(0x8004667eu);
static_assert(sizeof(u_long) == 4 && sizeof(long) == 4);
// The broker also links Gesher's POSIX socket symbols. Resolve every native
// socket/byte-order call from the actual system Winsock DLL, as the retained
// relay does, so import-library aliases cannot bind these calls to POSIX fds.
struct NativeWinsock {
  decltype(&::connect) connect = nullptr;
  decltype(&::select) select = nullptr;
  decltype(&::getsockopt) getsockopt = nullptr;
  decltype(&::setsockopt) setsockopt = nullptr;
  decltype(&::send) send = nullptr;
  decltype(&::recv) recv = nullptr;
  decltype(&::htons) htons = nullptr;
  decltype(&::htonl) htonl = nullptr;
  decltype(&::closesocket) closesocket = nullptr;
  decltype(&::ioctlsocket) ioctlsocket = nullptr;
  bool ready = false;
  NativeWinsock() {
    HMODULE module = GetModuleHandleW(L"ws2_32.dll");
    if (!module) module = LoadLibraryExW(L"ws2_32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return;
#define GESHER_RAW_DNS_LOAD(name) name = reinterpret_cast<decltype(name)>(reinterpret_cast<void*>(GetProcAddress(module, #name)))
    GESHER_RAW_DNS_LOAD(connect);
    GESHER_RAW_DNS_LOAD(select);
    GESHER_RAW_DNS_LOAD(getsockopt);
    GESHER_RAW_DNS_LOAD(setsockopt);
    GESHER_RAW_DNS_LOAD(send);
    GESHER_RAW_DNS_LOAD(recv);
    GESHER_RAW_DNS_LOAD(htons);
    GESHER_RAW_DNS_LOAD(htonl);
    GESHER_RAW_DNS_LOAD(closesocket);
    GESHER_RAW_DNS_LOAD(ioctlsocket);
#undef GESHER_RAW_DNS_LOAD
    ready = connect && select && getsockopt && setsockopt && send && recv && htons && htonl && closesocket && ioctlsocket;
  }
};
inline const NativeWinsock& Net() { static const NativeWinsock api; return api; }
inline int Startup() {
  static std::once_flag once;
  static int status = WSASYSNOTREADY;
  std::call_once(once, [] { WSADATA data{}; status = WSAStartup(MAKEWORD(2, 2), &data); });
  return status;
}
inline int ServerTimeout(size_t index, size_t count) {
  const int base = 5000 << index;
  return (std::max)(index ? base / static_cast<int>(count) : base, 1000);
}
// The caller never supplies an endpoint. Retain the actual selected interface's
// ordered configured servers; never try another interface when this one fails.
inline int Discover(uint32_t* index, std::vector<Server>* servers) {
  if (!Net().ready) return WSASYSNOTREADY;
  if (!*index) {
    sockaddr_in route{}; route.sin_family = AF_INET; route.sin_addr.s_addr = Net().htonl(0x08080808);
    DWORD best = 0;
    if (GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&route), &best) != NO_ERROR) return kNoNetwork;
    *index = best;
  }
  MIB_IF_ROW2 row{}; row.InterfaceIndex = *index;
  if (GetIfEntry2(&row) != NO_ERROR) return kNoNetwork;
  if (row.OperStatus != IfOperStatusUp) return WSAENETDOWN;
  ULONG size = 16384, status = ERROR_BUFFER_OVERFLOW;
  std::vector<BYTE> bytes;
  for (int retry = 0; retry < 4 && status == ERROR_BUFFER_OVERFLOW; ++retry) {
    if (size > 4 * 1024 * 1024) return WSA_NOT_ENOUGH_MEMORY;
    bytes.resize(size);
    status = GetAdaptersAddresses(AF_UNSPEC, 0, nullptr,
        reinterpret_cast<IP_ADAPTER_ADDRESSES*>(bytes.data()), &size);
  }
  if (status != NO_ERROR) return kIoError;
  for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(bytes.data()); adapter; adapter = adapter->Next) {
    if (adapter->IfIndex != *index && adapter->Ipv6IfIndex != *index) continue;
    for (auto* dns = adapter->FirstDnsServerAddress; dns && servers->size() < 3; dns = dns->Next) {
      if (!dns->Address.lpSockaddr) continue;
      const int family = dns->Address.lpSockaddr->sa_family;
      const int length = family == AF_INET ? sizeof(sockaddr_in) : family == AF_INET6 ? sizeof(sockaddr_in6) : 0;
      if (!length || dns->Address.iSockaddrLength < length) continue;
      Server server; server.length = length;
      std::memcpy(&server.address, dns->Address.lpSockaddr, static_cast<size_t>(length));
      if (family == AF_INET) reinterpret_cast<sockaddr_in*>(&server.address)->sin_port = Net().htons(53);
      else {
        auto* v6 = reinterpret_cast<sockaddr_in6*>(&server.address);
        if (v6->sin6_addr.s6_addr[0] == 0xfe && v6->sin6_addr.s6_addr[1] == 0xc0) continue;
        v6->sin6_port = Net().htons(53);
      }
      servers->push_back(server);
    }
    break;
  }
  return servers->empty() ? kNoNetwork : 0;
}

inline int Wait(SOCKET socket, bool writing, ULONGLONG deadline, const std::function<bool()>& active) {
  for (;;) {
    if (!active()) return WSAEINTR;
    const auto now = GetTickCount64(); if (now >= deadline) return WSAETIMEDOUT;
    fd_set readable, writable, errors;
    FD_ZERO(&readable); FD_ZERO(&writable); FD_ZERO(&errors); FD_SET(socket, &errors);
    if (writing) FD_SET(socket, &writable); else FD_SET(socket, &readable);
    const auto milliseconds = (std::min<ULONGLONG>)(25, deadline - now);
    timeval timeout{0, static_cast<long>(milliseconds * 1000)};
    const int ready = Net().select(0, &readable, &writable, &errors, &timeout);
    if (ready == SOCKET_ERROR) return WSAGetLastError();
    if (ready) {
      int error = 0, size = sizeof(error);
      if (Net().getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size)) return WSAGetLastError();
      return error;
    }
  }
}
inline int Transfer(SOCKET socket, uint8_t* bytes, size_t size, bool writing,
                    ULONGLONG deadline, const std::function<bool()>& active) {
  while (size) {
    const int wait = Wait(socket, writing, deadline, active); if (wait) return wait;
    const int count = writing ? Net().send(socket, reinterpret_cast<const char*>(bytes), static_cast<int>(size), 0)
                              : Net().recv(socket, reinterpret_cast<char*>(bytes), static_cast<int>(size), 0);
    if (!count) return WSAECONNRESET;
    if (count == SOCKET_ERROR) {
      const int error = WSAGetLastError(); if (error == WSAEWOULDBLOCK) continue;
      return error;
    }
    bytes += count; size -= static_cast<size_t>(count);
  }
  return 0;
}
inline int Exchange(const Server& server, uint32_t index, const std::vector<uint8_t>& packet,
                    bool tcp, ULONGLONG deadline, const std::function<bool()>& active,
                    std::vector<uint8_t>* answer) {
  if (!active()) return WSAEINTR;
  if (GetTickCount64() >= deadline) return WSAETIMEDOUT;
  const int started = Startup(); if (started) return started;
  if (!Net().ready) return WSASYSNOTREADY;
  struct Socket { SOCKET value; ~Socket() { if (value != INVALID_SOCKET) Net().closesocket(value); } } socket{
      WSASocketW(server.address.ss_family, tcp ? SOCK_STREAM : SOCK_DGRAM, 0, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT)};
  if (socket.value == INVALID_SOCKET) return WSAGetLastError();
  const bool ipv4 = server.address.ss_family == AF_INET;
  DWORD interface_value = ipv4 ? Net().htonl(index) : index;
  if (Net().setsockopt(socket.value, ipv4 ? IPPROTO_IP : IPPROTO_IPV6,
                 ipv4 ? IP_UNICAST_IF : IPV6_UNICAST_IF,
                 reinterpret_cast<const char*>(&interface_value), sizeof(interface_value))) return WSAGetLastError();
  u_long nonblocking = 1;
  if (Net().ioctlsocket(socket.value, kNativeFionbio, &nonblocking)) return WSAGetLastError();
  if (!active()) return WSAEINTR;
  if (GetTickCount64() >= deadline) return WSAETIMEDOUT;
  int error = Net().connect(socket.value, reinterpret_cast<const sockaddr*>(&server.address), server.length);
  if (error == SOCKET_ERROR) {
    error = WSAGetLastError();
    if (error != WSAEWOULDBLOCK && error != WSAEINPROGRESS && error != WSAEALREADY) return error;
    error = Wait(socket.value, true, deadline, active); if (error) return error;
  }
  if (tcp) {
    uint8_t length[2]{static_cast<uint8_t>(packet.size() >> 8), static_cast<uint8_t>(packet.size())};
    error = Transfer(socket.value, length, 2, true, deadline, active);
    if (!error) error = Transfer(socket.value, const_cast<uint8_t*>(packet.data()), packet.size(), true, deadline, active);
    if (!error) error = Transfer(socket.value, length, 2, false, deadline, active);
    if (error) return error;
    answer->resize((static_cast<size_t>(length[0]) << 8) | length[1]);
    error = Transfer(socket.value, answer->data(), answer->size(), false, deadline, active);
  } else {
    for (;;) {
      error = Wait(socket.value, true, deadline, active); if (error) return error;
      const int sent = Net().send(socket.value, reinterpret_cast<const char*>(packet.data()), static_cast<int>(packet.size()), 0);
      if (sent == static_cast<int>(packet.size())) break;
      if (sent == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) continue;
      return sent == SOCKET_ERROR ? WSAGetLastError() : WSAEMSGSIZE;
    }
    answer->resize(kMaxPacket);
    for (;;) {
      error = Wait(socket.value, false, deadline, active); if (error) return error;
      const int size = Net().recv(socket.value, reinterpret_cast<char*>(answer->data()), kMaxPacket, 0);
      if (size == SOCKET_ERROR) { if (WSAGetLastError() == WSAEWOULDBLOCK) continue; return WSAGetLastError(); }
      if (size >= 12 && (*answer)[0] == packet[0] && (*answer)[1] == packet[1] && ((*answer)[2] & 0x80)) {
        answer->resize(static_cast<size_t>(size)); break;
      }
    }
  }
  if (error) return error;
  return answer->size() >= 12 && (*answer)[0] == packet[0] && (*answer)[1] == packet[1] &&
      ((*answer)[2] & 0x80) ? 0 : kBadMessage;
}
// Internal transport executor. The production entry below supplies only the
// configuration discovered by this broker, never a caller-selected endpoint.
inline int ExecuteConfigured(const Request& request, const std::vector<uint8_t>& packet,
                   uint32_t index, const std::vector<Server>& servers, ULONGLONG submitted,
                   const std::function<bool()>& active, std::vector<uint8_t>* answer) {
  if (!Valid(request, packet.data(), packet.size())) return WSAEINVAL;
  if (!index || servers.empty() || servers.size() > 3) return kNoNetwork;
  const bool single = (request.flags & 1) != 0;
  const size_t count = single ? 1 : servers.size();
  int budget = 0;
  for (size_t i = 0; i < count; ++i) budget += 2 * ServerTimeout(i, count);
  if (!single) budget *= 2;
  const auto request_deadline = submitted + (std::min<DWORD>)(request.budget_ms, static_cast<DWORD>(budget));
  int error = WSAETIMEDOUT;
  for (int attempt = 0; attempt < (single ? 1 : 2) && active(); ++attempt) {
    for (size_t i = 0; i < count && active(); ++i) {
      auto deadline = (std::min)(request_deadline, GetTickCount64() + ServerTimeout(i, count));
      error = Exchange(servers[i], index, packet, false, deadline, active, answer);
      if (!error && ((*answer)[2] & 2)) {
        deadline = (std::min)(request_deadline, GetTickCount64() + ServerTimeout(i, count));
        error = Exchange(servers[i], index, packet, true, deadline, active, answer);
      }
      if (!error) return 0;
      if (GetTickCount64() >= request_deadline) return WSAETIMEDOUT;
    }
  }
  return active() ? error : WSAEINTR;
}
inline int Execute(const Request& request, const std::vector<uint8_t>& packet,
                   const std::function<bool()>& active, std::vector<uint8_t>* answer) {
  if (!Valid(request, packet.data(), packet.size())) return WSAEINVAL;
  if (!active()) return WSAEINTR;
  const auto submitted = GetTickCount64();
  uint32_t index = request.interface_index;
  std::vector<Server> servers;
  const int discovered = Discover(&index, &servers); if (discovered) return discovered;
  return ExecuteConfigured(request, packet, index, servers, submitted, active, answer);
}

}  // namespace gesher::raw_dns
