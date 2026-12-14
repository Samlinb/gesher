// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <algorithm>
#include <cstring>
#include "loopback_relay.h"
#include "network_grants.h"

namespace gesher::network_policy {
inline constexpr wchar_t kHostLoopbackCapability[] = L"gesherHostLoopback";
inline constexpr wchar_t kInternetCapability[] = L"gesherInternet";
inline constexpr wchar_t kLanCapability[] = L"gesherLan";
enum class Destination { kPublic, kPrivate, kHost, kUnknown };

inline bool Unspecified(const SOCKADDR_INET& address) {
  if (address.si_family == AF_INET) return address.Ipv4.sin_addr.s_addr == 0;
  static constexpr IN6_ADDR zero{};
  return address.si_family == AF_INET6 &&
      std::memcmp(&address.Ipv6.sin6_addr, &zero, sizeof(zero)) == 0;
}
inline bool SameAddress(const SOCKADDR_INET& a, const SOCKADDR_INET& b) {
  if (a.si_family != b.si_family) return false;
  if (a.si_family == AF_INET) return a.Ipv4.sin_addr.s_addr == b.Ipv4.sin_addr.s_addr;
  return a.si_family == AF_INET6 &&
      std::memcmp(&a.Ipv6.sin6_addr, &b.Ipv6.sin6_addr, sizeof(IN6_ADDR)) == 0 &&
      (!a.Ipv6.sin6_scope_id || !b.Ipv6.sin6_scope_id ||
       a.Ipv6.sin6_scope_id == b.Ipv6.sin6_scope_id);
}
inline bool Address(const loopback_relay::Endpoint& endpoint, SOCKADDR_INET* result) {
  *result = {};
  if (endpoint.reserved || (endpoint.family != 4 && endpoint.family != 6)) return false;
  const auto* bytes = endpoint.address;
  const bool mapped = endpoint.family == 6 &&
      std::all_of(bytes, bytes + 10, [](uint8_t value) { return value == 0; }) &&
      bytes[10] == 0xff && bytes[11] == 0xff;
  if (endpoint.family == 4 || mapped) {
    if (endpoint.scope || (endpoint.family == 4 &&
        !std::all_of(bytes + 4, bytes + 16, [](uint8_t value) { return value == 0; }))) return false;
    result->Ipv4.sin_family = AF_INET;
    std::memcpy(&result->Ipv4.sin_addr, bytes + (mapped ? 12 : 0), 4);
    result->Ipv4.sin_port = htons(endpoint.port);
  } else {
    result->Ipv6.sin6_family = AF_INET6;
    std::memcpy(&result->Ipv6.sin6_addr, bytes, 16);
    result->Ipv6.sin6_scope_id = endpoint.scope;
    result->Ipv6.sin6_port = htons(endpoint.port);
  }
  return true;
}

// Query the real current host addresses and route, rather than treating every
// globally numbered LAN or a local NIC address as an Internet destination.
// No stale address cache may grant access after an interface/address change.
inline Destination Classify(const loopback_relay::Endpoint& endpoint) {
  SOCKADDR_INET address{};
  if (!Address(endpoint, &address) || Unspecified(address)) return Destination::kUnknown;
  if (address.si_family == AF_INET) {
    const uint32_t ip = ntohl(address.Ipv4.sin_addr.s_addr);
    if ((ip >> 24) == 127) return Destination::kHost;
  } else if (IN6_IS_ADDR_LOOPBACK(&address.Ipv6.sin6_addr)) return Destination::kHost;
  using Addresses = NETIO_STATUS (WINAPI*)(ADDRESS_FAMILY, PMIB_UNICASTIPADDRESS_TABLE*);
  using Free = void (WINAPI*)(PVOID);
  using Route = NETIO_STATUS (WINAPI*)(NET_LUID*, NET_IFINDEX, const SOCKADDR_INET*,
      const SOCKADDR_INET*, ULONG, PMIB_IPFORWARD_ROW2, SOCKADDR_INET*);
  static HMODULE module = LoadLibraryExW(L"iphlpapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  static auto addresses = module ? reinterpret_cast<Addresses>(GetProcAddress(module, "GetUnicastIpAddressTable")) : nullptr;
  static auto release = module ? reinterpret_cast<Free>(GetProcAddress(module, "FreeMibTable")) : nullptr;
  static auto route = module ? reinterpret_cast<Route>(GetProcAddress(module, "GetBestRoute2")) : nullptr;
  if (!addresses || !release || !route) return Destination::kUnknown;
  PMIB_UNICASTIPADDRESS_TABLE table = nullptr;
  if (addresses(address.si_family, &table) != NO_ERROR || !table) return Destination::kUnknown;
  bool host = false;
  for (ULONG i = 0; i < table->NumEntries; ++i) host |= SameAddress(address, table->Table[i].Address);
  release(table);
  if (host) return Destination::kHost;
  if (address.si_family == AF_INET) {
    const uint32_t ip = ntohl(address.Ipv4.sin_addr.s_addr);
    if ((ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8 ||
        (ip >> 16) == 0xa9fe || (ip >> 22) == 0x191 || (ip >> 28) >= 14 ||
        (ip >> 24) == 0) return Destination::kPrivate;
  } else {
    const auto* ip = address.Ipv6.sin6_addr.s6_addr;
    if ((ip[0] & 0xfe) == 0xfc || (ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80) ||
        ip[0] == 0xff) return Destination::kPrivate;
  }
  MIB_IPFORWARD_ROW2 best{};
  SOCKADDR_INET source{};
  if (route(nullptr, 0, nullptr, &address, 0, &best, &source) != NO_ERROR)
    return Destination::kUnknown;
  return Unspecified(best.NextHop) ? Destination::kPrivate : Destination::kPublic;
}
inline bool Allow(const Grants& grants, const loopback_relay::Endpoint& endpoint,
                  bool binding = false, bool own_endpoint = false) {
  if (!grants.internet) return false;
  SOCKADDR_INET address{};
  if (!Address(endpoint, &address)) return false;
  // Actual bind validates interface ownership. Wildcard binds are useful for
  // public replies; the receive lane separately authorizes every packet source.
  if (binding) return true;
  const auto kind = Classify(endpoint);
  if (kind == Destination::kHost) return grants.host_loopback || own_endpoint;
  if (kind == Destination::kPrivate) return grants.private_network;
  if (kind == Destination::kUnknown) return false;
  return true;
}
}  // namespace gesher::network_policy
