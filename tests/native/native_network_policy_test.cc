// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "../../compat/framework/app_container.h"
#include "../../compat/usb_storage/native_network_policy.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <fwpmu.h>
#include <sddl.h>
#include <lm.h>
#include <bcrypt.h>
namespace storage = gesher::usb_storage;
namespace container = gesher::appcontainer;
namespace {
HANDLE foreign_engine = nullptr;
UINT64 foreign_filter = 0;
FWP_VALUE0* previous_events = nullptr;
DWORD RestoreNetEvents() {
  if (!previous_events) return ERROR_SUCCESS;
  const DWORD status = FwpmEngineSetOption0(foreign_engine, FWPM_ENGINE_COLLECT_NET_EVENTS, previous_events);
  if (!status) {
    FwpmFreeMemory0(reinterpret_cast<void**>(&previous_events));
    previous_events = nullptr;
  }
  return status;
}
std::wstring other_profile, other_image;
void CleanupOtherProfile() {
  if (other_profile.empty()) return;
  container::Sid sid;
  if (container::ContainerSid(other_profile, &sid) == ERROR_SUCCESS) {
    storage::NativeNetworkPolicy::Retire(sid.value);
    container::Revoke(other_image, sid.value);
  }
  container::DeleteContainerProfile(other_profile);
  other_profile.clear();
  other_image.clear();
}
void CleanupForeignFilter() {
  RestoreNetEvents();
  if (previous_events) {
    FwpmFreeMemory0(reinterpret_cast<void**>(&previous_events));
    previous_events = nullptr;
  }
  if (foreign_filter && foreign_engine)
    FwpmFilterDeleteById0(foreign_engine, foreign_filter);
  if (foreign_engine) FwpmEngineClose0(foreign_engine);
  foreign_filter = 0;
  foreign_engine = nullptr;
}
void DumpFilter(const FWPM_FILTER0& filter, HANDLE token = nullptr) {
  const unsigned long long weight = filter.weight.type == FWP_UINT64 && filter.weight.uint64 ?
      *filter.weight.uint64 : filter.weight.type == FWP_UINT8 ? filter.weight.uint8 : 0;
  std::printf("WFP filter: id=%llu layer=%08lx sublayer=%08lx action=%lu weight-type=%u weight=%llu name=%ls\n",
      static_cast<unsigned long long>(filter.filterId), static_cast<unsigned long>(filter.layerKey.Data1),
      static_cast<unsigned long>(filter.subLayerKey.Data1), static_cast<unsigned long>(filter.action.type),
      static_cast<unsigned>(filter.weight.type), weight, filter.displayData.name ? filter.displayData.name : L"");
  for (UINT32 i = 0; i < filter.numFilterConditions; ++i) {
    const auto& condition = filter.filterCondition[i];
    std::printf("WFP condition: field=%08lx type=%u match=%u\n", static_cast<unsigned long>(condition.fieldKey.Data1),
        static_cast<unsigned>(condition.conditionValue.type), static_cast<unsigned>(condition.matchType));
    if (condition.conditionValue.type == FWP_SID && condition.conditionValue.sid) {
      wchar_t* sid_text = nullptr;
      if (ConvertSidToStringSidW(condition.conditionValue.sid, &sid_text)) {
        std::printf("WFP condition SID: %ls\n", sid_text); LocalFree(sid_text);
      }
      if (token) for (TOKEN_INFORMATION_CLASS group_class : {TokenGroups, TokenRestrictedSids}) {
        std::vector<BYTE> bytes(65536); DWORD moved = 0; bool contains = false;
        const BOOL queried = GetTokenInformation(token, group_class, bytes.data(), static_cast<DWORD>(bytes.size()), &moved);
        if (queried) {
          const auto* groups = reinterpret_cast<TOKEN_GROUPS*>(bytes.data());
          for (DWORD group = 0; group < groups->GroupCount; ++group)
            if (EqualSid(groups->Groups[group].Sid, condition.conditionValue.sid)) contains = true;
        }
        std::printf("WFP actual token SID membership: class=%u query=%d contains=%d\n",
            static_cast<unsigned>(group_class), queried != FALSE, contains);
      }
    }
    if (condition.conditionValue.type == FWP_SECURITY_DESCRIPTOR_TYPE && condition.conditionValue.sd) {
      auto* descriptor = condition.conditionValue.sd->data;
      wchar_t* text = nullptr;
      if (ConvertSecurityDescriptorToStringSecurityDescriptorW(descriptor, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &text, nullptr)) {
        std::printf("WFP condition SD: %ls\n", text); LocalFree(text);
      }
      if (token) {
        HANDLE impersonation = nullptr;
        const BOOL duplicated = DuplicateToken(token, SecurityImpersonation, &impersonation);
        if (duplicated) {
          GENERIC_MAPPING mapping{1, 1, 1, 1};
          alignas(PRIVILEGE_SET) BYTE privileges[1024]{};
          DWORD privilege_bytes = sizeof(privileges), granted = 0; BOOL allowed = FALSE;
          const BOOL checked = AccessCheck(descriptor, impersonation, 1, &mapping,
              reinterpret_cast<PRIVILEGE_SET*>(privileges), &privilege_bytes, &granted, &allowed);
          std::printf("WFP actual token AccessCheck: api=%d allowed=%d granted=%lu error=%lu\n",
              checked != FALSE, allowed != FALSE, granted, checked ? ERROR_SUCCESS : GetLastError());
          // AccessCheck requires owner and group, unlike the WFP DACL value.
          // Reuse the original DACL unchanged and supply only missing metadata.
          // The requested CC bit is not an object-owner implicit access right.
          std::vector<BYTE> user_bytes(65536); DWORD user_size = 0;
          PSID owner = nullptr, group = nullptr; PACL dacl = nullptr, sacl = nullptr;
          BOOL owner_default = FALSE, group_default = FALSE, dacl_present = FALSE,
               dacl_default = FALSE, sacl_present = FALSE, sacl_default = FALSE;
          SECURITY_DESCRIPTOR temporary{};
          const BOOL copied = GetTokenInformation(impersonation, TokenUser, user_bytes.data(),
                  static_cast<DWORD>(user_bytes.size()), &user_size) &&
              GetSecurityDescriptorOwner(descriptor, &owner, &owner_default) &&
              GetSecurityDescriptorGroup(descriptor, &group, &group_default) &&
              GetSecurityDescriptorDacl(descriptor, &dacl_present, &dacl, &dacl_default) &&
              GetSecurityDescriptorSacl(descriptor, &sacl_present, &sacl, &sacl_default) &&
              InitializeSecurityDescriptor(&temporary, SECURITY_DESCRIPTOR_REVISION);
          BOOL prepared = FALSE;
          if (copied) {
            const auto actual_user = reinterpret_cast<TOKEN_USER*>(user_bytes.data())->User.Sid;
            prepared = SetSecurityDescriptorOwner(&temporary, owner ? owner : actual_user, owner_default) &&
                SetSecurityDescriptorGroup(&temporary, group ? group : actual_user, group_default) &&
                SetSecurityDescriptorDacl(&temporary, dacl_present, dacl, dacl_default) &&
                SetSecurityDescriptorSacl(&temporary, sacl_present, sacl, sacl_default) &&
                IsValidSecurityDescriptor(&temporary);
          }
          std::printf("WFP diagnostic SD metadata: original-owner=%d original-group=%d prepared=%d error=%lu\n",
              owner != nullptr, group != nullptr, prepared != FALSE, prepared ? ERROR_SUCCESS : GetLastError());
          if (prepared) {
            privilege_bytes = sizeof(privileges); granted = 0; allowed = FALSE;
            const BOOL normalized = AccessCheck(&temporary, impersonation, 1, &mapping,
                reinterpret_cast<PRIVILEGE_SET*>(privileges), &privilege_bytes, &granted, &allowed);
            std::printf("WFP actual token unchanged-DACL AccessCheck: api=%d allowed=%d granted=%lu error=%lu\n",
                normalized != FALSE, allowed != FALSE, granted, normalized ? ERROR_SUCCESS : GetLastError());
          }
          CloseHandle(impersonation);
        } else std::printf("WFP actual token duplicate error=%lu\n", GetLastError());
      }
    }
  }
}
void DumpOwnedPort(USHORT port, HANDLE token) {
  const GUID sublayer{0x930bc2d6,0x906a,0x46ad,{0x98,0xf4,0xb8,0x8e,0xf2,0x2a,0x17,0x67}};
  HANDLE enumeration = nullptr;
  DWORD status = FwpmFilterCreateEnumHandle0(foreign_engine, nullptr, &enumeration);
  if (status) { std::printf("WFP owned filter enumeration error=%lu\n", status); return; }
  for (unsigned page = 0; page < 64; ++page) {
    FWPM_FILTER0** filters = nullptr; UINT32 count = 0;
    status = FwpmFilterEnum0(foreign_engine, enumeration, 256, &filters, &count);
    if (!status) for (UINT32 i = 0; i < count; ++i) {
      const auto& filter = *filters[i];
      if (std::memcmp(&filter.subLayerKey, &sublayer, sizeof(sublayer))) continue;
      bool selected = false;
      for (UINT32 j = 0; j < filter.numFilterConditions; ++j) {
        const auto& c = filter.filterCondition[j];
        if ((c.fieldKey.Data1 == 0xc35a604d || c.fieldKey.Data1 == 0x0c1ba1af) &&
            c.conditionValue.type == FWP_UINT16 && c.conditionValue.uint16 == port) selected = true;
      }
      if (selected) DumpFilter(filter, token);
    }
    FwpmFreeMemory0(reinterpret_cast<void**>(&filters));
    if (status || !count) break;
  }
  FwpmFilterDestroyEnumHandle0(foreign_engine, enumeration);
}
bool DumpDrops(FILETIME started, USHORT port) {
  bool owned_block = false;
  const ULONGLONG deadline = GetTickCount64() + 2000;
  bool matched = false;
  do {
    FWPM_NET_EVENT_ENUM_TEMPLATE0 query{};
    query.startTime = started; GetSystemTimeAsFileTime(&query.endTime);
    HANDLE enumeration = nullptr;
    const DWORD opened = FwpmNetEventCreateEnumHandle0(foreign_engine, &query, &enumeration);
    if (opened) { std::printf("WFP drop enumeration error=%lu\n", opened); return false; }
    for (unsigned page = 0; page < 64 && GetTickCount64() < deadline; ++page) {
      FWPM_NET_EVENT1** events = nullptr; UINT32 count = 0;
      const DWORD status = FwpmNetEventEnum1(foreign_engine, enumeration, 256, &events, &count);
      if (!status) for (UINT32 i = 0; i < count; ++i) {
        const auto& event = *events[i]; const auto& h = event.header;
        if (h.ipVersion != FWP_IP_VERSION_V4 || h.ipProtocol != IPPROTO_TCP ||
            (h.localPort != port && h.remotePort != port && ntohs(h.localPort) != port && ntohs(h.remotePort) != port) ||
            (h.localAddrV4 != 0x7f000001 && h.localAddrV4 != 0x0100007f &&
             h.remoteAddrV4 != 0x7f000001 && h.remoteAddrV4 != 0x0100007f)) continue;
        matched = true;
        std::printf("WFP actual tuple event: type=%u local=%08lx:%u remote=%08lx:%u\n",
            static_cast<unsigned>(event.type), static_cast<unsigned long>(h.localAddrV4), h.localPort,
            static_cast<unsigned long>(h.remoteAddrV4), h.remotePort);
        if (event.type == FWPM_NET_EVENT_TYPE_CLASSIFY_DROP && event.classifyDrop) {
          const auto& drop = *event.classifyDrop;
          std::printf("WFP actual classify drop: filter=%llu layer-id=%u direction=%lu loopback=%d\n",
              static_cast<unsigned long long>(drop.filterId), drop.layerId, static_cast<unsigned long>(drop.msFwpDirection), drop.isLoopback != FALSE);
          FWPM_FILTER0* filter = nullptr;
          const DWORD found = FwpmFilterGetById0(foreign_engine, drop.filterId, &filter);
          if (!found) {
            DumpFilter(*filter);
            const GUID own_sublayer{0x930bc2d6,0x906a,0x46ad,{0x98,0xf4,0xb8,0x8e,0xf2,0x2a,0x17,0x67}};
            const GUID connect_layer{0xc38d57d1,0x05a7,0x4c33,{0x90,0x4f,0x7f,0xbc,0xee,0xe6,0x0e,0x82}};
            owned_block = owned_block || (!std::memcmp(&filter->subLayerKey, &own_sublayer, sizeof(GUID)) &&
                !std::memcmp(&filter->layerKey, &connect_layer, sizeof(GUID)) &&
                filter->action.type == FWP_ACTION_BLOCK && filter->weight.type == FWP_UINT64 &&
                filter->weight.uint64 && *filter->weight.uint64 == 32);
          }
          else std::printf("WFP dropped-filter lookup error=%lu\n", found);
          FwpmFreeMemory0(reinterpret_cast<void**>(&filter));
        }
      }
      FwpmFreeMemory0(reinterpret_cast<void**>(&events));
      if (status || !count) break;
    }
    FwpmNetEventDestroyEnumHandle0(foreign_engine, enumeration);
    if (!owned_block) Sleep(100);
  } while (!owned_block && GetTickCount64() < deadline);
  std::printf("WFP bounded actual tuple events: matched=%d\n", matched);
  std::fflush(stdout);
  return owned_block;
}
}
void Check(bool result, const char *label) {
  if (!result) {
    std::fprintf(stderr, "FAIL %s win32=%lu winsock=%d\n", label,
                 GetLastError(), WSAGetLastError());
    std::exit(1);
  }
}

