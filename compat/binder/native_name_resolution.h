// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windns.h>
#include <array>
#include <cstring>
#include <string>
#include "native_name_resolution_wire.h"

namespace gesher::name_resolution {
// Ordinary developer guests and explicitly approved unisolated applications
// retain their real Windows account's resolver. Contained applications must
// use authenticated broker grants; failure to inspect the actual kernel token
// never selects a direct resolver path.
inline bool RequiresBrokerForProcess(HANDLE process) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return true;
  DWORD contained = 0, bytes = 0;
  const BOOL inspected = GetTokenInformation(token, TokenIsAppContainer, &contained, sizeof(contained), &bytes);
  CloseHandle(token);
  return !inspected || bytes != sizeof(contained) || contained != 0;
}
inline bool Valid(const Request& r) {
  if (!Text(r.node) || !Text(r.service) || r.node_present > 1 || r.service_present > 1 || r.hints_present > 1 ||
      (r.family != AF_UNSPEC && r.family != AF_INET && r.family != AF_INET6)) return false;
  if (r.kind == Kind::kForward)
    return !r.address_size && (r.node_present || r.service_present) &&
        !(r.flags & ~(AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST | AI_NUMERICSERV | AI_V4MAPPED | AI_ALL | AI_ADDRCONFIG)) &&
        (!r.type || r.type == SOCK_STREAM || r.type == SOCK_DGRAM || r.type == SOCK_RAW);
  if (r.kind == Kind::kReverse)
    return !r.interface_index && !r.hints_present && !r.type && !r.protocol &&
        !(r.flags & ~(NI_NUMERICHOST | NI_NUMERICSERV | NI_NOFQDN | NI_NAMEREQD | NI_DGRAM)) &&
        ((r.address.family == AF_INET && r.address_size == sizeof(sockaddr_in)) ||
         (r.address.family == AF_INET6 && r.address_size == sizeof(sockaddr_in6)));
  if (r.kind == Kind::kHostName) return r.node_present && !r.flags && !r.interface_index && !r.address_size;
  if (r.kind == Kind::kHostAddress) return !r.flags && !r.interface_index &&
      ((r.family == AF_INET && r.address_size == 4) || (r.family == AF_INET6 && r.address_size == 16));
  return false;
}
inline bool Wide(const char* source, std::wstring* result) {
  const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, source, -1, nullptr, 0);
  if (!count) return false;
  result->resize(static_cast<size_t>(count));
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, source, -1, result->data(), count) != 0;
}
template<size_t N> inline bool Narrow(const wchar_t* source, std::array<char, N>* result) {
  return !source || WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, source, -1,
      result->data(), static_cast<int>(N), nullptr, nullptr) > 0;
}
inline int ForwardDefault(const Request& r, const wchar_t* node, const wchar_t* service, Reply* out) {
  ADDRINFOW hints{};
  hints.ai_flags = r.flags; hints.ai_family = r.family; hints.ai_socktype = r.type; hints.ai_protocol = r.protocol;
  ADDRINFOW* list = nullptr;
  const int error = GetAddrInfoW(node, service, r.hints_present ? &hints : nullptr, &list);
  if (error) return error;
  int result = 0;
  for (const auto* item = list; item; item = item->ai_next) {
    if (!item->ai_addr || (item->ai_family != AF_INET && item->ai_family != AF_INET6)) continue;
    if (out->count == kResults || item->ai_addrlen > sizeof(sockaddr_storage)) { result = kOverflow; break; }
    auto& entry = out->entries[out->count++];
    entry.family = item->ai_family; entry.type = item->ai_socktype; entry.protocol = item->ai_protocol;
    entry.address_size = static_cast<uint32_t>(item->ai_addrlen);
    std::memcpy(&entry.address, item->ai_addr, item->ai_addrlen);
    if (!Narrow(item->ai_canonname, &entry.canonical)) { result = kOverflow; break; }
  }
  FreeAddrInfoW(list);
  return result ? result : out->count ? 0 : WSANO_DATA;
}
// Exact Windows version-one layout; mingw lacks DNS_QUERY_REQUEST.
struct InterfaceRequest {
  ULONG version; PCWSTR name; WORD type; ULONG64 options; void* servers; ULONG ifindex;
  PDNS_QUERY_COMPLETION_ROUTINE completion; void* context;
};
struct Records {
  DNS_QUERY_RESULT answer{};
  using Release = decltype(&DnsFree);
  Release release = nullptr;
  ~Records() { if (release && answer.pQueryRecords) release(answer.pQueryRecords, DnsFreeRecordList); }
};
inline DNS_STATUS QueryRecords(const wchar_t* name, WORD type, ULONG index, bool configured_only, Records* records) {
  using Query = DNS_STATUS(WINAPI*)(InterfaceRequest*, PDNS_QUERY_RESULT, void*);
  static HMODULE module = LoadLibraryExW(L"dnsapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  static auto query = module ? reinterpret_cast<Query>(GetProcAddress(module, "DnsQueryEx")) : nullptr;
  static auto release = module ? reinterpret_cast<Records::Release>(GetProcAddress(module, "DnsFree")) : nullptr;
  if (!query || !release) return ERROR_NOT_SUPPORTED;
  const ULONG64 options = DNS_QUERY_BYPASS_CACHE |
      (configured_only ? DNS_QUERY_NO_NETBT | DNS_QUERY_NO_MULTICAST : 0);
  InterfaceRequest request{DNS_QUERY_REQUEST_VERSION1, name, type, options, nullptr, index, nullptr, nullptr};
  records->answer.Version = DNS_QUERY_RESULTS_VERSION1; records->release = release;
  return query(&request, &records->answer, nullptr);
}
inline int DnsError(DNS_STATUS status) {
  if (status == ERROR_SUCCESS) return 0;
  if (status == DNS_ERROR_RCODE_NAME_ERROR) return WSAHOST_NOT_FOUND;
  if (status == DNS_INFO_NO_RECORDS) return WSANO_DATA;
  if (status == DNS_ERROR_RCODE_SERVER_FAILURE || status == ERROR_TIMEOUT) return WSATRY_AGAIN;
  return WSANO_RECOVERY;
}
inline int Forward(const Request& r, Reply* out, bool configured_only) {
  std::wstring node, service;
  if ((r.node_present && !Wide(r.node.data(), &node)) ||
      (r.service_present && !Wide(r.service.data(), &service))) return WSAEINVAL;
  const wchar_t* n = r.node_present ? node.c_str() : nullptr;
  const wchar_t* s = r.service_present ? service.c_str() : nullptr;
  BYTE numeric[16];
  if (n && (InetPtonW(AF_INET, n, numeric) == 1 || InetPtonW(AF_INET6, n, numeric) == 1)) {
    Request local = r; local.hints_present = 1; local.flags |= AI_NUMERICHOST;
    return ForwardDefault(local, n, s, out);
  }
  if ((!r.interface_index && !configured_only) || !n || (r.flags & AI_NUMERICHOST))
    return ForwardDefault(r, n, s, out);
  int failure = WSAHOST_NOT_FOUND;
  for (WORD type : {static_cast<WORD>(DNS_TYPE_AAAA), static_cast<WORD>(DNS_TYPE_A)}) {
    if ((type == DNS_TYPE_AAAA && r.family == AF_INET) ||
        (type == DNS_TYPE_A && r.family == AF_INET6 && (!(r.flags & AI_V4MAPPED) ||
          (out->count && !(r.flags & AI_ALL))))) continue;
    Records records;
    const DNS_STATUS status = QueryRecords(n, type, r.interface_index, configured_only, &records);
    if (status == ERROR_SUCCESS) {
      for (auto* record = reinterpret_cast<const DNS_RECORDW*>(records.answer.pQueryRecords); record; record = record->pNext) {
        if (record->wType != type) continue;
        const void* bytes = type == DNS_TYPE_A ? static_cast<const void*>(&record->Data.A.IpAddress) :
            static_cast<const void*>(&record->Data.AAAA.Ip6Address);
        wchar_t address[64]{};
        if (!InetNtopW(type == DNS_TYPE_A ? AF_INET : AF_INET6, const_cast<void*>(bytes), address, 64)) continue;
        Request numeric_request = r; numeric_request.hints_present = 1; numeric_request.flags |= AI_NUMERICHOST;
        const uint32_t start = out->count;
        const int error = ForwardDefault(numeric_request, address, s, out);
        if (error) failure = error;
        if (r.flags & AI_CANONNAME)
          for (uint32_t i = start; i < out->count; ++i)
            if (!Narrow(record->pName, &out->entries[i].canonical)) failure = kOverflow;
      }
    } else if (status == DNS_ERROR_RCODE_SERVER_FAILURE || status == ERROR_TIMEOUT) failure = WSATRY_AGAIN;
    else if (status != DNS_ERROR_RCODE_NAME_ERROR && status != DNS_INFO_NO_RECORDS) failure = WSANO_RECOVERY;
    if (failure == kOverflow) return failure;
  }
  return out->count ? 0 : failure;
}
inline std::wstring PtrName(const void* bytes, int family) {
  const auto* ip = static_cast<const uint8_t*>(bytes);
  std::wstring name;
  if (family == AF_INET) {
    for (int i = 3; i >= 0; --i) name += std::to_wstring(ip[i]) + L".";
    return name + L"in-addr.arpa";
  }
  constexpr wchar_t hex[] = L"0123456789abcdef";
  for (int i = 15; i >= 0; --i) { name += hex[ip[i] & 15]; name += L'.'; name += hex[ip[i] >> 4]; name += L'.'; }
  return name + L"ip6.arpa";
}
inline int RestrictedReverse(const Request& r, Reply* out) {
  const auto* address = reinterpret_cast<const sockaddr*>(&r.address);
  wchar_t host[kNames]{}, service[kServices]{};
  // Numeric formatting and the real Windows service database issue no LAN
  // name-discovery traffic. Resolve only the requested hostname via DNS PTR.
  int error = GetNameInfoW(address, static_cast<socklen_t>(r.address_size),
      r.node_present ? host : nullptr, r.node_present ? static_cast<DWORD>(kNames) : 0,
      r.service_present ? service : nullptr, r.service_present ? static_cast<DWORD>(kServices) : 0,
      (r.flags | NI_NUMERICHOST) & ~NI_NAMEREQD);
  if (error) return error;
  if (r.node_present && !(r.flags & NI_NUMERICHOST)) {
    const void* bytes = address->sa_family == AF_INET ?
        static_cast<const void*>(&reinterpret_cast<const sockaddr_in*>(address)->sin_addr) :
        static_cast<const void*>(&reinterpret_cast<const sockaddr_in6*>(address)->sin6_addr);
    int family = address->sa_family;
    if (family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&reinterpret_cast<const sockaddr_in6*>(address)->sin6_addr)) {
      bytes = static_cast<const uint8_t*>(bytes) + 12; family = AF_INET;
    }
    Records records; error = DnsError(QueryRecords(PtrName(bytes, family).c_str(), DNS_TYPE_PTR, 0, true, &records));
    const wchar_t* resolved = nullptr;
    if (!error) for (auto* record = reinterpret_cast<const DNS_RECORDW*>(records.answer.pQueryRecords); record; record = record->pNext)
      if (record->wType == DNS_TYPE_PTR && record->Data.PTR.pNameHost) { resolved = record->Data.PTR.pNameHost; break; }
    if (resolved) {
      std::wstring value(resolved);
      if (r.flags & NI_NOFQDN) {
        wchar_t domain[256]{}; DWORD length = 256;
        if (GetComputerNameExW(ComputerNameDnsDomain, domain, &length) && length && value.size() > length + 1 &&
            value[value.size() - length - 1] == L'.' && !_wcsicmp(value.c_str() + value.size() - length, domain))
          value.resize(value.size() - length - 1);
      }
      if (!Narrow(value.c_str(), &out->host)) return kOverflow;
    } else if (r.flags & NI_NAMEREQD) return error ? error : WSAHOST_NOT_FOUND;
    else if (!Narrow(host, &out->host)) return kOverflow;
  } else if (!Narrow(host, &out->host)) return kOverflow;
  return Narrow(service, &out->service) ? 0 : kOverflow;
}
inline int RestrictedLegacy(const Request& r, Reply* out) {
  std::wstring query;
  WORD type = DNS_TYPE_A;
  if (r.kind == Kind::kHostName) { if (!Wide(r.node.data(), &query)) return WSAEINVAL; }
  else { query = PtrName(&r.address, r.family); type = DNS_TYPE_PTR; }
  Records records;
  const int error = DnsError(QueryRecords(query.c_str(), type, 0, true, &records));
  if (error) return error;
  for (auto* record = reinterpret_cast<const DNS_RECORDW*>(records.answer.pQueryRecords); record; record = record->pNext) {
    if (type == DNS_TYPE_PTR && record->wType == type && record->Data.PTR.pNameHost) {
      if (!out->count) {
        if (!Narrow(record->Data.PTR.pNameHost, &out->host)) return kOverflow;
        auto& entry = out->entries[out->count++]; entry.family = r.family; entry.address_size = r.address_size;
        std::memcpy(&entry.address, &r.address, r.address_size);
      } else {
        if (out->alias_count == kAliases || !Narrow(record->Data.PTR.pNameHost, &out->aliases[out->alias_count++])) return kOverflow;
      }
    } else if (type == DNS_TYPE_A && record->wType == type) {
      if (out->count == kResults) return kOverflow;
      if (!out->count && !Narrow(record->pName, &out->host)) return kOverflow;
      auto& entry = out->entries[out->count++]; entry.family = AF_INET; entry.address_size = 4;
      std::memcpy(&entry.address, &record->Data.A.IpAddress, 4);
    } else if (type == DNS_TYPE_A && record->wType == DNS_TYPE_CNAME && record->pName) {
      if (out->alias_count == kAliases || !Narrow(record->pName, &out->aliases[out->alias_count++])) return kOverflow;
    }
  }
  return out->count ? 0 : WSANO_DATA;
}
inline void Execute(const Request& r, Reply* out, bool allow_lan = true) {
  *out = {};
  if (!Valid(r)) { out->error = WSAEINVAL; return; }
  WSADATA data{}; out->error = WSAStartup(MAKEWORD(2, 2), &data);
  if (out->error) return;
  struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
  if (r.kind == Kind::kForward) { out->error = Forward(r, out, !allow_lan); return; }
  if (r.kind == Kind::kReverse) {
    if (!allow_lan) { out->error = RestrictedReverse(r, out); return; }
    wchar_t host[kNames]{}, service[kServices]{};
    out->error = GetNameInfoW(reinterpret_cast<const sockaddr*>(&r.address), static_cast<socklen_t>(r.address_size),
        r.node_present ? host : nullptr, r.node_present ? static_cast<DWORD>(kNames) : 0,
        r.service_present ? service : nullptr, r.service_present ? static_cast<DWORD>(kServices) : 0, r.flags);
    if (!out->error && (!Narrow(host, &out->host) || !Narrow(service, &out->service))) out->error = kOverflow;
    return;
  }
  if (!allow_lan) { out->error = RestrictedLegacy(r, out); return; }
  // Legacy Winsock host data is per-thread; copy every byte before returning.
  static HMODULE winsock = LoadLibraryExW(L"ws2_32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  static auto by_name = winsock ? reinterpret_cast<decltype(&gethostbyname)>(GetProcAddress(winsock, "gethostbyname")) : nullptr;
  static auto by_address = winsock ? reinterpret_cast<decltype(&gethostbyaddr)>(GetProcAddress(winsock, "gethostbyaddr")) : nullptr;
  if (!by_name || !by_address) { out->error = WSANO_RECOVERY; return; }
  const hostent* host = r.kind == Kind::kHostName ? by_name(r.node.data()) :
      by_address(reinterpret_cast<const char*>(&r.address), static_cast<int>(r.address_size), r.family);
  if (!host) { out->error = WSAGetLastError(); return; }
  if ((host->h_addrtype != AF_INET && host->h_addrtype != AF_INET6) ||
      host->h_length != (host->h_addrtype == AF_INET ? 4 : 16) || !host->h_name ||
      std::strlen(host->h_name) >= kNames) { out->error = WSANO_RECOVERY; return; }
  std::strcpy(out->host.data(), host->h_name);
  for (size_t i = 0; host->h_aliases && host->h_aliases[i]; ++i) {
    if (i == kAliases || std::strlen(host->h_aliases[i]) >= kNames) { out->error = kOverflow; return; }
    std::strcpy(out->aliases[out->alias_count++].data(), host->h_aliases[i]);
  }
  for (size_t i = 0; host->h_addr_list && host->h_addr_list[i]; ++i) {
    if (i == kResults) { out->error = kOverflow; return; }
    auto& entry = out->entries[out->count++]; entry.family = host->h_addrtype;
    entry.address_size = static_cast<uint32_t>(host->h_length);
    std::memcpy(&entry.address, host->h_addr_list[i], entry.address_size);
  }
  if (!out->count) out->error = WSANO_DATA;
}
}  // namespace gesher::name_resolution
