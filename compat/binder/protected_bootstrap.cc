// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include "protected_bootstrap.h"

#include "protected_data_pipe.h"

#include <aclapi.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <winternl.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <vector>

namespace gesher::binder {
namespace {

namespace wire = bootstrap_wire;
constexpr DWORD kHandshakeTimeout = 5000;
constexpr DWORD kReplyTimeout = 5000;
constexpr DWORD kAuthorityPollInterval = 1000;

struct CloseHandleOwner {
  void operator()(void* value) const { CloseHandle(value); }
};
struct CloseServiceOwner {
  void operator()(SC_HANDLE value) const { CloseServiceHandle(value); }
};
struct FreeLocalOwner {
  void operator()(void* value) const { LocalFree(value); }
};
struct FreeTaskOwner {
  void operator()(void* value) const { CoTaskMemFree(value); }
};
using Handle = std::unique_ptr<void, CloseHandleOwner>;
using Service = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, CloseServiceOwner>;

bool ValidLocator(std::wstring_view path) {
  constexpr std::wstring_view prefix(wire::kPipePrefix);
  if (!path.starts_with(prefix) || path.size() != prefix.size() + wire::kLocatorHexDigits) {
    return false;
  }
  return std::all_of(path.begin() + prefix.size(), path.end(), [](wchar_t ch) {
    return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f');
  });
}

bool SameText(const wchar_t* field, const wchar_t* expected) {
  return field && CompareStringOrdinal(field, -1, expected, -1, TRUE) == CSTR_EQUAL;
}

DWORD CheckServiceConfig(SC_HANDLE service) {
  DWORD size = 0;
  if (QueryServiceConfigW(service, nullptr, 0, &size)) return ERROR_INVALID_DATA;
  const DWORD error = GetLastError();
  if (error != ERROR_INSUFFICIENT_BUFFER || size < sizeof(QUERY_SERVICE_CONFIGW) ||
      size > 8192) return error == ERROR_INSUFFICIENT_BUFFER ? ERROR_INVALID_DATA : error;
  std::vector<std::byte> bytes(size);
  auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(bytes.data());
  if (!QueryServiceConfigW(service, config, size, &size)) return GetLastError();
  PWSTR program_files = nullptr;
  const HRESULT path = SHGetKnownFolderPath(FOLDERID_ProgramFilesX64, KF_FLAG_DONT_VERIFY,
                                            nullptr, &program_files);
  const std::unique_ptr<wchar_t, FreeTaskOwner> folder(program_files);
  if (FAILED(path) || !folder) return ERROR_PATH_NOT_FOUND;
  const std::wstring image = L"\"" + std::wstring(folder.get()) +
      LR"(\Gesher Raw USB Broker\gesher-usb-authority.exe" service)";
  if (config->dwServiceType != SERVICE_WIN32_OWN_PROCESS ||
      (config->dwStartType != SERVICE_DEMAND_START && config->dwStartType != SERVICE_AUTO_START) ||
      !SameText(config->lpServiceStartName, L"LocalSystem") ||
      !SameText(config->lpBinaryPathName, image.c_str())) {
    return ERROR_ACCESS_DENIED;
  }
  return ERROR_SUCCESS;
}

DWORD CheckPipeSecurity(HANDLE pipe) {
  PSID owner = nullptr;
  PACL dacl = nullptr, label = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  DWORD error = GetSecurityInfo(pipe, SE_KERNEL_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION,
      &owner, nullptr, &dacl, &label, &descriptor);
  if (error != ERROR_SUCCESS) return error;
  const std::unique_ptr<void, FreeLocalOwner> security(descriptor);
  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  if (!owner || !IsWellKnownSid(owner, WinLocalSystemSid) || !dacl ||
      !IsValidAcl(dacl) || (dacl->AceCount != 2 && dacl->AceCount != 3) || !label || !IsValidAcl(label) ||
      label->AceCount != 1 || !GetSecurityDescriptorControl(descriptor, &control, &revision) ||
      !(control & SE_DACL_PROTECTED)) return ERROR_ACCESS_DENIED;

  HANDLE raw_token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) return GetLastError();
  const Handle token(raw_token);
  alignas(TOKEN_USER) std::byte user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
  alignas(TOKEN_APPCONTAINER_INFORMATION)
      std::byte container[sizeof(TOKEN_APPCONTAINER_INFORMATION) + SECURITY_MAX_SID_SIZE];
  DWORD bytes = 0;
  if (!GetTokenInformation(token.get(), TokenUser, user, sizeof(user), &bytes) ||
      !GetTokenInformation(token.get(), TokenAppContainerSid, container, sizeof(container), &bytes)) {
    return GetLastError();
  }
  PSID user_sid = reinterpret_cast<const TOKEN_USER*>(user)->User.Sid;
  PSID container_sid =
      reinterpret_cast<const TOKEN_APPCONTAINER_INFORMATION*>(container)->TokenAppContainer;
  if (!user_sid || !IsValidSid(user_sid) || EqualSid(owner, user_sid) ||
      (container_sid && (!IsValidSid(container_sid) || EqualSid(owner, container_sid) ||
                        EqualSid(user_sid, container_sid)))) {
    return ERROR_ACCESS_DENIED;
  }
  // Native private brokers have no package. Admit precisely the two expected
  // principals; lowbox brokers continue to require all three.
  const size_t count = container_sid ? 3 : 2;
  if (dacl->AceCount != count) return ERROR_ACCESS_DENIED;
  PSID expected[] = {owner, user_sid, container_sid};
  const DWORD expected_access[] = {FILE_ALL_ACCESS, wire::kPipeClientAccess, wire::kPipeClientAccess};
  bool seen[3]{};
  for (DWORD i = 0; i < dacl->AceCount; ++i) {
    void* raw = nullptr;
    if (!GetAce(dacl, i, &raw)) return GetLastError();
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
    if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE || ace->Header.AceFlags != 0 ||
        ace->Header.AceSize < offsetof(ACCESS_ALLOWED_ACE, SidStart) + 8) return ERROR_ACCESS_DENIED;
    PSID sid = const_cast<DWORD*>(&ace->SidStart);
    if (!IsValidSid(sid) ||
        offsetof(ACCESS_ALLOWED_ACE, SidStart) + GetLengthSid(sid) != ace->Header.AceSize) {
      return ERROR_ACCESS_DENIED;
    }
    size_t match = 0;
    while (match < count && !EqualSid(sid, expected[match])) ++match;
    if (match == count || seen[match] || ace->Mask != expected_access[match]) return ERROR_ACCESS_DENIED;
    seen[match] = true;
  }
  void* raw_label = nullptr;
  if (!GetAce(label, 0, &raw_label)) return GetLastError();
  const auto* mandatory = static_cast<const SYSTEM_MANDATORY_LABEL_ACE*>(raw_label);
  PSID integrity = const_cast<DWORD*>(&mandatory->SidStart);
  return mandatory->Header.AceType == SYSTEM_MANDATORY_LABEL_ACE_TYPE &&
         mandatory->Header.AceFlags == 0 &&
         mandatory->Header.AceSize == offsetof(SYSTEM_MANDATORY_LABEL_ACE, SidStart) +
                                      GetSidLengthRequired(1) &&
         mandatory->Mask == SYSTEM_MANDATORY_LABEL_NO_WRITE_UP &&
         IsWellKnownSid(integrity, WinLowLabelSid)
      ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
}

}  // namespace

