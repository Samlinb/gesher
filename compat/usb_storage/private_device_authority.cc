// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "private_device_control.h"
#include "private_device_wire.h"
#include "private_device_diagnostics.h"
#include <aclapi.h>
#include <sddl.h>
#include <wtsapi32.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cwctype>
#include <system_error>
#include <map>
#include <mutex>
#include <thread>

namespace gesher::usb_storage {
namespace {
namespace wire = private_device_wire;
struct Handle {
  HANDLE value = nullptr;
  Handle() = default;
  explicit Handle(HANDLE h) : value(h) {}
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct Memory { void* value = nullptr; ~Memory() { if (value) LocalFree(value); } };
DWORD Transfer(HANDLE pipe, HANDLE stop, HANDLE client, void* data, DWORD bytes, bool writing) {
  Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!event.value) return GetLastError();
  auto* cursor = static_cast<BYTE*>(data);
  const ULONGLONG deadline = GetTickCount64() + 30000;
  while (bytes) {
    OVERLAPPED io{}; io.hEvent = event.value;
    BOOL ok = writing ? WriteFile(pipe, cursor, bytes, nullptr, &io) : ReadFile(pipe, cursor, bytes, nullptr, &io);
    if (!ok && GetLastError() != ERROR_IO_PENDING) return GetLastError();
    const HANDLE waits[] = {stop, client, event.value};
    const ULONGLONG now = GetTickCount64();
    const DWORD wait = WaitForMultipleObjects(3, waits, FALSE, now < deadline ? static_cast<DWORD>(deadline - now) : 0);
    if (wait != WAIT_OBJECT_0 + 2) {
      CancelIoEx(pipe, &io); DWORD ignored = 0; GetOverlappedResult(pipe, &io, &ignored, TRUE);
      return wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_OPERATION_ABORTED;
    }
    DWORD moved = 0;
    if (!GetOverlappedResult(pipe, &io, &moved, FALSE)) return GetLastError();
    if (!moved || moved > bytes) return ERROR_BROKEN_PIPE;
    cursor += moved; bytes -= moved;
  }
  return ERROR_SUCCESS;
}
DWORD TokenBytes(HANDLE token, TOKEN_INFORMATION_CLASS kind, std::vector<BYTE>* value) {
  DWORD size = 0; GetTokenInformation(token, kind, nullptr, 0, &size);
  if (!size || size > 65536) return ERROR_INVALID_DATA;
  value->resize(size);
  return GetTokenInformation(token, kind, value->data(), size, &size) ? ERROR_SUCCESS : GetLastError();
}
DWORD AllowedCaller(HANDLE token, bool* elevated) {
  DWORD contained = 0, bytes = 0;
  if (!GetTokenInformation(token, TokenIsAppContainer, &contained, sizeof(contained), &bytes)) return GetLastError();
  if (contained || IsTokenRestricted(token)) return ERROR_ACCESS_DENIED;
  std::vector<BYTE> integrity;
  DWORD status = TokenBytes(token, TokenIntegrityLevel, &integrity);
  if (status != ERROR_SUCCESS) return status;
  PSID label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(integrity.data())->Label.Sid;
  if (!IsValidSid(label) || !*GetSidSubAuthorityCount(label) ||
      *GetSidSubAuthority(label, *GetSidSubAuthorityCount(label) - 1) < SECURITY_MANDATORY_MEDIUM_RID)
    return ERROR_ACCESS_DENIED;
  TOKEN_ELEVATION elevation{};
  if (!GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &bytes)) return GetLastError();
  *elevated = false;
  if (elevation.TokenIsElevated) {
    BYTE administrator[SECURITY_MAX_SID_SIZE]{}; DWORD size = sizeof(administrator);
    if (!CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, administrator, &size)) return GetLastError();
    std::vector<BYTE> groups;
    status = TokenBytes(token, TokenGroups, &groups);
    if (status != ERROR_SUCCESS) return status;
    const auto* listed = reinterpret_cast<const TOKEN_GROUPS*>(groups.data());
    for (DWORD i = 0; i < listed->GroupCount; ++i) {
      if ((listed->Groups[i].Attributes & SE_GROUP_ENABLED) &&
          !(listed->Groups[i].Attributes & SE_GROUP_USE_FOR_DENY_ONLY) &&
          EqualSid(listed->Groups[i].Sid, administrator)) *elevated = true;
    }
  }
  return ERROR_SUCCESS;
}
std::wstring Sid(HANDLE token) {
  std::vector<BYTE> user;
  if (TokenBytes(token, TokenUser, &user) != ERROR_SUCCESS) return {};
  wchar_t* text = nullptr;
  if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, &text)) return {};
  Memory own{text}; return text;
}
DWORD PublicProcessQuery() {
  PACL previous = nullptr, replacement = nullptr; PSECURITY_DESCRIPTOR security = nullptr;
  DWORD status = GetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
      nullptr, nullptr, &previous, nullptr, &security);
  if (status != ERROR_SUCCESS) return status;
  Memory own_security{security};
  BYTE users[SECURITY_MAX_SID_SIZE]{}; DWORD size = sizeof(users);
  if (!CreateWellKnownSid(WinAuthenticatedUserSid, nullptr, users, &size)) return GetLastError();
  EXPLICIT_ACCESSW grant{}; grant.grfAccessMode = GRANT_ACCESS;
  grant.grfAccessPermissions = SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION;
  grant.Trustee.TrusteeForm = TRUSTEE_IS_SID; grant.Trustee.ptstrName = reinterpret_cast<wchar_t*>(users);
  status = SetEntriesInAclW(1, &grant, previous, &replacement);
  Memory own_replacement{replacement};
  return status == ERROR_SUCCESS ? SetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT,
      DACL_SECURITY_INFORMATION, nullptr, nullptr, replacement, nullptr) : status;
}
struct RealmState {
  std::mutex mutex;
  std::shared_ptr<PrivateDesktopRealm> realm;
  DWORD session = 0;
  LUID logon{};
  DWORD stop_error = ERROR_SUCCESS;
};
class Authority {
 public:
  Authority(const std::wstring& directory, const std::wstring& executable, HANDLE stop)
      : directory_(directory), executable_(executable), stop_(stop) {}
  DWORD Reap() {
    std::vector<std::shared_ptr<RealmState>> states;
    {
      std::lock_guard manager(mutex_);
      for (const auto& [name, state] : realms_) states.push_back(state);
    }
    for (const auto& state : states) {
      std::unique_lock realm_lock(state->mutex, std::try_to_lock);
      if (!realm_lock.owns_lock() || !state->realm || state->realm->alive()) continue;
      const DWORD status = state->realm->Stop();
      const bool recoverable = state->realm->recoverable_stop_error(status);
      state->stop_error = status;
      state->realm.reset();
      if (status != ERROR_SUCCESS && !recoverable) return status;
    }
    return ERROR_SUCCESS;
  }
  DWORD StopAll() {
    DWORD result = ERROR_SUCCESS;
    for (const auto& [name, state] : realms_) {
      std::lock_guard guard(state->mutex);
      if (!state->realm) {
        if (result == ERROR_SUCCESS) result = state->stop_error;
        continue;
      }
      const DWORD status = state->realm->Stop(); state->realm.reset(); state->stop_error = status;
      if (result == ERROR_SUCCESS && status != ERROR_SUCCESS) result = status;
    }
    return result;
  }
  DWORD Execute(const PrivateDeviceRequest& request, HANDLE primary, HANDLE client, bool elevated,
                PrivateDeviceReply* reply) {
    struct ClearUnlock {
      const PrivateDeviceRequest& request;
      ~ClearUnlock() { if (request.portable_unlock) request.portable_unlock->Clear(); }
    } clear_unlock{request};
    DWORD session = 0, bytes = 0;
    if (!GetTokenInformation(primary, TokenSessionId, &session, sizeof(session), &bytes) || !session)
      return ERROR_ACCESS_DENIED;
    HANDLE raw = nullptr;
    if (!WTSQueryUserToken(session, &raw)) return GetLastError();
    Handle desktop(raw);
    const auto desktop_sid = Sid(raw), caller_sid = Sid(primary);
    if (desktop_sid.empty() || caller_sid.empty() || (!elevated && desktop_sid != caller_sid)) return ERROR_ACCESS_DENIED;
    if (wire::Sensitive(request.operation) && !elevated) return ERROR_ELEVATION_REQUIRED;
    // Diagnostics must remain available when realm startup/migration fails.
    if (request.operation == PrivateDeviceOperation::kLogsLocation ||
        request.operation == PrivateDeviceOperation::kExportLogs)
      return PrivateDeviceDiagnostics(request, directory_, desktop_sid, raw, &reply->output);
    if (request.legacy_documents_drive) {
      if (request.operation != PrivateDeviceOperation::kEnsureDevice || !request.arguments.empty()) return ERROR_INVALID_PARAMETER;
      if (!elevated) return ERROR_ELEVATION_REQUIRED;
    }
    std::unique_lock manager_lock(mutex_);
    if (reservation_.value && (GetTickCount64() >= reservation_until_ ||
        WaitForSingleObject(reservation_.value, 0) != WAIT_TIMEOUT)) {
      CloseHandle(reservation_.value); reservation_.value = nullptr;
    }
    if (request.operation == PrivateDeviceOperation::kReserveUsbSession) {
      if (reservation_.value) return ERROR_BUSY;
      for (const auto& [name, value] : realms_) {
        std::unique_lock realm_lock(value->mutex, std::try_to_lock);
        if (!realm_lock.owns_lock()) return ERROR_BUSY;
        if (value->realm && value->realm->alive()) return ERROR_BUSY;
      }
      HANDLE retained = nullptr;
      if (!DuplicateHandle(GetCurrentProcess(), client, GetCurrentProcess(), &retained,
          SYNCHRONIZE, FALSE, 0)) return GetLastError();
      reservation_.value = retained; reservation_until_ = GetTickCount64() + 30000;
      return ERROR_SUCCESS;
    }
    if (reservation_.value) return ERROR_BUSY;
    TOKEN_STATISTICS stats{};
    if (!GetTokenInformation(raw, TokenStatistics, &stats, sizeof(stats), &bytes)) return GetLastError();
    const std::wstring profile(request.profile.begin(), request.profile.end());
    // The persisted registry is per desktop SID/profile, never concurrently
    // opened by two logon sessions. The live realm still binds exact session.
    const std::wstring key = desktop_sid + L"." + std::to_wstring(profile.size()) + L":" + profile;
    std::shared_ptr<RealmState> state;
    {
      auto found = realms_.find(key);
      if (found == realms_.end()) {
        if (realms_.size() >= 16) return ERROR_NOT_ENOUGH_QUOTA;
        found = realms_.emplace(key, std::make_shared<RealmState>()).first;
      }
      state = found->second;
    }
    manager_lock.unlock();
    std::unique_lock state_lock(state->mutex);
    manager_lock.lock();
    // A USB reservation may have won before this realm acquired its admission
    // lock. A reservation never waits behind a starting or stopping realm.
    if (reservation_.value) return ERROR_BUSY;
    manager_lock.unlock();
    if (state->realm && !state->realm->alive()) {
      const DWORD stopped = state->realm->Stop();
      const bool recoverable = state->realm->recoverable_stop_error(stopped);
      state->stop_error = stopped; state->realm.reset();
      if (stopped != ERROR_SUCCESS && !recoverable) return stopped;
    }
    if (state->realm && (state->session != session ||
        state->logon.HighPart != stats.AuthenticationId.HighPart ||
        state->logon.LowPart != stats.AuthenticationId.LowPart)) return ERROR_BUSY;
    if (request.operation == PrivateDeviceOperation::kStatus) {
      const DWORD committed = state->realm ? ERROR_SUCCESS : CheckPrivateDesktopPortableCommit(directory_, desktop_sid, profile);
      reply->output = state->realm ? "ready\n" : committed == ERROR_SUCCESS ? "stopped\n" : "stopped (portable data not saved)\n";
      return ERROR_SUCCESS;
    }
    if (request.operation == PrivateDeviceOperation::kShutdown) {
      if (!state->realm) {
        const DWORD committed = CheckPrivateDesktopPortableCommit(directory_, desktop_sid, profile);
        return committed == ERROR_SUCCESS ? ERROR_SUCCESS : state->stop_error != ERROR_SUCCESS ? state->stop_error : committed;
      }
      DWORD status = state->realm->Stop(); state->realm.reset(); state->stop_error = status; return status;
    }
    if (state->realm && request.legacy_documents_drive) return ERROR_ALREADY_INITIALIZED;
    if (!state->realm) {
      std::unique_ptr<PrivateDesktopRealm> created;
      wchar_t image[32768]{}; DWORD image_chars = static_cast<DWORD>(std::size(image));
      wchar_t source_drive = 0;
      if (QueryFullProcessImageNameW(client, 0, image, &image_chars)) {
        const std::wstring path(image, image_chars);
        const auto leaf = path.substr(path.find_last_of(L'\\') + 1);
        if ((_wcsicmp(leaf.c_str(), L"gesher-app.exe") == 0 || _wcsicmp(leaf.c_str(), L"gesher-launch.exe") == 0) &&
            path.size() > 3 && path[1] == L':' && path[2] == L'\\') {
          const auto drive = static_cast<wchar_t>(towupper(path[0]));
          if (drive >= L'A' && drive <= L'Z') source_drive = drive;
        }
      }
      DWORD status = CreatePrivateDesktopRealm(directory_, executable_, session, raw, stop_, profile, elevated,
          source_drive, request.legacy_documents_drive, request.presentation, client, request.portable_unlock,
          &reply->portable_prompt, &created);
      if (status != ERROR_SUCCESS) return status;
      state->realm = std::move(created);
      state->stop_error = ERROR_SUCCESS;
      state->session = session; state->logon = stats.AuthenticationId;
    }
    const auto realm = state->realm;
    if (request.portable_unlock) request.portable_unlock->Clear();
    state_lock.unlock();
    return realm->Execute(request, raw, client, reply);
  }
  void Serve(HANDLE pipe) {
    Handle connection(pipe);
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid) || !pid) return;
    Handle client(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
    if (!client.value || WaitForSingleObject(client.value, 0) != WAIT_TIMEOUT) return;
    HANDLE raw = nullptr;
    if (!OpenProcessToken(client.value, TOKEN_QUERY, &raw)) return;
    Handle primary(raw); bool elevated = false;
    DWORD status = AllowedCaller(raw, &elevated);
    wire::Request header{};
    if (status == ERROR_SUCCESS) status = Transfer(pipe, stop_, client.value, &header, sizeof(header), false);
    if (status == ERROR_SUCCESS && (header.magic != wire::kMagic || header.version != wire::kVersion ||
        header.reserved || header.payload_bytes > kPrivateDeviceMaximumBytes ||
        !wire::Valid(header.operation, header.count))) status = ERROR_INVALID_DATA;
    std::vector<std::byte> payload;
    struct Erase { std::vector<std::byte>& bytes; ~Erase() { if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size()); } } erase{payload};
    if (status == ERROR_SUCCESS) {
      payload.resize(header.payload_bytes);
      if (!payload.empty()) status = Transfer(pipe, stop_, client.value, payload.data(), header.payload_bytes, false);
    }
    if (status == ERROR_SUCCESS) {
      // Authenticate the actual writer as well as the process that created the
      // connection. Identification-level tokens are queried, never upgraded.
      if (!ImpersonateNamedPipeClient(pipe)) status = GetLastError();
      else {
        HANDLE writer = nullptr;
        if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &writer)) status = GetLastError();
        if (!RevertToSelf()) std::abort();
        Handle writer_token(writer);
        if (status == ERROR_SUCCESS) {
          bool writer_elevated = false;
          status = AllowedCaller(writer, &writer_elevated);
          if (status == ERROR_SUCCESS && (Sid(writer) != Sid(raw) || writer_elevated != elevated))
            status = ERROR_ACCESS_DENIED;
        }
      }
    }
    PrivateDeviceReply result;
    if (status == ERROR_SUCCESS) {
      PrivateDeviceRequest request; request.operation = header.operation;
      runtime_wire::Reader reader(payload);
      if (!reader.Read(&request.profile) || request.profile.size() > 256) status = ERROR_INVALID_DATA;
      std::u16string legacy_drive;
      if (status == ERROR_SUCCESS && (!reader.Read(&legacy_drive) || legacy_drive.size() > 1 ||
          (!legacy_drive.empty() && (legacy_drive[0] < u'A' || legacy_drive[0] > u'Z')))) status = ERROR_INVALID_DATA;
      if (status == ERROR_SUCCESS && !legacy_drive.empty()) request.legacy_documents_drive = legacy_drive[0];
      std::u16string surface_trace, window_debug;
      if (status == ERROR_SUCCESS && (!reader.Read(&request.presentation.display) ||
          !wire::ValidDisplay(request.presentation.display) || !reader.Read(&surface_trace) ||
          !reader.Read(&window_debug) || (surface_trace != u"0" && surface_trace != u"1") ||
          (window_debug != u"0" && window_debug != u"1"))) status = ERROR_INVALID_DATA;
      request.presentation.surface_trace = surface_trace == u"1";
      request.presentation.window_debug = window_debug == u"1";
      if (status == ERROR_SUCCESS) {
        request.portable_unlock = std::make_shared<PortableUnlockSecret>();
        if (!reader.Read(&request.portable_unlock->value) || request.portable_unlock->value.size() > 2048)
          status = ERROR_INVALID_DATA;
        if (request.portable_unlock->value.empty()) request.portable_unlock.reset();
      }
      for (uint32_t i = 0; status == ERROR_SUCCESS && i < header.count; ++i) {
        std::u16string arg;
        if (!reader.Read(&arg)) { status = ERROR_INVALID_DATA; break; }
        request.arguments.push_back(std::move(arg));
      }
      if (status == ERROR_SUCCESS && !reader.empty()) status = ERROR_INVALID_DATA;
      if (!payload.empty()) SecureZeroMemory(payload.data(), payload.size());
      payload.clear();
      if (status == ERROR_SUCCESS) status = Execute(request, raw, client.value, elevated, &result);
    }
    if (result.output.size() > kPrivateDeviceMaximumOutputBytes) { result.output.clear(); status = ERROR_BUFFER_OVERFLOW; }
    wire::Reply response; response.status = status; response.output_bytes = static_cast<uint32_t>(result.output.size());
    response.portable_prompt = result.portable_prompt;
    if (Transfer(pipe, stop_, client.value, &response, sizeof(response), true) == ERROR_SUCCESS && !result.output.empty())
      Transfer(pipe, stop_, client.value, result.output.data(), response.output_bytes, true);
  }
 private:
  std::wstring directory_, executable_;
  HANDLE stop_;
  std::mutex mutex_;
  Handle reservation_;
  ULONGLONG reservation_until_ = 0;
  std::map<std::wstring, std::shared_ptr<RealmState>> realms_;
};
} // namespace