namespace {
std::wstring alternate_account;
HANDLE alternate_logon = nullptr, alternate_lowbox = nullptr, alternate_impersonation = nullptr;
HANDLE previous_thread_token = nullptr;
bool alternate_active = false;
UINT64 alternate_filters[2]{};
void CleanupAlternateUser() {
  // Check exits the process: cleanup cannot rely on automatic destructors.
  if (alternate_active) {
    const BOOL restored = previous_thread_token ? SetThreadToken(nullptr, previous_thread_token) : RevertToSelf();
    if (!restored && !RevertToSelf()) TerminateProcess(GetCurrentProcess(), GetLastError());
    alternate_active = false;
  }
  for (auto& filter : alternate_filters) {
    if (filter && foreign_engine) FwpmFilterDeleteById0(foreign_engine, filter);
    filter = 0;
  }
  for (HANDLE* token : {&alternate_impersonation, &alternate_lowbox, &alternate_logon, &previous_thread_token}) {
    if (*token) CloseHandle(*token);
    *token = nullptr;
  }
  if (!alternate_account.empty()) NetUserDel(nullptr, alternate_account.c_str());
  alternate_account.clear();
}
void AlternateUserControl(PSID package, PSID private_user, PSID internet, PSID lan, USHORT owned_port) {
  Check(std::atexit(CleanupAlternateUser) == 0, "alternate-user-cleanup-registration");
  BYTE random[24]{};
  Check(BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0,
        "alternate-account-random");
  const wchar_t hex[] = L"0123456789abcdef";
  std::wstring account = L"GshWfp";
  for (unsigned i = 0; i < 6; ++i) {
    account += hex[random[i] >> 4]; account += hex[random[i] & 15];
  }
  std::wstring password = L"G!7a";
  for (BYTE value : random) { password += hex[value >> 4]; password += hex[value & 15]; }
  SecureZeroMemory(random, sizeof(random));
  USER_INFO_1 info{};
  info.usri1_name = account.data(); info.usri1_password = password.data();
  info.usri1_priv = USER_PRIV_USER; info.usri1_flags = UF_SCRIPT | UF_DONT_EXPIRE_PASSWD;
  DWORD parameter = 0;
  const DWORD created = NetUserAdd(nullptr, 1, reinterpret_cast<BYTE*>(&info), &parameter);
  SetLastError(created);
  Check(created == NERR_Success, "actual-alternate-account-create");
  alternate_account = account;
  const BOOL logged_on = LogonUserW(account.c_str(), L".", password.c_str(), LOGON32_LOGON_INTERACTIVE,
                                    LOGON32_PROVIDER_DEFAULT, &alternate_logon);
  const DWORD logon_status = logged_on ? ERROR_SUCCESS : GetLastError();
  SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
  SetLastError(logon_status);
  Check(logged_on, "actual-alternate-account-logon");
  using CreateLowbox = LONG(NTAPI*)(PHANDLE, HANDLE, ACCESS_MASK, PVOID, PSID, DWORD,
                                   PSID_AND_ATTRIBUTES, DWORD, PHANDLE);
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  const auto create = ntdll ? reinterpret_cast<CreateLowbox>(
      reinterpret_cast<void*>(GetProcAddress(ntdll, "NtCreateLowBoxToken"))) : nullptr;
  Check(create != nullptr, "actual-alternate-lowbox-api");
  SID_AND_ATTRIBUTES caps[]{{internet, SE_GROUP_ENABLED}, {lan, SE_GROUP_ENABLED}};
  const LONG lowbox_status = create(&alternate_lowbox, alternate_logon, TOKEN_ALL_ACCESS,
                                    nullptr, package, 2, caps, 0, nullptr);
  std::printf("WFP actual alternate user lowbox: ntstatus=0x%08lx\n", static_cast<unsigned long>(lowbox_status));
  SetLastError(static_cast<DWORD>(lowbox_status));
  Check(lowbox_status >= 0 && alternate_lowbox, "actual-alternate-lowbox-token");
  Check(DuplicateTokenEx(alternate_lowbox, TOKEN_QUERY | TOKEN_IMPERSONATE, nullptr,
                        SecurityImpersonation, TokenImpersonation, &alternate_impersonation),
        "actual-alternate-impersonation-token");
  std::vector<BYTE> actual_user(65536), actual_package(65536);
  DWORD moved = 0, contained = 0;
  Check(GetTokenInformation(alternate_impersonation, TokenUser, actual_user.data(),
          static_cast<DWORD>(actual_user.size()), &moved) &&
        !EqualSid(reinterpret_cast<TOKEN_USER*>(actual_user.data())->User.Sid, private_user),
        "actual-alternate-windows-user-differs");
  const PSID wrong_user = reinterpret_cast<TOKEN_USER*>(actual_user.data())->User.Sid;
  Check(GetTokenInformation(alternate_impersonation, TokenIsAppContainer, &contained, sizeof(contained), &moved) && contained &&
        GetTokenInformation(alternate_impersonation, TokenAppContainerSid, actual_package.data(),
          static_cast<DWORD>(actual_package.size()), &moved) &&
        EqualSid(reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION*>(actual_package.data())->TokenAppContainer, package),
        "actual-alternate-user-same-AppContainer");
  wchar_t *user_text = nullptr, *package_text = nullptr;
  Check(ConvertSidToStringSidW(wrong_user, &user_text) && ConvertSidToStringSidW(package, &package_text),
        "alternate-control-sid-text");
  const auto sddl = L"O:SYG:SYD:(A;;CC;;;" + std::wstring(user_text) + L")(A;;CC;;;" + package_text + L")";
  LocalFree(user_text); LocalFree(package_text);
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  Check(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr),
        "alternate-control-user-and-package-descriptor");
  SOCKET ordinary = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  Check(ordinary != INVALID_SOCKET, "alternate-ordinary-listener");
  BOOL exclusive = TRUE;
  sockaddr_in address{}; address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Check(!setsockopt(ordinary, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<char*>(&exclusive), sizeof(exclusive)) &&
        !bind(ordinary, reinterpret_cast<sockaddr*>(&address), sizeof(address)) && !listen(ordinary, 1),
        "alternate-ordinary-listener-bind");
  int address_size = sizeof(address);
  Check(!getsockname(ordinary, reinterpret_cast<sockaddr*>(&address), &address_size), "alternate-control-port");
  FWPM_FILTER_CONDITION0 conditions[6]{};
  conditions[0].fieldKey = GUID{0x632ce23b,0x5167,0x435c,{0x86,0xd7,0xe9,0x03,0x68,0x4a,0xa8,0x0c}};
  conditions[0].matchType = FWP_MATCH_FLAGS_ALL_SET;
  conditions[0].conditionValue.type = FWP_UINT32; conditions[0].conditionValue.uint32 = FWP_CONDITION_FLAG_IS_LOOPBACK;
  conditions[1].fieldKey = GUID{0xb235ae9a,0x1d64,0x49b8,{0xa4,0x4c,0x5f,0xf3,0xd9,0x09,0x50,0x45}};
  conditions[1].matchType = FWP_MATCH_EQUAL;
  FWP_V4_ADDR_AND_MASK loopback{0x7f000001, 0xffffffff};
  conditions[1].conditionValue.type = FWP_V4_ADDR_MASK; conditions[1].conditionValue.v4AddrMask = &loopback;
  conditions[2].fieldKey = GUID{0xc35a604d,0xd22b,0x4e1a,{0x91,0xb4,0x68,0xf6,0x74,0xee,0x67,0x4b}};
  conditions[2].matchType = FWP_MATCH_EQUAL;
  conditions[2].conditionValue.type = FWP_UINT16; conditions[2].conditionValue.uint16 = ntohs(address.sin_port);
  conditions[3].fieldKey = GUID{0x3971ef2b,0x623e,0x4f9a,{0x8c,0xb1,0x6e,0x79,0xb8,0x06,0xb9,0xa7}};
  conditions[3].matchType = FWP_MATCH_EQUAL;
  conditions[3].conditionValue.type = FWP_UINT8; conditions[3].conditionValue.uint8 = IPPROTO_TCP;
  conditions[4].fieldKey = GUID{0x71bc78fa,0xf17c,0x4997,{0xa6,0x02,0x6a,0xbb,0x26,0x1f,0x35,0x1c}};
  conditions[4].matchType = FWP_MATCH_EQUAL;
  conditions[4].conditionValue.type = FWP_SID; conditions[4].conditionValue.sid = reinterpret_cast<SID*>(package);
  conditions[5].fieldKey = GUID{0xaf043a0a,0xb34d,0x4f86,{0x97,0x9c,0xc9,0x03,0x71,0xaf,0x6e,0x66}};
  conditions[5].matchType = FWP_MATCH_EQUAL;
  FWP_BYTE_BLOB sd{GetSecurityDescriptorLength(descriptor), reinterpret_cast<BYTE*>(descriptor)};
  conditions[5].conditionValue.type = FWP_SECURITY_DESCRIPTOR_TYPE; conditions[5].conditionValue.sd = &sd;
  FWPM_FILTER0 control{};
  control.layerKey = GUID{0xc38d57d1,0x05a7,0x4c33,{0x90,0x4f,0x7f,0xbc,0xee,0xe6,0x0e,0x82}};
  control.subLayerKey = GUID{0x930bc2d6,0x906a,0x46ad,{0x98,0xf4,0xb8,0x8e,0xf2,0x2a,0x17,0x67}};
  control.filterCondition = conditions; control.numFilterConditions = 4;
  UINT64 weight = 20; control.weight.type = FWP_UINT64; control.weight.uint64 = &weight;
  control.action.type = FWP_ACTION_BLOCK;
  control.displayData.name = const_cast<wchar_t*>(L"Gesher CI alternate effective identity block control");
  DWORD added = FwpmFilterAdd0(foreign_engine, &control, nullptr, &alternate_filters[0]);
  SetLastError(added); Check(added == ERROR_SUCCESS, "alternate-control-block20");
  weight = 24; control.numFilterConditions = 6; control.action.type = FWP_ACTION_PERMIT;
  control.displayData.name = const_cast<wchar_t*>(L"Gesher CI exact alternate effective user and package positive");
  added = FwpmFilterAdd0(foreign_engine, &control, nullptr, &alternate_filters[1]);
  LocalFree(descriptor);
  SetLastError(added); Check(added == ERROR_SUCCESS, "alternate-control-permit24");
  if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY | TOKEN_IMPERSONATE, TRUE, &previous_thread_token))
    Check(GetLastError() == ERROR_NO_TOKEN, "retain-original-thread-token");
  const auto connect_as_alternate = [&](USHORT port, bool expected) {
    Check(SetThreadToken(nullptr, alternate_impersonation), "set-actual-alternate-lowbox-impersonation");
    alternate_active = true;
    // Every actual socket is CREATED while the verified foreign lowbox token
    // is effective; an inherited socket would not establish this boundary.
    SOCKET client = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, 0);
    int failure = client == INVALID_SOCKET ? WSAGetLastError() : 0;
    bool connected = false; int sent = 0;
    FILETIME started{}; GetSystemTimeAsFileTime(&started);
    if (client != INVALID_SOCKET) {
      u_long nonblocking = 1;
      if (!ioctlsocket(client, FIONBIO, &nonblocking)) {
        sockaddr_in remote{}; remote.sin_family = AF_INET;
        remote.sin_addr.s_addr = htonl(INADDR_LOOPBACK); remote.sin_port = htons(port);
        connected = !connect(client, reinterpret_cast<sockaddr*>(&remote), sizeof(remote));
        failure = connected ? 0 : WSAGetLastError();
        if (!connected && failure == WSAEWOULDBLOCK) {
          fd_set writable, errors; FD_ZERO(&writable); FD_ZERO(&errors);
          FD_SET(client, &writable); FD_SET(client, &errors);
          timeval limit{5, 0};
          const int ready = select(0, nullptr, &writable, &errors, &limit);
          int bytes = sizeof(failure);
          if (ready > 0 && !getsockopt(client, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&failure), &bytes))
            connected = !failure;
          else failure = ready == 0 ? WSAETIMEDOUT : WSAGetLastError();
        }
        if (connected) sent = send(client, "N", 1, 0);
      } else failure = WSAGetLastError();
    }
    const BOOL restored = previous_thread_token ? SetThreadToken(nullptr, previous_thread_token) : RevertToSelf();
    if (!restored) {
      const DWORD restore_error = GetLastError();
      // Never run account/filter cleanup with foreign authority.
      if (!RevertToSelf()) TerminateProcess(GetCurrentProcess(), restore_error);
      alternate_active = false;
      SetLastError(restore_error); Check(false, "restore-original-thread-authority");
    }
    alternate_active = false;
    HANDLE restored_token = nullptr;
    const BOOL has_token = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &restored_token);
    const DWORD restored_error = has_token ? ERROR_SUCCESS : GetLastError();
    bool same_token = false;
    if (previous_thread_token && has_token) {
      TOKEN_STATISTICS before{}, after{}; DWORD token_bytes = 0;
      same_token = GetTokenInformation(previous_thread_token, TokenStatistics, &before, sizeof(before), &token_bytes) &&
          GetTokenInformation(restored_token, TokenStatistics, &after, sizeof(after), &token_bytes) &&
          before.TokenId.LowPart == after.TokenId.LowPart && before.TokenId.HighPart == after.TokenId.HighPart;
    }
    if (restored_token) CloseHandle(restored_token);
    Check(previous_thread_token ? same_token : (!has_token && restored_error == ERROR_NO_TOKEN),
          "checked-original-thread-token-restoration");
    std::printf("WFP actual alternate-user socket: expected=%d connected=%d error=%d port=%u same-package=1 different-user=1\n",
                expected, connected, failure, port);
    if (client != INVALID_SOCKET) Check(!closesocket(client), "alternate-actual-client-close");
    if (!expected) Check(DumpDrops(started, port), "alternate-user-denied-by-owned-block32");
    Check(connected == expected && (connected ? sent == 1 : failure == WSAEACCES), "actual-alternate-effective-identity-policy");
    if (expected) {
      fd_set readable; FD_ZERO(&readable); FD_SET(ordinary, &readable);
      timeval acceptance_limit{5, 0};
      Check(select(0, &readable, nullptr, nullptr, &acceptance_limit) > 0,
            "alternate-positive-accept-ready");
      SOCKET accepted = accept(ordinary, nullptr, nullptr);
      Check(accepted != INVALID_SOCKET, "alternate-positive-accept");
      const DWORD receive_limit = 5000;
      Check(!setsockopt(accepted, SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<const char*>(&receive_limit), sizeof(receive_limit)),
            "alternate-positive-bounded-receive");
      char value = 0;
      Check(recv(accepted, &value, 1, 0) == 1 && value == 'N', "alternate-positive-actual-payload");
      Check(!closesocket(accepted), "alternate-accepted-close");
    }
  };
  connect_as_alternate(ntohs(address.sin_port), true);
  connect_as_alternate(owned_port, false);
  Check(!closesocket(ordinary), "alternate-ordinary-listener-close");
  for (auto& filter : alternate_filters) {
    const DWORD removed = FwpmFilterDeleteById0(foreign_engine, filter);
    SetLastError(removed); Check(removed == ERROR_SUCCESS, "alternate-exact-filter-cleanup"); filter = 0;
  }
  for (HANDLE* handle : {&alternate_impersonation, &alternate_lowbox, &alternate_logon, &previous_thread_token}) {
    if (*handle) Check(CloseHandle(*handle), "alternate-token-close");
    *handle = nullptr;
  }
  const DWORD deleted = NetUserDel(nullptr, alternate_account.c_str());
  SetLastError(deleted); Check(deleted == NERR_Success, "actual-alternate-account-delete");
  alternate_account.clear();
  std::puts("WFP actual effective-token intersection: foreign Windows user/same package ordinary positive, owned block32 negative; no foreign-user process launch claimed");
}
}