DWORD ProtectedBootstrap::Transfer(void* data, DWORD size, bool sending, DWORD timeout) {
  Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!event) return GetLastError();
  auto* cursor = static_cast<char*>(data);
  const uint64_t deadline = GetTickCount64() + timeout;
  while (size != 0) {
    if (!ResetEvent(event.get())) return GetLastError();
    OVERLAPPED operation{};
    operation.hEvent = event.get();
    DWORD transferred = 0;
    const BOOL ok = sending ? WriteFile(pipe_, cursor, size, nullptr, &operation)
                            : ReadFile(pipe_, cursor, size, nullptr, &operation);
    if (!ok) {
      const DWORD error = GetLastError();
      if (error != ERROR_IO_PENDING) return error;
      const uint64_t now = GetTickCount64();
      const DWORD remaining = timeout == INFINITE ? kAuthorityPollInterval :
          now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
      DWORD wait = WaitForSingleObject(event.get(), remaining);
      DWORD authority_error = ERROR_SUCCESS;
      // An idle endpoint must stop admitting peers when SCM retires the
      // authority. Keep its pending read until either the bytes or that
      // liveness failure arrive, including when a frame is partially read.
      while (timeout == INFINITE && wait == WAIT_TIMEOUT) {
        authority_error = CheckLiveAuthority();
        if (authority_error != ERROR_SUCCESS) break;
        wait = WaitForSingleObject(event.get(), kAuthorityPollInterval);
      }
      if (wait != WAIT_OBJECT_0) {
        const DWORD status = authority_error != ERROR_SUCCESS ? authority_error :
            wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
        CancelIoEx(pipe_, &operation);
        GetOverlappedResult(pipe_, &operation, &transferred, TRUE);
        return status;
      }
    }
    if (!GetOverlappedResult(pipe_, &operation, &transferred, FALSE)) return GetLastError();
    if (transferred == 0 || transferred > size) return ERROR_BROKEN_PIPE;
    cursor += transferred;
    size -= transferred;
  }
  return ERROR_SUCCESS;
}