DWORD RunPrivateDeviceAuthority(const std::wstring& directory, const std::wstring& executable, HANDLE stop) try {
  DWORD status = PublicProcessQuery();
  if (status != ERROR_SUCCESS) return status;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"O:SYG:SYD:P(A;;GA;;;SY)(A;;0x12018b;;;AU)S:(ML;;NW;;;ME)",
      SDDL_REVISION_1, &descriptor, nullptr)) return GetLastError();
  Memory own_descriptor{descriptor}; SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
  Authority authority(directory, executable, stop);
  struct Worker { std::thread thread; std::shared_ptr<std::atomic<bool>> done; };
  std::vector<Worker> workers;
  workers.reserve(32);
  struct Join {
    HANDLE stop; std::vector<Worker>& workers;
    ~Join() { SetEvent(stop); for (auto& worker : workers) if (worker.thread.joinable()) worker.thread.join(); }
  } join{stop, workers};
  // A large encrypted save may take time. Keep accepting authenticated
  // requests for other profiles while this worker joins and saves a stopped
  // realm. Its per-realm lock still excludes a simultaneous restart.
  std::atomic<DWORD> cleanup_error{ERROR_SUCCESS};
  struct Reaper {
    HANDLE stop; std::thread thread;
    ~Reaper() { SetEvent(stop); if (thread.joinable()) thread.join(); }
  } reaper{stop, std::thread([&] {
    DWORD error = ERROR_SUCCESS;
    try {
      while (WaitForSingleObject(stop, 250) == WAIT_TIMEOUT) {
        error = authority.Reap(); if (error != ERROR_SUCCESS) break;
      }
    } catch (const std::bad_alloc&) { error = ERROR_NOT_ENOUGH_MEMORY; }
      catch (...) { error = ERROR_NOT_READY; }
    if (error != ERROR_SUCCESS) { cleanup_error.store(error); SetEvent(stop); }
  })};
  bool first = true;
  while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
    for (auto it = workers.begin(); it != workers.end();) {
      if (it->done->load()) { it->thread.join(); it = workers.erase(it); } else ++it;
    }
    if (workers.size() >= 32) { if (WaitForSingleObject(stop, 25) != WAIT_TIMEOUT) break; continue; }
    Handle pipe(CreateNamedPipeW(kPrivateDevicePipe,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        32, 65536, 65536, 0, &security));
    if (pipe.value == INVALID_HANDLE_VALUE) { status = GetLastError(); break; }
    first = false;
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.value) { status = GetLastError(); break; }
    OVERLAPPED pending{}; pending.hEvent = event.value;
    BOOL connected = ConnectNamedPipe(pipe.value, &pending);
    if (!connected) {
      status = GetLastError();
      if (status == ERROR_IO_PENDING) {
        const HANDLE waits[] = {stop, event.value};
        DWORD waited = WAIT_TIMEOUT;
        waited = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (waited != WAIT_OBJECT_0 + 1) {
          CancelIoEx(pipe.value, &pending); DWORD ignored = 0; GetOverlappedResult(pipe.value, &pending, &ignored, TRUE);
          if (status == ERROR_IO_PENDING) status = ERROR_SUCCESS;
          break;
        }
        DWORD ignored = 0;
        connected = GetOverlappedResult(pipe.value, &pending, &ignored, FALSE);
      } else connected = status == ERROR_PIPE_CONNECTED;
    }
    if (!connected) { status = GetLastError(); break; }
    auto done = std::make_shared<std::atomic<bool>>(false);
    const HANDLE accepted = pipe.value; pipe.value = nullptr;
    workers.push_back({std::thread([&authority, accepted, done] {
      try { authority.Serve(accepted); } catch (...) { }
      done->store(true);
    }), done});
    status = ERROR_SUCCESS;
  }
  SetEvent(stop);
  reaper.thread.join();
  for (auto& worker : workers) if (worker.thread.joinable()) worker.thread.join();
  const DWORD stopped = authority.StopAll();
  return status != ERROR_SUCCESS ? status : cleanup_error.load() != ERROR_SUCCESS ? cleanup_error.load() : stopped;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
  catch (const std::system_error&) { return ERROR_NOT_READY; }
} // namespace gesher::usb_storage
