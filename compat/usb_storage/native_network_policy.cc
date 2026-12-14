// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include <winsock2.h>
#include <ws2tcpip.h>
#include "native_network_policy.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <fwpmu.h>
#include <iphlpapi.h>
#include <map>
#include <mutex>
#include <netioapi.h>
#include <new>
#include <sddl.h>
#include <vector>

namespace gesher::usb_storage {
namespace {
// Public Windows SDK identifiers, absent from llvm-mingw's fwpmu.h.
constexpr GUID kLayer4{0xc38d57d1,
                       0x05a7,
                       0x4c33,
                       {0x90, 0x4f, 0x7f, 0xbc, 0xee, 0xe6, 0x0e, 0x82}};
constexpr GUID kLayer6{0x4a72393b,
                       0x319f,
                       0x44bc,
                       {0x84, 0xc3, 0xba, 0x54, 0xdc, 0xb3, 0xb6, 0xb4}};
constexpr GUID kReceive4{0xe1cd9fe7,
                         0xf4b5,
                         0x4273,
                         {0x96, 0xc0, 0x59, 0x2e, 0x48, 0x7b, 0x86, 0x50}};
constexpr GUID kReceive6{0xa3b42c97,
                         0x9f04,
                         0x4672,
                         {0xb8, 0x7e, 0xce, 0xe9, 0xc4, 0x83, 0x25, 0x7f}};
constexpr GUID kPackage{0x71bc78fa,
                        0xf17c,
                        0x4997,
                        {0xa6, 0x02, 0x6a, 0xbb, 0x26, 0x1f, 0x35, 0x1c}};
constexpr GUID kRemote{0xb235ae9a,
                       0x1d64,
                       0x49b8,
                       {0xa4, 0x4c, 0x5f, 0xf3, 0xd9, 0x09, 0x50, 0x45}};
constexpr GUID kFlags{0x632ce23b,
                      0x5167,
                      0x435c,
                      {0x86, 0xd7, 0xe9, 0x03, 0x68, 0x4a, 0xa8, 0x0c}};
constexpr GUID kPort{0xc35a604d,
                     0xd22b,
                     0x4e1a,
                     {0x91, 0xb4, 0x68, 0xf6, 0x74, 0xee, 0x67, 0x4b}};
constexpr GUID kProtocol{0x3971ef2b,
                         0x623e,
                         0x4f9a,
                         {0x8c, 0xb1, 0x6e, 0x79, 0xb8, 0x06, 0xb9, 0xa7}};
constexpr GUID kSublayer{0x930bc2d6,
                         0x906a,
                         0x46ad,
                         {0x98, 0xf4, 0xb8, 0x8e, 0xf2, 0x2a, 0x17, 0x67}};
constexpr GUID kUser{0xaf043a0a,0xb34d,0x4f86,{0x97,0x9c,0xc9,0x03,0x71,0xaf,0x6e,0x66}};
constexpr GUID kApplication{0xd78e1e87,0x8644,0x4ea5,{0x94,0x37,0xd8,0x09,0xec,0xef,0xc9,0x71}};
constexpr GUID kLocalPort{0x0c1ba1af,0x5765,0x453f,{0xaf,0x22,0xa8,0xf7,0x91,0xac,0x77,0x5b}};
constexpr GUID kLocalAddress{0xd9ee00de,0xc1ef,0x4617,{0xbf,0xe3,0xff,0xd8,0xf5,0xa0,0x89,0x57}};
constexpr UINT32 kPersistentFilter = 1, kPersistentSublayer = 1;
struct Prefix {
  SOCKADDR_INET address{};
  UINT8 bits = 0;
  bool host = false;
};

DWORD Snapshot(std::vector<Prefix> *result) {
  PMIB_IPFORWARD_TABLE2 routes = nullptr;
  DWORD status = GetIpForwardTable2(AF_UNSPEC, &routes);
  if (status != NO_ERROR)
    return status;
  struct Free {
    void *value;
    ~Free() { FreeMibTable(value); }
  } free_routes{routes};
  if (routes->NumEntries > 16384)
    return ERROR_NOT_ENOUGH_QUOTA;
  for (ULONG i = 0; i < routes->NumEntries; ++i) {
    const auto &row = routes->Table[i];
    const bool onlink4 = row.NextHop.si_family == AF_INET &&
                         row.NextHop.Ipv4.sin_addr.s_addr == 0;
    const IN6_ADDR zero{};
    const bool onlink6 =
        row.NextHop.si_family == AF_INET6 &&
        !std::memcmp(&row.NextHop.Ipv6.sin6_addr, &zero, sizeof(zero));
    if ((onlink4 || onlink6) && row.DestinationPrefix.PrefixLength)
      result->push_back({row.DestinationPrefix.Prefix,
                         row.DestinationPrefix.PrefixLength, false});
  }
  PMIB_UNICASTIPADDRESS_TABLE addresses = nullptr;
  status = GetUnicastIpAddressTable(AF_UNSPEC, &addresses);
  if (status != NO_ERROR)
    return status;
  Free free_addresses{addresses};
  if (addresses->NumEntries > 16384)
    return ERROR_NOT_ENOUGH_QUOTA;
  for (ULONG i = 0; i < addresses->NumEntries; ++i) {
    const auto &address = addresses->Table[i].Address;
    result->push_back(
        {address, static_cast<UINT8>(address.si_family == AF_INET ? 32 : 128),
         true});
  }
  if (result->size() > 2048)
    return ERROR_NOT_ENOUGH_QUOTA;
  // Non-routable/private ranges must remain private even when a VPN supplies
  // an explicit gateway for them. A global on-link subnet is private too.
  for (const auto &[text, bits] : {std::pair{L"0.0.0.0", 8},
                                   {L"10.0.0.0", 8},
                                   {L"100.64.0.0", 10},
                                   {L"169.254.0.0", 16},
                                   {L"172.16.0.0", 12},
                                   {L"192.168.0.0", 16},
                                   {L"224.0.0.0", 3},
                                   {L"fc00::", 7},
                                   {L"fe80::", 10},
                                   {L"ff00::", 8}}) {
    Prefix prefix;
    prefix.address.si_family = wcschr(text, L':') ? AF_INET6 : AF_INET;
    if (InetPtonW(prefix.address.si_family, text,
                  prefix.address.si_family == AF_INET
                      ? static_cast<void *>(&prefix.address.Ipv4.sin_addr)
                      : static_cast<void *>(&prefix.address.Ipv6.sin6_addr)) !=
        1)
      return ERROR_INVALID_DATA;
    prefix.bits = static_cast<UINT8>(bits);
    result->push_back(prefix);
  }
  return ERROR_SUCCESS;
}
DWORD Loopback(PSID package, bool enabled) {
  // Preserve other products' exemptions. This service serializes its own
  // changes; the Windows API itself exposes a whole-list update contract.
  static HMODULE module =
      LoadLibraryExW(L"FirewallAPI.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  using Get = DWORD(WINAPI *)(DWORD *, SID_AND_ATTRIBUTES **);
  using Set = DWORD(WINAPI *)(DWORD, SID_AND_ATTRIBUTES *);
  static auto get = module
                        ? reinterpret_cast<Get>(GetProcAddress(
                              module, "NetworkIsolationGetAppContainerConfig"))
                        : nullptr;
  static auto set = module
                        ? reinterpret_cast<Set>(GetProcAddress(
                              module, "NetworkIsolationSetAppContainerConfig"))
                        : nullptr;
  if (!get || !set)
    return ERROR_PROC_NOT_FOUND;
  DWORD count = 0;
  SID_AND_ATTRIBUTES *entries = nullptr;
  DWORD status = get(&count, &entries);
  if (status)
    return status;
  struct Free {
    DWORD count;
    SID_AND_ATTRIBUTES *entries;
    ~Free() {
      for (DWORD i = 0; i < count; ++i)
        HeapFree(GetProcessHeap(), 0, entries[i].Sid);
      HeapFree(GetProcessHeap(), 0, entries);
    }
  } free{count, entries};
  if (count > 65536)
    return ERROR_NOT_ENOUGH_QUOTA;
  std::vector<SID_AND_ATTRIBUTES> next;
  bool found = false;
  for (DWORD i = 0; i < count; ++i) {
    if (EqualSid(entries[i].Sid, package))
      found = true;
    else
      next.push_back(entries[i]);
  }
  if (found == enabled)
    return ERROR_SUCCESS;
  if (enabled)
    next.push_back({package, SE_GROUP_ENABLED});
  return set(static_cast<DWORD>(next.size()), next.data());
}
} // namespace

struct NativeNetworkPolicy::State {
  inline static std::mutex registry_mutex;
  inline static std::map<std::vector<BYTE>, std::weak_ptr<State>> registry;
  struct Owned {
    loopback_relay::Endpoint endpoint;
    bool stream;
    unsigned references = 1;
    std::array<UINT64, 6> filters{};
    std::array<UINT64, 2> denies{};
  };
  std::vector<Owned> owned;
  HANDLE engine = nullptr, own_engine = nullptr, job = nullptr,
         routes = nullptr, addresses = nullptr;
  std::vector<UINT64> own_filters;
  std::vector<BYTE> sid, user_sid, user_descriptor, app_user_descriptor, broker_application;
  network_policy::Grants grants;
  bool retired = false, own_permitted = false, own_host_allowed = false;
  std::mutex mutex;
  ~State() {
    // Cancel waits for outstanding callbacks: do not hold mutex while waiting.
    if (routes)
      CancelMibChangeNotify2(routes);
    if (addresses)
      CancelMibChangeNotify2(addresses);
    if (own_engine)
      FwpmEngineClose0(own_engine);
    if (engine)
      FwpmEngineClose0(engine);
    if (job)
      CloseHandle(job);
  }
  DWORD Add(const GUID &layer, FWP_ACTION_TYPE action, UINT8 weight,
            const Prefix *prefix = nullptr, bool loopback = false) {
    std::array<FWPM_FILTER_CONDITION0, 2> conditions{};
    conditions[0].fieldKey = kPackage;
    conditions[0].matchType = FWP_MATCH_EQUAL;
    conditions[0].conditionValue.type = FWP_SID;
    conditions[0].conditionValue.sid = reinterpret_cast<SID *>(sid.data());
    FWP_V4_ADDR_AND_MASK v4{};
    FWP_V6_ADDR_AND_MASK v6{};
    if (prefix) {
      auto &condition = conditions[1];
      condition.fieldKey = kRemote;
      condition.matchType = FWP_MATCH_EQUAL;
      if (prefix->address.si_family == AF_INET) {
        v4.addr = ntohl(prefix->address.Ipv4.sin_addr.s_addr);
        v4.mask = prefix->bits ? ~UINT32{0} << (32 - prefix->bits) : 0;
        condition.conditionValue.type = FWP_V4_ADDR_MASK;
        condition.conditionValue.v4AddrMask = &v4;
      } else {
        std::memcpy(v6.addr, &prefix->address.Ipv6.sin6_addr, 16);
        v6.prefixLength = prefix->bits;
        condition.conditionValue.type = FWP_V6_ADDR_MASK;
        condition.conditionValue.v6AddrMask = &v6;
      }
    } else if (loopback) {
      auto &condition = conditions[1];
      condition.fieldKey = kFlags;
      condition.matchType = FWP_MATCH_FLAGS_ALL_SET;
      condition.conditionValue.type = FWP_UINT32;
      condition.conditionValue.uint32 = FWP_CONDITION_FLAG_IS_LOOPBACK;
    }
    FWPM_FILTER0 filter{};
    filter.layerKey = layer;
    filter.subLayerKey = kSublayer;
    filter.displayData.name =
        const_cast<wchar_t *>(L"Gesher native network boundary");
    filter.flags = kPersistentFilter;
    UINT64 exact_weight = weight;
    filter.weight.type = FWP_UINT64;
    filter.weight.uint64 = &exact_weight;
    filter.action.type = action;
    filter.numFilterConditions = prefix || loopback ? 2 : 1;
    filter.filterCondition = conditions.data();
    return FwpmFilterAdd0(engine, &filter, nullptr, nullptr);
  }
  DWORD RemoveOld(bool include_owned = false) {
    HANDLE enumeration = nullptr;
    // A non-null template requires a real layerKey. GUID_NULL selects no
    // existing layer; only a null template requests all layers. Ownership is
    // still checked below before any persistent filter is removed.
    DWORD status = FwpmFilterCreateEnumHandle0(engine, nullptr, &enumeration);
    if (status)
      return status;
    std::vector<UINT64> ids;
    for (;;) {
      FWPM_FILTER0 **list = nullptr;
      UINT32 count = 0;
      status = FwpmFilterEnum0(engine, enumeration, 256, &list, &count);
      if (!status)
        for (UINT32 i = 0; i < count; ++i) {
          const auto &f = *list[i];
          if (!(f.flags & kPersistentFilter) ||
              std::memcmp(&f.subLayerKey, &kSublayer, sizeof(GUID)))
            continue;
          if (include_owned && f.providerData.size == 4 + sid.size() && f.providerData.data &&
              std::memcmp(f.providerData.data, "GNO1", 4) == 0 &&
              std::memcmp(f.providerData.data + 4, sid.data(), sid.size()) == 0) {
            ids.push_back(f.filterId); continue;
          }
          for (UINT32 j = 0; j < f.numFilterConditions; ++j) {
            const auto &condition = f.filterCondition[j];
            if (!std::memcmp(&condition.fieldKey, &kPackage, sizeof(GUID)) &&
                condition.conditionValue.type == FWP_SID &&
                EqualSid(condition.conditionValue.sid, sid.data()))
              ids.push_back(f.filterId);
          }
        }
      FwpmFreeMemory0(reinterpret_cast<void **>(&list));
      if (status || !count)
        break;
    }
    FwpmFilterDestroyEnumHandle0(engine, enumeration);
    if (status)
      return status;
    for (const auto id : ids) {
      status = FwpmFilterDeleteById0(engine, id);
      if (status)
        return status;
    }
    return ERROR_SUCCESS;
  }
  DWORD AddOwned(Owned &own, bool denies) {
    const bool specific = std::any_of(std::begin(own.endpoint.address), std::end(own.endpoint.address), [](auto c) { return c != 0; });
    FWP_BYTE_BLOB user{static_cast<UINT32>(user_descriptor.size()), user_descriptor.data()};
    FWP_BYTE_BLOB app_user{static_cast<UINT32>(app_user_descriptor.size()), app_user_descriptor.data()};
    FWP_BYTE_BLOB application{static_cast<UINT32>(broker_application.size()), broker_application.data()};
    alignas(SID) std::array<BYTE, SECURITY_MAX_SID_SIZE> no_package{};
    DWORD no_package_bytes = static_cast<DWORD>(no_package.size());
    if (!CreateWellKnownSid(WinNullSid, nullptr, no_package.data(), &no_package_bytes)) return GetLastError();
    size_t issued = 0;
    for (bool incoming : {false, true}) {
      const auto& layer = own.endpoint.family == 4 ? (incoming ? kReceive4 : kLayer4) : (incoming ? kReceive6 : kLayer6);
      // At connect the destination is remote; at receive the owned listener is
      // local. The universal block stops foreign processes before the broker
      // sees bytes from raw native clients with unregistered ephemeral ports.
      for (unsigned principal = denies ? 0 : 1; principal < (denies ? 1u : grants.host_loopback ? 4u : 3u); ++principal) {
        std::vector<FWPM_FILTER_CONDITION0> conditions;
        const auto condition = [&](const GUID& key, FWP_DATA_TYPE type) -> FWPM_FILTER_CONDITION0& {
          conditions.emplace_back(); auto& c = conditions.back(); c.fieldKey = key; c.matchType = FWP_MATCH_EQUAL; c.conditionValue.type = type; return c;
        };
        condition(kFlags, FWP_UINT32).conditionValue.uint32 = FWP_CONDITION_FLAG_IS_LOOPBACK;
        conditions.back().matchType = FWP_MATCH_FLAGS_ALL_SET;
        condition(incoming ? kLocalPort : kPort, FWP_UINT16).conditionValue.uint16 = own.endpoint.port;
        condition(kProtocol, FWP_UINT8).conditionValue.uint8 = own.stream ? IPPROTO_TCP : IPPROTO_UDP;
        FWP_V4_ADDR_AND_MASK v4{}; FWP_V6_ADDR_AND_MASK v6{};
        if (specific) {
          if (own.endpoint.family == 4) {
            UINT32 address = 0; std::memcpy(&address, own.endpoint.address, 4); v4 = {ntohl(address), ~UINT32{0}};
            condition(incoming ? kLocalAddress : kRemote, FWP_V4_ADDR_MASK).conditionValue.v4AddrMask = &v4;
          } else {
            std::memcpy(v6.addr, own.endpoint.address, 16); v6.prefixLength = 128;
            condition(incoming ? kLocalAddress : kRemote, FWP_V6_ADDR_MASK).conditionValue.v6AddrMask = &v6;
          }
        }
        if (principal && principal != 3) {
          condition(kUser, FWP_SECURITY_DESCRIPTOR_TYPE).conditionValue.sd = principal == 1 ? &app_user : &user;
          if (principal == 1) condition(kPackage, FWP_SID).conditionValue.sid = reinterpret_cast<SID*>(sid.data());
          else {
            // Only the actual non-AppContainer private broker image may use
            // this lane. Executing that same image inside an app is insufficient.
            // ALE_PACKAGE_ID always has SID type. Native non-AppContainer
            // sockets carry S-1-0-0, rather than an empty/untyped field.
            condition(kPackage, FWP_SID).conditionValue.sid = reinterpret_cast<SID*>(no_package.data());
            condition(kApplication, FWP_BYTE_BLOB_TYPE).conditionValue.byteBlob = &application;
          }
        }
        // The explicit PC-localhost grant is bidirectional. Its endpoint-only
        // dynamic permit intentionally accepts desktop peers while enabled;
        // the persistent deny still survives an authority crash.
        FWPM_FILTER0 filter{}; filter.layerKey = layer; filter.subLayerKey = kSublayer;
        filter.displayData.name = const_cast<wchar_t*>(L"Gesher private package loopback ownership");
        UINT64 weight = principal ? 48 : 32;
        filter.weight.type = FWP_UINT64; filter.weight.uint64 = &weight;
        filter.action.type = principal ? FWP_ACTION_PERMIT : FWP_ACTION_BLOCK;
        filter.numFilterConditions = static_cast<UINT32>(conditions.size()); filter.filterCondition = conditions.data();
        std::vector<BYTE> tag;
        if (denies) {
          tag.assign({'G','N','O','1'}); tag.insert(tag.end(), sid.begin(), sid.end());
          filter.flags = kPersistentFilter;
          filter.providerData = {static_cast<UINT32>(tag.size()), tag.data()};
        }
        UINT64 id = 0; const DWORD status = FwpmFilterAdd0(denies ? engine : own_engine, &filter, nullptr, &id);
        if (status) return status;
        if (denies) own.denies[issued++] = id;
        else { own_filters.push_back(id); own.filters[issued++] = id; }
      }
    }
    return ERROR_SUCCESS;
  }
  DWORD RefreshOwnedLocked() {
    if (retired || (own_permitted == grants.internet && own_host_allowed == grants.host_loopback)) return ERROR_SUCCESS;
    DWORD status = FwpmTransactionBegin0(own_engine, 0);
    if (status) return status;
    const auto previous = own_filters;
    for (const auto id : previous) { status = FwpmFilterDeleteById0(own_engine, id); if (status) break; }
    if (!status) {
      own_filters.clear();
      for (auto& own : owned) own.filters = {};
      if (grants.internet) for (auto& own : owned) { status = AddOwned(own, false); if (status) break; }
    }
    if (!status) status = FwpmTransactionCommit0(own_engine);
    if (status) { FwpmTransactionAbort0(own_engine); own_filters = previous; }
    else { own_permitted = grants.internet; own_host_allowed = grants.host_loopback; }
    return status;
  }
  DWORD Refresh() {
    std::lock_guard lock(mutex);
    if (retired)
      return ERROR_SUCCESS;
    std::vector<Prefix> prefixes;
    DWORD status = Snapshot(&prefixes);
    if (status)
      return status;
    status = FwpmTransactionBegin0(engine, 0);
    if (status)
      return status;
    status = RemoveOld();
    for (const auto &layer : {kLayer4, kLayer6, kReceive4, kReceive6}) {
      if (status)
        break;
      if (!grants.internet) {
        status = Add(layer, FWP_ACTION_BLOCK, 15);
        continue;
      }
      status = Add(layer,
                   grants.host_loopback ? FWP_ACTION_PERMIT : FWP_ACTION_BLOCK,
                   grants.host_loopback ? 15 : 14, nullptr, true);
      const bool ipv4 = !std::memcmp(&layer, &kLayer4, sizeof(GUID)) ||
                        !std::memcmp(&layer, &kReceive4, sizeof(GUID));
      for (const auto &prefix : prefixes) {
        if (status)
          break;
        if ((prefix.address.si_family == AF_INET) != ipv4)
          continue;
        if (prefix.host) {
          // Exact host-address grants outrank a private subnet rule in this
          // sublayer. A soft permit preserves other firewall providers' veto.
          status =
              Add(layer,
                  grants.host_loopback ? FWP_ACTION_PERMIT : FWP_ACTION_BLOCK,
                  14, &prefix);
        } else if (!grants.private_network)
          status = Add(layer, FWP_ACTION_BLOCK, 12, &prefix);
      }
    }
    if (!status)
      status = FwpmTransactionCommit0(engine);
    if (status)
      FwpmTransactionAbort0(engine);
    if (!status)
      status = RefreshOwnedLocked();
    return status;
  }
  void Changed() noexcept {
    DWORD status = ERROR_NOT_ENOUGH_MEMORY;
    try {
      status = Refresh();
    } catch (...) {
    }
    // No stale policy is allowed to outlive a failed refresh. The retained job
    // covers the package's native WebView children as well as its ART process.
    if (status)
      TerminateJobObject(job, ERROR_NETWORK_ACCESS_DENIED);
  }
  static void WINAPI Route(void *context, PMIB_IPFORWARD_ROW2,
                           MIB_NOTIFICATION_TYPE) {
    static_cast<State *>(context)->Changed();
  }
  static void WINAPI Address(void *context, PMIB_UNICASTIPADDRESS_ROW,
                             MIB_NOTIFICATION_TYPE) {
    static_cast<State *>(context)->Changed();
  }
};

NativeNetworkPolicy::NativeNetworkPolicy(std::shared_ptr<State> state)
    : state_(std::move(state)) {}
NativeNetworkPolicy::~NativeNetworkPolicy() = default;
DWORD NativeNetworkPolicy::Create(
    PSID package, PSID private_user, const std::wstring& broker_image, network_policy::Grants grants, HANDLE job,
    std::unique_ptr<NativeNetworkPolicy> *result) try {
  if (!package || !IsValidSid(package) || !private_user || !IsValidSid(private_user) || broker_image.empty() || !job || !result)
    return ERROR_INVALID_PARAMETER;
  // There must be one notification publisher per package SID, even when
  // several Activities/native descendants launch concurrently. In particular,
  // an old token's watcher must never restore a permission just revoked.
  std::lock_guard registry_lock(State::registry_mutex);
  auto state = std::make_shared<State>();
  state->grants = grants;
  state->user_sid.resize(GetLengthSid(private_user));
  if (!CopySid(static_cast<DWORD>(state->user_sid.size()), state->user_sid.data(), private_user)) return GetLastError();
  wchar_t* user_text = nullptr;
  if (!ConvertSidToStringSidW(private_user, &user_text)) return GetLastError();
  struct LocalAllocation { void* value; ~LocalAllocation() { LocalFree(value); } } user_allocation{user_text};
  const std::wstring actual_user(user_text);
  const auto descriptor_text = std::wstring(L"O:SYG:SYD:(A;;CC;;;") + actual_user + L")";
  const auto descriptor = [](const std::wstring& text, std::vector<BYTE>* bytes) {
    PSECURITY_DESCRIPTOR value = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(text.c_str(), SDDL_REVISION_1, &value, nullptr)) return GetLastError();
    LocalAllocation allocation{value};
    const auto* begin = static_cast<const BYTE*>(value);
    bytes->assign(begin, begin + GetSecurityDescriptorLength(value));
    return DWORD{ERROR_SUCCESS};
  };
  DWORD descriptor_status = descriptor(descriptor_text, &state->user_descriptor);
  if (descriptor_status) return descriptor_status;
  wchar_t* package_text = nullptr;
  if (!ConvertSidToStringSidW(package, &package_text)) return GetLastError();
  LocalAllocation package_allocation{package_text};
  const std::wstring app_descriptor = descriptor_text + L"(A;;CC;;;" + package_text + L")";
  // AppContainer access is an intersection: the ordinary user/group pass
  // must match the exact private user, and the separate lowbox pass must
  // match this exact package. No general AppContainer/capability ACE is used.
  descriptor_status = descriptor(app_descriptor, &state->app_user_descriptor);
  if (descriptor_status) return descriptor_status;
  FWP_BYTE_BLOB* application = nullptr;
  DWORD application_status = FwpmGetAppIdFromFileName0(broker_image.c_str(), &application);
  if (application_status) return application_status;
  state->broker_application.assign(application->data, application->data + application->size);
  FwpmFreeMemory0(reinterpret_cast<void**>(&application));
  state->sid.resize(GetLengthSid(package));
  if (!CopySid(static_cast<DWORD>(state->sid.size()), state->sid.data(),
               package))
    return GetLastError();
  for (auto at = State::registry.begin(); at != State::registry.end();) {
    if (at->second.expired())
      at = State::registry.erase(at);
    else
      ++at;
  }
  const auto existing = State::registry.find(state->sid);
  if (existing != State::registry.end()) {
    const auto expected_user = state->user_sid;
    const auto expected_app = state->broker_application;
    state = existing->second.lock();
    if (!state)
      return ERROR_RETRY;
    using Compare = BOOL(WINAPI *)(HANDLE, HANDLE);
    static auto compare = reinterpret_cast<Compare>(GetProcAddress(
        GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles"));
    if (state->user_sid != expected_user || state->broker_application != expected_app) return ERROR_ACCESS_DENIED;
    if (!compare || !compare(state->job, job))
      return ERROR_NOT_SAME_OBJECT;
    {
      std::lock_guard lock(state->mutex);
      if (state->retired)
        return ERROR_ACCESS_DENIED;
      state->grants = grants;
    }
    const DWORD status = state->Refresh();
    const DWORD loopback =
        status ? status : Loopback(state->sid.data(), grants.internet);
    if (loopback) {
      TerminateJobObject(state->job, ERROR_NETWORK_ACCESS_DENIED);
      return loopback;
    }
    *result = std::unique_ptr<NativeNetworkPolicy>(
        new NativeNetworkPolicy(std::move(state)));
    return ERROR_SUCCESS;
  }
  if (!DuplicateHandle(GetCurrentProcess(), job, GetCurrentProcess(),
                       &state->job, JOB_OBJECT_TERMINATE | JOB_OBJECT_QUERY,
                       FALSE, 0))
    return GetLastError();
  DWORD status = FwpmEngineOpen0(nullptr, RPC_C_AUTHN_WINNT, nullptr, nullptr,
                                 &state->engine);
  if (status)
    return status;
  FWPM_SESSION0 dynamic{};
  dynamic.flags = 1; // FWPM_SESSION_FLAG_DYNAMIC
  status = FwpmEngineOpen0(nullptr, RPC_C_AUTHN_WINNT, nullptr, &dynamic,
                           &state->own_engine);
  if (status)
    return status;
  FWPM_SUBLAYER0 sublayer{};
  sublayer.subLayerKey = kSublayer;
  sublayer.flags = kPersistentSublayer;
  sublayer.displayData.name =
      const_cast<wchar_t *>(L"Gesher native package network policy");
  sublayer.weight = 0x8000;
  status = FwpmSubLayerAdd0(state->engine, &sublayer, nullptr);
  if (status && status != static_cast<DWORD>(FWP_E_ALREADY_EXISTS))
    return status;
  // The authority has retired the previous exact profile/job before this new
  // state is admitted. Remove only that package's tagged crash-deny residues.
  status = FwpmTransactionBegin0(state->engine, 0);
  if (!status) status = state->RemoveOld(true);
  if (!status) status = FwpmTransactionCommit0(state->engine);
  if (status) { FwpmTransactionAbort0(state->engine); return status; }
  status = NotifyRouteChange2(AF_UNSPEC, State::Route, state.get(), FALSE,
                              &state->routes);
  if (!status)
    status = NotifyUnicastIpAddressChange(
        AF_UNSPEC, State::Address, state.get(), FALSE, &state->addresses);
  if (!status)
    status = state->Refresh();
  if (!status)
    status = Loopback(state->sid.data(), grants.internet);
  if (status)
    return status;
  State::registry.emplace(state->sid, state);
  *result = std::unique_ptr<NativeNetworkPolicy>(
      new NativeNetworkPolicy(std::move(state)));
  return ERROR_SUCCESS;
} catch (const std::bad_alloc &) {
  return ERROR_NOT_ENOUGH_MEMORY;
}
DWORD NativeNetworkPolicy::OwnEndpoint(PSID package,
                                       const loopback_relay::Endpoint &input,
                                       bool stream, bool acquired) try {
  auto endpoint = input;
  if (endpoint.family == 6 && endpoint.address[10] == 0xff && endpoint.address[11] == 0xff &&
      std::all_of(endpoint.address, endpoint.address + 10, [](auto byte) { return byte == 0; })) {
    // WFP classifies mapped IPv4 traffic at its IPv4 ALE layers. Publish the
    // actual family so dual-stack UDP cannot lose its foreign-sender barrier.
    std::array<uint8_t, 4> address{}; std::copy_n(endpoint.address + 12, 4, address.begin());
    std::fill(std::begin(endpoint.address), std::end(endpoint.address), 0);
    std::copy(address.begin(), address.end(), endpoint.address);
    endpoint.family = 4; endpoint.scope = 0;
  }
  if (!package || !IsValidSid(package) ||
      (endpoint.family != 4 && endpoint.family != 6) || !endpoint.port ||
      endpoint.reserved)
    return ERROR_INVALID_PARAMETER;
  std::vector<BYTE> sid(GetLengthSid(package));
  if (!CopySid(static_cast<DWORD>(sid.size()), sid.data(), package))
    return GetLastError();
  std::shared_ptr<State> state;
  {
    std::lock_guard lock(State::registry_mutex);
    const auto found = State::registry.find(sid);
    if (found != State::registry.end())
      state = found->second.lock();
  }
  if (!state)
    return acquired ? ERROR_NOT_FOUND : ERROR_SUCCESS;
  DWORD status = ERROR_SUCCESS;
  {
    std::lock_guard lock(state->mutex);
    auto found = std::find_if(
        state->owned.begin(), state->owned.end(), [&](const auto &own) {
          return own.stream == stream &&
                 !std::memcmp(&own.endpoint, &endpoint, sizeof(endpoint));
        });
    if (state->retired)
      return acquired ? ERROR_ACCESS_DENIED : ERROR_SUCCESS;
    if (acquired && found != state->owned.end()) {
      ++found->references;
      return ERROR_SUCCESS;
    }
    if (!acquired && (found == state->owned.end() || --found->references))
      return ERROR_SUCCESS;
    if (acquired && state->owned.size() >= 4096) {
      TerminateJobObject(state->job, ERROR_NOT_ENOUGH_QUOTA);
      return ERROR_NOT_ENOUGH_QUOTA;
    }
    // Denies persist across authority crashes; only narrowly scoped permits
    // belong to the dynamic session. Publish deny first, then permit. Revoke
    // permit first, then deny, before the retained broker closes the socket.
    if (acquired) {
      state->owned.push_back({endpoint, stream, 1, {}, {}});
      auto& own = state->owned.back();
      status = FwpmTransactionBegin0(state->engine, 0);
      if (!status) status = state->AddOwned(own, true);
      if (!status) status = FwpmTransactionCommit0(state->engine);
      if (status) FwpmTransactionAbort0(state->engine);
      if (!status && state->grants.internet) {
        status = FwpmTransactionBegin0(state->own_engine, 0);
        if (!status) status = state->AddOwned(own, false);
        if (!status) status = FwpmTransactionCommit0(state->own_engine);
        if (status) FwpmTransactionAbort0(state->own_engine);
      }
    } else {
      status = FwpmTransactionBegin0(state->own_engine, 0);
      if (!status) for (const auto id : found->filters) if (id) { status = FwpmFilterDeleteById0(state->own_engine, id); if (status) break; }
      if (!status) status = FwpmTransactionCommit0(state->own_engine);
      if (status) FwpmTransactionAbort0(state->own_engine);
      if (!status) {
        status = FwpmTransactionBegin0(state->engine, 0);
        if (!status) for (const auto id : found->denies) if (id) { status = FwpmFilterDeleteById0(state->engine, id); if (status) break; }
        if (!status) status = FwpmTransactionCommit0(state->engine);
        if (status) FwpmTransactionAbort0(state->engine);
      }
      if (!status) {
        for (const auto id : found->filters) state->own_filters.erase(std::remove(state->own_filters.begin(), state->own_filters.end(), id), state->own_filters.end());
        state->owned.erase(found);
      }
    }
  }
  if (status)
    TerminateJobObject(state->job, ERROR_NETWORK_ACCESS_DENIED);
  return status;
} catch (const std::bad_alloc &) {
  return ERROR_NOT_ENOUGH_MEMORY;
}
DWORD NativeNetworkPolicy::Retire(PSID package) try {
  if (!package || !IsValidSid(package))
    return ERROR_INVALID_SID;
  std::vector<BYTE> sid(GetLengthSid(package));
  if (!CopySid(static_cast<DWORD>(sid.size()), sid.data(), package))
    return GetLastError();
  std::lock_guard registry_lock(State::registry_mutex);
  std::shared_ptr<State> state;
  auto found = State::registry.find(sid);
  if (found != State::registry.end())
    state = found->second.lock();
  if (state) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
    if (!QueryInformationJobObject(state->job,
                                   JobObjectBasicAccountingInformation,
                                   &accounting, sizeof(accounting), nullptr))
      return GetLastError();
    if (accounting.ActiveProcesses)
      return ERROR_BUSY;
    {
      std::lock_guard lock(state->mutex);
      state->retired = true;
    }
    if (state->routes) {
      CancelMibChangeNotify2(state->routes);
      state->routes = nullptr;
    }
    if (state->addresses) {
      CancelMibChangeNotify2(state->addresses);
      state->addresses = nullptr;
    }
    if (state->own_engine) {
      FwpmEngineClose0(state->own_engine);
      state->own_engine = nullptr;
    }
  } else {
    state = std::make_shared<State>();
    state->sid = sid;
    const DWORD opened = FwpmEngineOpen0(nullptr, RPC_C_AUTHN_WINNT, nullptr,
                                         nullptr, &state->engine);
    if (opened)
      return opened;
  }
  DWORD status = FwpmTransactionBegin0(state->engine, 0);
  if (!status) {
    status = state->RemoveOld(true);
    if (!status)
      status = FwpmTransactionCommit0(state->engine);
    if (status)
      FwpmTransactionAbort0(state->engine);
  }
  if (!status)
    status = Loopback(package, false);
  if (!status && found != State::registry.end())
    State::registry.erase(found);
  return status;
} catch (const std::bad_alloc &) {
  return ERROR_NOT_ENOUGH_MEMORY;
}
} // namespace gesher::usb_storage