DWORD ProtectedBootstrap::Reply(uint64_t id, DWORD status) {
  wire::Reply reply{wire::kMagic, wire::kVersion, status, 0, id};
  return Transfer(&reply, sizeof(reply), true, kReplyTimeout);
}

namespace {

bool ValidRegistration(const wire::Request& request) {
  if (request.magic != wire::kMagic || request.version != wire::kVersion ||
      request.reserved != 0 || !wire::ValidPackage(request.package,
          request.operation == wire::Operation::kRegister && request.uid >= 10000)) return false;
  if (request.operation != wire::Operation::kRegister && request.package[0]) return false;
  if (request.operation == wire::Operation::kRevokeInstallation ||
      request.operation == wire::Operation::kRestoreInstallation)
    return !request.registration_id && !request.uid && !request.process_handle &&
        request.peer_role == PeerRole::kClient && wire::HasInstallation(request.installation);
  if (!request.registration_id) return false;
  if (request.operation == wire::Operation::kRevoke) {
    return request.uid == 0 && request.process_handle == 0 &&
        request.peer_role == PeerRole::kClient && !wire::HasInstallation(request.installation);
  }
  return request.operation == wire::Operation::kRegister &&
         request.uid <= static_cast<uint32_t>(std::numeric_limits<int32_t>::max()) &&
         request.process_handle != 0 && request.process_handle <= static_cast<uint64_t>(INTPTR_MAX);
}

struct Registrations {
  ProtectedPeers& peers;
  std::map<uint64_t, ProtectedPeers::Peer> entries;
  ~Registrations() {
    for (const auto& [id, peer] : entries) peers.Revoke(peer);
    peers.RevokeAllInstallations();
  }

  DWORD Apply(const wire::Request& request) {
    if (request.operation == wire::Operation::kRevokeInstallation) {
      peers.RevokeInstallation(request.installation);
      return ERROR_SUCCESS;
    }
    if (request.operation == wire::Operation::kRestoreInstallation)
      return peers.RestoreInstallation(request.installation);
    if (request.operation == wire::Operation::kRevoke) {
      const auto it = entries.find(request.registration_id);
      if (it == entries.end()) return ERROR_NOT_FOUND;
      peers.Revoke(it->second);
      entries.erase(it);
      return ERROR_SUCCESS;
    }
    // A complete authentic frame transfers ownership, even if admission fails.
    const Handle transferred(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(request.process_handle)));
    if (entries.contains(request.registration_id)) return ERROR_ALREADY_EXISTS;
    if (entries.size() >= 4096) {
      std::erase_if(entries, [](const auto& entry) { return !entry.second->live(); });
      if (entries.size() >= 4096) return ERROR_TOO_MANY_OPEN_FILES;
    }
    // Allocate bookkeeping before granting the peer admission.
    auto slot = entries.emplace(request.registration_id, ProtectedPeers::Peer{}).first;
    const DWORD status = peers.Register(transferred.get(), request.uid, request.peer_role,
                                        &slot->second, request.installation, std::string(request.package.data()));
    if (status != ERROR_SUCCESS) entries.erase(slot);
    return status;
  }
};

}  // namespace