int wmain(int argc, wchar_t **argv) {
  WSADATA data{};
  Check(!WSAStartup(MAKEWORD(2, 2), &data), "winsock");
  const bool isolation_baseline = argc == 4 && std::wstring_view(argv[1]) == L"--isolation-baseline";
  if (argc == 4 && (std::wstring_view(argv[1]) == L"--probe" || isolation_baseline)) {
    SOCKET socket =
        WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, 0);
    Check(socket != INVALID_SOCKET, "actual-native-child-socket");
    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    remote.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    remote.sin_port =
        htons(static_cast<u_short>(wcstoul(argv[2], nullptr, 10)));
    if (isolation_baseline) {
      Check(std::wstring_view(argv[3]) == L"0", "unconfigured-baseline-expects-no-connection");
      u_long nonblocking = 1;
      Check(!ioctlsocket(socket, FIONBIO, &nonblocking), "unconfigured-baseline-native-nonblocking-socket");
      const ULONGLONG started = GetTickCount64();
      bool connected = connect(socket, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) == 0;
      int error = connected ? 0 : WSAGetLastError();
      bool pending_timeout = false;
      if (!connected && error == WSAEWOULDBLOCK) {
        fd_set writable, failed;
        FD_ZERO(&writable); FD_SET(socket, &writable);
        FD_ZERO(&failed); FD_SET(socket, &failed);
        timeval timeout{4, 0};
        const int ready = select(0, nullptr, &writable, &failed, &timeout);
        Check(ready != SOCKET_ERROR, "unconfigured-baseline-select-completes-within-budget");
        pending_timeout = ready == 0;
        if (ready > 0) {
          int bytes = sizeof(error);
          Check(!getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &bytes) &&
              bytes == static_cast<int>(sizeof(error)), "unconfigured-baseline-actual-completion-error");
          connected = FD_ISSET(socket, &writable) && error == 0;
        }
      }
      std::printf("Unconfigured lowbox actual bounded connect: connected=%d error=%d pending_timeout=%d elapsed_ms=%llu port=%u\n",
          connected, error, pending_timeout, static_cast<unsigned long long>(GetTickCount64() - started), ntohs(remote.sin_port));
      std::fflush(stdout);
      Check(!connected && (error == WSAEACCES || pending_timeout), "unconfigured-baseline-no-connection-observed");
      Check(!closesocket(socket), "unconfigured-baseline-pending-socket-closed-before-exit");
      WSACleanup();
      return 0;
    }
    std::printf("WFP actual native child before connect: port=%u\n", ntohs(remote.sin_port));
    std::fflush(stdout);
    const bool allowed = connect(socket, reinterpret_cast<sockaddr *>(&remote),
                                 sizeof(remote)) == 0;
    const int status = WSAGetLastError();
    const bool expected = std::wstring_view(argv[3]) == L"1";
    std::printf("WFP actual native child connect: expected=%d connected=%d error=%d port=%u\n",
                expected, allowed, allowed ? 0 : status, ntohs(remote.sin_port));
    std::fflush(stdout);
    Check(allowed == expected && (allowed || status == WSAEACCES),
          "kernel-native-connect-policy");
    if (allowed)
      Check(send(socket, "N", 1, 0) == 1, "native-payload");
    closesocket(socket);
    WSACleanup();
    return 0;
  }
  Check(argc == 1, "arguments");
  {
    HANDLE engine = nullptr, enumeration = nullptr;
    const DWORD opened = FwpmEngineOpen0(nullptr, RPC_C_AUTHN_WINNT, nullptr, nullptr, &engine);
    SetLastError(opened);
    Check(opened == ERROR_SUCCESS, "real-enumeration-engine");
    FWPM_FILTER_ENUM_TEMPLATE0 invalid{};
    invalid.enumType = FWP_FILTER_ENUM_FULLY_CONTAINED;
    invalid.actionMask = ~UINT32{0};
    const DWORD old_status = FwpmFilterCreateEnumHandle0(engine, &invalid, &enumeration);
    if (enumeration) FwpmFilterDestroyEnumHandle0(engine, enumeration);
    enumeration = nullptr;
    const DWORD corrected = FwpmFilterCreateEnumHandle0(engine, nullptr, &enumeration);
    if (enumeration) FwpmFilterDestroyEnumHandle0(engine, enumeration);
    FwpmEngineClose0(engine);
    SetLastError(old_status);
    Check(old_status == static_cast<DWORD>(FWP_E_LAYER_NOT_FOUND), "old-null-layer-template-rejected");
    SetLastError(corrected);
    Check(corrected == ERROR_SUCCESS, "actual-all-layer-enumeration");
    std::printf("WFP actual enumeration: old-null-layer=0x%08lx corrected-null-template=0x%08lx\n",
                old_status, corrected);
  }
  wchar_t image[32768]{};
  Check(GetModuleFileNameW(nullptr, image, 32768), "image");
  const auto name =
      L"Gesher.NetworkPolicy.CI." + std::to_wstring(GetCurrentProcessId());
  container::Sid package, internet, lan;
  Check(container::EnsureProfile(name, name, &package) == ERROR_SUCCESS,
        "profile");
  Check(container::CapabilitySid(L"internetClient", &internet) == ERROR_SUCCESS,
        "internet-capability");
  Check(container::CapabilitySid(L"privateNetworkClientServer", &lan) ==
            ERROR_SUCCESS,
        "lan-capability");
  Check(container::Grant(image, package.value,
                         FILE_GENERIC_READ | FILE_GENERIC_EXECUTE,
                         false) == ERROR_SUCCESS,
        "image-acl");
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  Check(job, "job");
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  Check(SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                sizeof(limits)),
        "job-lifetime");
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  Check(listener != INVALID_SOCKET, "native-listener");
  BOOL exclusive = TRUE;
  Check(!setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                    reinterpret_cast<char *>(&exclusive), sizeof(exclusive)),
        "exclusive-port");
  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Check(!bind(listener, reinterpret_cast<sockaddr *>(&local), sizeof(local)) &&
            !listen(listener, 8),
        "listen");
  int size = sizeof(local);
  Check(!getsockname(listener, reinterpret_cast<sockaddr *>(&local), &size),
        "port");
  HANDLE token = nullptr;
  Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token), "user-token");
  std::vector<BYTE> user(65536); DWORD user_bytes = 0;
  Check(GetTokenInformation(token, TokenUser, user.data(), static_cast<DWORD>(user.size()), &user_bytes), "actual-user");
  CloseHandle(token);
  const auto private_user = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
  std::unique_ptr<storage::NativeNetworkPolicy> policy;
  const auto configure = [&](bool host, bool private_network) {
    const DWORD status = storage::NativeNetworkPolicy::Create(
        package.value, private_user, image, {true, private_network, host}, job, &policy);
    SetLastError(status);
    Check(status == ERROR_SUCCESS, "actual-WFP-configure");
    if (foreign_filter) {
      FWPM_FILTER0* retained = nullptr;
      const DWORD found = FwpmFilterGetById0(foreign_engine, foreign_filter, &retained);
      if (retained) FwpmFreeMemory0(reinterpret_cast<void**>(&retained));
      SetLastError(found);
      Check(found == ERROR_SUCCESS, "refresh-preserves-foreign-package-filter");
    }
  };
  const auto probe = [&](bool allowed, PSID client_package = nullptr, bool native = false,
                         SOCKET destination = INVALID_SOCKET) {
    const SOCKET selected_listener = destination == INVALID_SOCKET ? listener : destination;
    sockaddr_in selected_address{};
    int selected_size = sizeof(selected_address);
    Check(!getsockname(selected_listener, reinterpret_cast<sockaddr*>(&selected_address), &selected_size),
          "actual-selected-listener");
    SID_AND_ATTRIBUTES caps[] = {{internet.value, SE_GROUP_ENABLED},
                                 {lan.value, SE_GROUP_ENABLED}};
    const PSID selected_package = client_package ? client_package : package.value;
    SECURITY_CAPABILITIES capabilities{selected_package, caps, 2, 0};
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<BYTE> attributes(bytes);
    auto *list =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    Check(InitializeProcThreadAttributeList(list, 1, 0, &bytes), "attributes");
    Check(UpdateProcThreadAttribute(
              list, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
              &capabilities, sizeof(capabilities), nullptr, nullptr),
          "lowbox-attributes");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = native ? sizeof(STARTUPINFOW) : sizeof(startup);
    startup.lpAttributeList = native ? nullptr : list;
    auto command = L"\"" + std::wstring(image) + L"\" --probe " +
                   std::to_wstring(ntohs(selected_address.sin_port)) +
                   (allowed ? L" 1" : L" 0");
    PROCESS_INFORMATION process{};
    Check(CreateProcessW(image, command.data(), nullptr, nullptr, FALSE,
                         (native ? 0 : EXTENDED_STARTUPINFO_PRESENT) | CREATE_SUSPENDED,
                         nullptr, nullptr, &startup.StartupInfo, &process),
          native ? "actual-native-broker-process" : "actual-AppContainer-process");
    DeleteProcThreadAttributeList(list);
    Check(AssignProcessToJobObject(job, process.hProcess), "child-job");
    HANDLE child_token = nullptr;
    Check(OpenProcessToken(process.hProcess, TOKEN_QUERY | TOKEN_DUPLICATE, &child_token), "retained-child-token");
    DWORD contained = 0, token_bytes = 0;
    Check(GetTokenInformation(child_token, TokenIsAppContainer, &contained, sizeof(contained), &token_bytes)
              && bool(contained) == !native, "actual-child-container-kind");
    std::vector<BYTE> child_user(65536), child_package(65536);
    Check(GetTokenInformation(child_token, TokenUser, child_user.data(), static_cast<DWORD>(child_user.size()), &token_bytes)
              && EqualSid(reinterpret_cast<TOKEN_USER*>(child_user.data())->User.Sid, private_user),
          "actual-child-private-user");
    if (!native)
      Check(GetTokenInformation(child_token, TokenAppContainerSid, child_package.data(), static_cast<DWORD>(child_package.size()), &token_bytes)
                && EqualSid(reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION*>(child_package.data())->TokenAppContainer, selected_package),
            "actual-selected-child-package");
    std::printf("WFP actual probe: expected=%d native=%d port=%u\n", allowed, native, ntohs(selected_address.sin_port));
    if (allowed) DumpOwnedPort(ntohs(selected_address.sin_port), child_token);
    Check(CloseHandle(child_token), "child-token-close");
    FILETIME started{}; GetSystemTimeAsFileTime(&started);
    Check(ResumeThread(process.hThread) != DWORD(-1), "resume");
    CloseHandle(process.hThread);
    Check(WaitForSingleObject(process.hProcess, 15000) == WAIT_OBJECT_0,
          "native-child-exit");
    DWORD exit = 1;
    const BOOL obtained = GetExitCodeProcess(process.hProcess, &exit);
    if (!obtained || exit != 0) DumpDrops(started, ntohs(selected_address.sin_port));
    Check(obtained && exit == 0, "native-child-result");
    CloseHandle(process.hProcess);
    if (allowed) {
      SOCKET peer = accept(selected_listener, nullptr, nullptr);
      Check(peer != INVALID_SOCKET, "real-native-accept");
      char value = 0;
      Check(recv(peer, &value, 1, 0) == 1 && value == 'N',
            "real-native-payload");
      closesocket(peer);
    }
  };
  configure(false, false);
  // A persistent rule in Gesher's sublayer for a different package must
  // survive every refresh and retirement. It targets an unused derived SID.
  Check(std::atexit(CleanupForeignFilter) == 0, "foreign-filter-cleanup-registration");
  const DWORD foreign_opened = FwpmEngineOpen0(nullptr, RPC_C_AUTHN_WINNT, nullptr, nullptr, &foreign_engine);
  SetLastError(foreign_opened);
  Check(foreign_opened == ERROR_SUCCESS, "foreign-filter-engine");
  const DWORD option_read = FwpmEngineGetOption0(foreign_engine, FWPM_ENGINE_COLLECT_NET_EVENTS, &previous_events);
  SetLastError(option_read);
  Check(option_read == ERROR_SUCCESS, "capture-original-net-event-option");
  FWP_VALUE0 collect{}; collect.type = FWP_UINT32; collect.uint32 = 1;
  const DWORD collecting = FwpmEngineSetOption0(foreign_engine, FWPM_ENGINE_COLLECT_NET_EVENTS, &collect);
  SetLastError(collecting);
  Check(collecting == ERROR_SUCCESS, "actual-net-event-collection");
  container::Sid foreign_package;
  Check(container::ContainerSid(name + L".Foreign", &foreign_package) == ERROR_SUCCESS, "foreign-package-sid");
  const GUID connect4{0xc38d57d1,0x05a7,0x4c33,{0x90,0x4f,0x7f,0xbc,0xee,0xe6,0x0e,0x82}};
  const GUID sublayer{0x930bc2d6,0x906a,0x46ad,{0x98,0xf4,0xb8,0x8e,0xf2,0x2a,0x17,0x67}};
  FWPM_FILTER_CONDITION0 foreign_condition{};
  foreign_condition.fieldKey = GUID{0x71bc78fa,0xf17c,0x4997,{0xa6,0x02,0x6a,0xbb,0x26,0x1f,0x35,0x1c}};
  foreign_condition.matchType = FWP_MATCH_EQUAL;
  foreign_condition.conditionValue.type = FWP_SID;
  foreign_condition.conditionValue.sid = reinterpret_cast<SID*>(foreign_package.value);
  FWPM_FILTER0 sentinel{};
  sentinel.displayData.name = const_cast<wchar_t*>(L"Gesher isolated foreign package preservation control");
  sentinel.flags = 1; // FWPM_FILTER_FLAG_PERSISTENT
  sentinel.layerKey = connect4;
  sentinel.subLayerKey = sublayer;
  sentinel.action.type = FWP_ACTION_BLOCK;
  sentinel.numFilterConditions = 1;
  sentinel.filterCondition = &foreign_condition;
  const DWORD added = FwpmFilterAdd0(foreign_engine, &sentinel, nullptr, &foreign_filter);
  SetLastError(added);
  Check(added == ERROR_SUCCESS, "foreign-persistent-filter");
  {
    // Compare the old invalid package field and the typed native null SID
    // inside an aborted transaction. Port zero prevents a probe rule from
    // matching an actual connection even if a platform accepted the old type.
    FWPM_FILTER_CONDITION0 conditions[2]{};
    conditions[0] = foreign_condition;
    conditions[0].conditionValue = {};
    conditions[0].conditionValue.type = FWP_EMPTY;
    conditions[1].fieldKey = GUID{0xc35a604d,0xd22b,0x4e1a,{0x91,0xb4,0x68,0xf6,0x74,0xee,0x67,0x4b}};
    conditions[1].matchType = FWP_MATCH_EQUAL;
    conditions[1].conditionValue.type = FWP_UINT16;
    conditions[1].conditionValue.uint16 = 0;
    FWPM_FILTER0 probe_filter = sentinel;
    probe_filter.numFilterConditions = 2;
    probe_filter.filterCondition = conditions;
    alignas(SID) BYTE native_sid[SECURITY_MAX_SID_SIZE]{};
    DWORD native_bytes = sizeof(native_sid);
    Check(CreateWellKnownSid(WinNullSid, nullptr, native_sid, &native_bytes), "actual-native-null-sid");
    DWORD transaction = FwpmTransactionBegin0(foreign_engine, 0);
    SetLastError(transaction);
    Check(transaction == ERROR_SUCCESS, "package-type-control-transaction");
    UINT64 probe_id = 0;
    const DWORD empty_status = FwpmFilterAdd0(foreign_engine, &probe_filter, nullptr, &probe_id);
    conditions[0].conditionValue.type = FWP_SID;
    conditions[0].conditionValue.sid = reinterpret_cast<SID*>(native_sid);
    probe_id = 0;
    const DWORD typed_status = FwpmFilterAdd0(foreign_engine, &probe_filter, nullptr, &probe_id);
    const DWORD aborted = FwpmTransactionAbort0(foreign_engine);
    std::printf("WFP actual package type: old-empty=0x%08lx typed-null-sid=0x%08lx abort=0x%08lx\n",
                empty_status, typed_status, aborted);
    SetLastError(empty_status);
    Check(empty_status == static_cast<DWORD>(FWP_E_TYPE_MISMATCH), "old-empty-package-type-rejected");
    SetLastError(typed_status);
    Check(typed_status == ERROR_SUCCESS, "typed-native-package-condition");
    SetLastError(aborted);
    Check(aborted == ERROR_SUCCESS, "package-type-controls-rolled-back");
  }
  probe(false);
  configure(false, true);
  probe(false); // Even a Windows LAN cap cannot bypass the host boundary.
  gesher::loopback_relay::Endpoint own{};
  own.family = 4;
  own.port = ntohs(local.sin_port);
  own.address[0] = 127;
  own.address[3] = 1;
  const DWORD published = storage::NativeNetworkPolicy::OwnEndpoint(package.value, own, true, true);
  std::printf("WFP actual owned endpoint: publish=0x%08lx family=%lu port=%u\n",
              published, static_cast<unsigned long>(own.family), static_cast<unsigned>(own.port));
  std::fflush(stdout);
  SetLastError(published);
  Check(published == ERROR_SUCCESS, "owned-endpoint-publish");
  probe(true, nullptr, true);
  probe(true);
  Check(std::atexit(CleanupOtherProfile) == 0, "other-package-cleanup-registration");
  const auto other_name = name + L".OtherClient";
  container::Sid other_package;
  Check(container::EnsureProfile(other_name, other_name, &other_package) == ERROR_SUCCESS,
        "other-AppContainer-profile");
  other_profile = other_name;
  other_image = image;
  Check(!EqualSid(other_package.value, package.value) && !EqualSid(other_package.value, foreign_package.value),
        "other-package-has-distinct-actual-sid");
  Check(container::Grant(image, other_package.value, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, false) == ERROR_SUCCESS,
        "same-image-other-package-acl");
  std::unique_ptr<storage::NativeNetworkPolicy> other_policy;
  const DWORD other_configured = storage::NativeNetworkPolicy::Create(
      other_package.value, private_user, image, {true, true, true}, job, &other_policy);
  SetLastError(other_configured);
  Check(other_configured == ERROR_SUCCESS, "other-package-real-host-loopback-grant");
  SOCKET ordinary_listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  Check(ordinary_listener != INVALID_SOCKET, "ordinary-positive-control-listener");
  sockaddr_in ordinary_address = local;
  ordinary_address.sin_port = 0;
  Check(!setsockopt(ordinary_listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<char*>(&exclusive), sizeof(exclusive)) &&
            !bind(ordinary_listener, reinterpret_cast<sockaddr*>(&ordinary_address), sizeof(ordinary_address)) &&
            !listen(ordinary_listener, 1), "ordinary-positive-control-bind");
  probe(true, other_package.value, false, ordinary_listener);
  Check(!closesocket(ordinary_listener), "ordinary-listener-cleanup");
  probe(false, other_package.value);
  const DWORD other_retired = storage::NativeNetworkPolicy::Retire(other_package.value);
  SetLastError(other_retired);
  Check(other_retired == ERROR_SUCCESS, "other-package-policy-and-exemption-cleanup");
  other_policy.reset();
  Check(container::Revoke(image, other_package.value) == ERROR_SUCCESS, "other-package-image-acl-cleanup");
  Check(container::DeleteContainerProfile(other_name) == ERROR_SUCCESS, "other-package-profile-cleanup");
  other_profile.clear();
  other_image.clear();
  std::puts("WFP native package identity: same-image native broker allowed; different AppContainer ordinary-loopback allowed and owned-endpoint denied");
  AlternateUserControl(package.value, private_user, internet.value, lan.value, own.port);
  // A normal Windows process, even under this same Windows user, cannot send
  // to the protected receiver. Its different executable is not the closed
  // broker, and it has no package SID. This is a real Winsock/WFP negative.
  const auto foreign_image = std::wstring(image) + L".foreign.exe";
  Check(CopyFileW(image, foreign_image.c_str(), FALSE), "foreign-native-image");
  std::wstring foreign_command = L"\"" + foreign_image + L"\" --probe " +
      std::to_wstring(ntohs(local.sin_port)) + L" 0";
  STARTUPINFOW foreign_start{}; foreign_start.cb = sizeof(foreign_start);
  PROCESS_INFORMATION foreign_process{};
  Check(CreateProcessW(foreign_image.c_str(), foreign_command.data(), nullptr, nullptr, FALSE,
      CREATE_NO_WINDOW, nullptr, nullptr, &foreign_start, &foreign_process), "foreign-native-client");
  CloseHandle(foreign_process.hThread);
  Check(WaitForSingleObject(foreign_process.hProcess, 15000) == WAIT_OBJECT_0, "foreign-client-exit");
  DWORD foreign_exit = 1;
  Check(GetExitCodeProcess(foreign_process.hProcess, &foreign_exit) && foreign_exit == 0, "foreign-client-denied");
  CloseHandle(foreign_process.hProcess);
  Check(DeleteFileW(foreign_image.c_str()), "foreign-image-cleanup");
  const DWORD revoked = storage::NativeNetworkPolicy::OwnEndpoint(package.value, own, true, false);
  std::printf("WFP actual owned endpoint: revoke=0x%08lx\n", revoked);
  SetLastError(revoked);
  Check(revoked == ERROR_SUCCESS, "owned-endpoint-revoke");
  probe(false);
  configure(true, false);
  probe(true);
  configure(false, false);
  probe(false);
  Check(storage::NativeNetworkPolicy::Retire(package.value) == ERROR_SUCCESS,
        "WFP-and-exemption-retirement");
  FWPM_FILTER0* retained = nullptr;
  const DWORD retained_status = FwpmFilterGetById0(foreign_engine, foreign_filter, &retained);
  if (retained) FwpmFreeMemory0(reinterpret_cast<void**>(&retained));
  SetLastError(retained_status);
  Check(retained_status == ERROR_SUCCESS, "retirement-preserves-foreign-package-filter");
  const DWORD removed = FwpmFilterDeleteById0(foreign_engine, foreign_filter);
  SetLastError(removed);
  Check(removed == ERROR_SUCCESS, "foreign-persistent-filter-cleanup");
  foreign_filter = 0;
  const DWORD restored_events = RestoreNetEvents();
  SetLastError(restored_events);
  Check(restored_events == ERROR_SUCCESS, "restore-original-net-event-option");
  CleanupForeignFilter();
  std::puts("WFP ownership: unrelated persistent package filter survived refresh and retirement");
  policy.reset();
  closesocket(listener);
  CloseHandle(job);
  Check(container::Revoke(image, package.value) == ERROR_SUCCESS,
        "image-acl-retire");
  Check(container::DeleteContainerProfile(name) == ERROR_SUCCESS,
        "profile-retire");
  WSACleanup();
  std::puts("PASS: actual native AppContainer TCP, persistent WFP host denial, "
            "exact owned endpoint and permission revocation");
}