ProtectedBootstrap::~ProtectedBootstrap() {
  ClosePipe();
  if (service_) CloseServiceHandle(service_);
}

void ProtectedBootstrap::ClosePipe() {
  if (pipe_ == INVALID_HANDLE_VALUE) return;
  CloseHandle(pipe_);
  pipe_ = INVALID_HANDLE_VALUE;
}

DWORD ProtectedBootstrap::Connect(std::wstring_view locator,
                                  std::unique_ptr<ProtectedBootstrap>* result) {
  return ConnectRole(locator, wire::Role::kRegistration, {}, result);
}

DWORD ProtectedBootstrap::ConnectListeners(std::wstring_view locator, std::wstring_view data_locator,
                                           std::unique_ptr<ProtectedBootstrap>* result) {
  return ConnectRole(locator, wire::Role::kListeners, data_locator, result);
}

DWORD ProtectedBootstrap::ConnectDesktopMedia(std::wstring_view locator,
    std::unique_ptr<ProtectedBootstrap>* result) {
  return ConnectRole(locator, wire::Role::kDesktopMedia, {}, result);
}
DWORD ProtectedBootstrap::StartDesktopMedia(const desktop_media_wire::Request& request, HANDLE* process) {
  namespace media = desktop_media_wire;
  if (role_ != wire::Role::kDesktopMedia || !process || *process) return ERROR_INVALID_PARAMETER;
  DWORD status = CheckLiveAuthority();
  auto frame = request;
  if (status == ERROR_SUCCESS) status = Transfer(&frame, sizeof(frame), true, 15000);
  media::Reply reply{};
  if (status == ERROR_SUCCESS) status = Transfer(&reply, sizeof(reply), false, 15000);
  if (status == ERROR_SUCCESS) status = CheckLiveAuthority();
  if (status != ERROR_SUCCESS) { ClosePipe(); return status; }
  if (reply.magic != media::kMagic || reply.version != media::kVersion || reply.reserved ||
      reply.process_handle > INTPTR_MAX || bool(reply.process_handle) != (reply.status == ERROR_SUCCESS)) {
    ClosePipe(); return ERROR_INVALID_DATA;
  }
  if (reply.status != ERROR_SUCCESS) return reply.status;
  HANDLE raw = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(reply.process_handle));
  DWORD flags = 0;
  const bool file_offer = request.kind == media::Kind::kRedeemFilesystemHandle;
  if (!GetHandleInformation(raw, &flags) || flags ||
      (file_offer ? GetFileType(raw) != FILE_TYPE_DISK : WaitForSingleObject(raw, 0) == WAIT_FAILED)) {
    CloseHandle(raw); ClosePipe(); return ERROR_INVALID_HANDLE;
  }
  *process = raw; return ERROR_SUCCESS;
}
DWORD ProtectedBootstrap::PublishNetworkEndpoint(const desktop_media_wire::Request& request) {
  namespace media = desktop_media_wire;
  if (role_ != wire::Role::kDesktopMedia || request.kind != media::Kind::kNetworkEndpoint) return ERROR_INVALID_PARAMETER;
  DWORD status = CheckLiveAuthority(); auto frame = request; media::Reply reply{};
  if (!status) status = Transfer(&frame, sizeof(frame), true, 15000);
  if (!status) status = Transfer(&reply, sizeof(reply), false, 15000);
  if (!status) status = CheckLiveAuthority();
  if (status) { ClosePipe(); return status; }
  if (reply.magic != media::kMagic || reply.version != media::kVersion || reply.reserved || reply.process_handle) {
    ClosePipe(); return ERROR_INVALID_DATA;
  }
  return reply.status;
}
DWORD ProtectedBootstrap::InspectFileSeals(HANDLE file, uint32_t* seals) {
  namespace media = desktop_media_wire;
  if (role_ != wire::Role::kDesktopMedia || !file || file == INVALID_HANDLE_VALUE || !seals)
    return ERROR_INVALID_PARAMETER;
  *seals = 0;
  media::Request request; request.kind = media::Kind::kInspectFileSeals;
  request.data_handle = reinterpret_cast<uintptr_t>(file);
  DWORD status = CheckLiveAuthority(); media::Reply reply{};
  if (!status) status = Transfer(&request, sizeof(request), true, 15000);
  if (!status) status = Transfer(&reply, sizeof(reply), false, 15000);
  if (!status) status = CheckLiveAuthority();
  if (status) { ClosePipe(); return status; }
  if (reply.magic != media::kMagic || reply.version != media::kVersion || reply.process_handle ||
      (reply.status && reply.reserved)) { ClosePipe(); return ERROR_INVALID_DATA; }
  if (!reply.status) *seals = reply.reserved;
  return reply.status;
}

DWORD ProtectedBootstrap::ConnectRole(std::wstring_view locator, wire::Role role,
                                      std::wstring_view data_locator,
                                      std::unique_ptr<ProtectedBootstrap>* result) try {
  if (!result || *result || !ValidLocator(locator)) return ERROR_INVALID_PARAMETER;
  if (role == wire::Role::kListeners && !data_pipe::ValidLocator(data_locator)) {
    return ERROR_INVALID_PARAMETER;
  }
  std::unique_ptr<ProtectedBootstrap> session(new ProtectedBootstrap);
  session->role_ = role;
  session->data_locator_ = data_locator;
  session->pipe_ = CreateFileW(std::wstring(locator).c_str(), wire::kPipeClientAccess,
      0, nullptr, OPEN_EXISTING,
      FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
  if (session->pipe_ == INVALID_HANDLE_VALUE) return GetLastError();
  DWORD flags = 0;
  if (!GetNamedPipeInfo(session->pipe_, &flags, nullptr, nullptr, nullptr)) return GetLastError();
  if (flags & (PIPE_SERVER_END | PIPE_TYPE_MESSAGE)) return ERROR_INVALID_HANDLE;
  DWORD status = CheckPipeSecurity(session->pipe_);
  if (status != ERROR_SUCCESS) return status;
  const Service manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!manager) return GetLastError();
  session->service_ = OpenServiceW(manager.get(), wire::kAuthorityService,
                                   SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS);
  if (!session->service_) return GetLastError();
  status = CheckServiceConfig(session->service_);
  if (status != ERROR_SUCCESS) return status;
  if (!GetNamedPipeServerProcessId(session->pipe_, &session->server_pid_) ||
      !GetNamedPipeServerSessionId(session->pipe_, &session->server_session_)) {
    return GetLastError();
  }
  if (session->server_session_ != 0) return ERROR_ACCESS_DENIED;
  status = session->Handshake();
  if (status != ERROR_SUCCESS) return status;
  *result = std::move(session);
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) {
  return ERROR_NOT_ENOUGH_MEMORY;
}

DWORD ProtectedBootstrap::CheckLiveAuthority() const {
#ifdef GESHER_BINDER_BOOTSTRAP_FIXTURE
  if (!service_) return ERROR_SUCCESS;
#endif
  ULONG pid = 0, session = 0;
  SERVICE_STATUS_PROCESS report{};
  DWORD bytes = 0;
  if (!GetNamedPipeServerProcessId(pipe_, &pid) || !GetNamedPipeServerSessionId(pipe_, &session) ||
      !QueryServiceStatusEx(service_, SC_STATUS_PROCESS_INFO,
                           reinterpret_cast<BYTE*>(&report), sizeof(report), &bytes)) {
    return GetLastError();
  }
  return session == server_session_ && pid != 0 && pid == server_pid_ &&
      pid == report.dwProcessId &&
      report.dwCurrentState == SERVICE_RUNNING &&
      (report.dwServiceType & ~SERVICE_INTERACTIVE_PROCESS) == SERVICE_WIN32_OWN_PROCESS
      ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
}

DWORD ProtectedBootstrap::Handshake() {
  DWORD status = CheckLiveAuthority();
  if (status != ERROR_SUCCESS) return status;
  wire::Hello hello{wire::kMagic, wire::kVersion, wire::Operation::kHello, role_};
  status = Transfer(&hello, sizeof(hello), true, kHandshakeTimeout);
  if (status != ERROR_SUCCESS) return status;
  wire::Request ready{};
  status = Transfer(&ready, sizeof(ready), false, kHandshakeTimeout);
  if (status != ERROR_SUCCESS) return status;
  status = CheckLiveAuthority();
  if (status != ERROR_SUCCESS) return status;
  if (ready.magic != wire::kMagic || ready.version != wire::kVersion ||
      ready.operation != wire::Operation::kReady || ready.uid != 0 ||
      ready.registration_id != 0 || ready.process_handle != 0 ||
      ready.peer_role != PeerRole::kClient || ready.reserved != 0 ||
      wire::HasInstallation(ready.installation) || ready.package != wire::Package{}) return ERROR_INVALID_DATA;
  return Reply(0, ERROR_SUCCESS);
}

DWORD ProtectedBootstrap::Serve(ProtectedPeers& peers) {
  if (role_ != wire::Role::kRegistration) return ERROR_INVALID_PARAMETER;
  if (pipe_ == INVALID_HANDLE_VALUE) return ERROR_INVALID_HANDLE;
  DWORD result = ERROR_SUCCESS;
  try {
    Registrations registrations{peers, {}};
    for (;;) {
      wire::Request request{};
      result = CheckLiveAuthority();
      if (result != ERROR_SUCCESS) break;
      result = Transfer(&request, sizeof(request), false, INFINITE);
      if (result != ERROR_SUCCESS) break;
      result = CheckLiveAuthority();
      if (result != ERROR_SUCCESS) break;
      if (!ValidRegistration(request)) {
        result = ERROR_INVALID_DATA;
        break;
      }
      result = Reply(request.registration_id, registrations.Apply(request));
      if (result != ERROR_SUCCESS) break;
    }
  } catch (const std::bad_alloc&) {
    result = ERROR_NOT_ENOUGH_MEMORY;
  }
  ClosePipe();
  return result;
}

DWORD ProtectedBootstrap::CheckListener(HANDLE listener) const {
  DWORD pipe_flags = 0, pipe_state = 0;
  ULONG pid = 0, session = 0;
  if (!GetNamedPipeInfo(listener, &pipe_flags, nullptr, nullptr, nullptr) ||
      !GetNamedPipeHandleStateW(listener, &pipe_state, nullptr, nullptr, nullptr, nullptr, 0) ||
      !GetNamedPipeServerProcessId(listener, &pid) ||
      !GetNamedPipeServerSessionId(listener, &session)) return GetLastError();
  if (!(pipe_flags & PIPE_SERVER_END) ||
      (pipe_flags & PIPE_TYPE_MESSAGE) || (pipe_state & (PIPE_READMODE_MESSAGE | PIPE_NOWAIT)) ||
      pid != server_pid_ || session != server_session_) return ERROR_INVALID_DATA;

  // The user-mode SDK omits these native file information classes.
  enum class FileInfo : ULONG { kAccess = 8, kName = 9, kMode = 16 };
  using QueryFile = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, void*, ULONG, FileInfo);
  const auto query = reinterpret_cast<QueryFile>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile")));
  if (!query) return ERROR_NOT_SUPPORTED;
  IO_STATUS_BLOCK io{};
  ULONG mode = 0, access = 0;
  constexpr ULONG listener_access =
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;
  if (query(listener, &io, &mode, sizeof(mode), FileInfo::kMode) != 0 ||
      !(mode & FILE_SYNCHRONOUS_IO_NONALERT) ||
      query(listener, &io, &access, sizeof(access), FileInfo::kAccess) != 0 ||
      access != listener_access) return ERROR_INVALID_DATA;

  alignas(FILE_NAME_INFO) std::array<std::byte, 512> bytes{};
  if (query(listener, &io, bytes.data(), static_cast<ULONG>(bytes.size()), FileInfo::kName) != 0) {
    return ERROR_INVALID_DATA;
  }
  constexpr std::wstring_view device_prefix = LR"(\\.\pipe)";
  const std::wstring_view expected = std::wstring_view(data_locator_).substr(device_prefix.size());
  const auto* name = reinterpret_cast<const FILE_NAME_INFO*>(bytes.data());
  return io.Information >= offsetof(FILE_NAME_INFO, FileName) + expected.size() * sizeof(wchar_t) &&
      name->FileNameLength == expected.size() * sizeof(wchar_t) &&
      std::wstring_view(name->FileName, expected.size()) == expected
      ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

DWORD ProtectedBootstrap::RequestListener(HANDLE* listener) {
  DWORD status = CheckLiveAuthority();
  if (status != ERROR_SUCCESS) return status;
  wire::ListenerRequest request{wire::kMagic, wire::kVersion, wire::Operation::kTakeListener, 0};
  status = Transfer(&request, sizeof(request), true, kReplyTimeout);
  if (status != ERROR_SUCCESS) return status;
  wire::ListenerReply reply{};
  status = Transfer(&reply, sizeof(reply), false, kReplyTimeout);
  if (status != ERROR_SUCCESS) return status;
  if (reply.listener_handle > static_cast<uint64_t>(INTPTR_MAX)) return ERROR_INVALID_DATA;
  const HANDLE raw = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(reply.listener_handle));
  if (raw == pipe_) return ERROR_INVALID_DATA;
  DWORD handle_flags = 0;
  if (raw && !GetHandleInformation(raw, &handle_flags)) return GetLastError();
  Handle transferred(raw);
  status = CheckLiveAuthority();
  if (status != ERROR_SUCCESS) return status;
  if (reply.magic != wire::kMagic || reply.version != wire::kVersion ||
      reply.reserved != 0 || handle_flags != 0 ||
      ((raw != nullptr) != (reply.status == ERROR_SUCCESS))) {
    return ERROR_INVALID_DATA;
  }
  if (reply.status != ERROR_SUCCESS) return reply.status;
  status = CheckListener(transferred.get());
  if (status != ERROR_SUCCESS) return status;
  *listener = transferred.release();
  return ERROR_SUCCESS;
}

DWORD ProtectedBootstrap::TakeListener(HANDLE* listener) {
  if (role_ != wire::Role::kListeners || !listener || *listener) return ERROR_INVALID_PARAMETER;
  if (pipe_ == INVALID_HANDLE_VALUE) return ERROR_INVALID_HANDLE;
  const DWORD status = RequestListener(listener);
  if (status != ERROR_SUCCESS) ClosePipe();
  return status;
}

#ifdef GESHER_BINDER_BOOTSTRAP_FIXTURE
DWORD ProtectedBootstrap::AdoptFixturePipe(HANDLE connected_pipe,
                                           std::unique_ptr<ProtectedBootstrap>* result) {
  return AdoptFixtureRole(connected_pipe, wire::Role::kRegistration, {}, result);
}

DWORD ProtectedBootstrap::AdoptFixtureListenerPipe(HANDLE connected_pipe,
                                                     std::wstring_view data_locator,
                                                     std::unique_ptr<ProtectedBootstrap>* result) {
  return AdoptFixtureRole(connected_pipe, wire::Role::kListeners, data_locator, result);
}

DWORD ProtectedBootstrap::AdoptFixtureRole(HANDLE connected_pipe, wire::Role role,
                                           std::wstring_view data_locator,
                                           std::unique_ptr<ProtectedBootstrap>* result) try {
  if (connected_pipe == INVALID_HANDLE_VALUE || !connected_pipe || !result || *result) {
    return ERROR_INVALID_PARAMETER;
  }
  const Handle supplied(connected_pipe);
  if (role == wire::Role::kListeners && !data_pipe::ValidLocator(data_locator)) {
    return ERROR_INVALID_PARAMETER;
  }
  std::unique_ptr<ProtectedBootstrap> session(new ProtectedBootstrap);
  session->role_ = role;
  session->data_locator_ = data_locator;
  if (!DuplicateHandle(GetCurrentProcess(), supplied.get(), GetCurrentProcess(), &session->pipe_,
                       0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  if (!GetNamedPipeServerProcessId(session->pipe_, &session->server_pid_) ||
      !GetNamedPipeServerSessionId(session->pipe_, &session->server_session_)) return GetLastError();
  const DWORD status = session->Handshake();
  if (status == ERROR_SUCCESS) *result = std::move(session);
  return status;
} catch (const std::bad_alloc&) {
  return ERROR_NOT_ENOUGH_MEMORY;
}
#endif

}  // namespace gesher::binder
