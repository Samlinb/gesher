// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "protected_runtime_session.h"
#include <userenv.h>
#include "protected_runtime_wire.h"
#include "private_device_control.h"
#include "private_device_wire.h"
#include "private_data_migration.h"
#include "portable_profile.h"
#include "protected_revocation_marker.h"
#include "protected_process_environment.h"
#include "compiler_worker.h"
#include "compiler_admission.h"
#include "published_device_file.h"
#include "confirmed_install_inputs.h"
#include "desktop_resources.h"
#include "desktop_proxy.h"
#include "legacy_documents_drive.h"
#include "native_network_policy.h"
#include "private_system_view.h"
#include "protected_legacy_archive.h"
#include "protected_identity.h"
#include "authority_launch.h"
#include "authority_peer.h"
#include "binder_authority_control.h"
#include "file_seal_authority.h"
#include "binder_listener_factory.h"
#include "block_session.h"
#include "protected_signal.h"
#include "protected_startup_exits.h"
#include "protected_profile_name.h"
#include "protected_owner_journal.h"
#include "protected_owner_marker.h"
#include "protected_owner_jobs.h"
#include "protected_private_directory.h"
#include "protected_storage_policy.h"
#include "protected_tool_paths.h"
#include "protected_usb_observation.h"
#include "windows_machine_environment.h"
#include "../framework/app_container.h"
#include "../framework/legacy_keystore_archive.h"

#include <aclapi.h>
#include <bcrypt.h>
#include <commctrl.h>
#include <sddl.h>
#include <shlobj.h>
#include <winternl.h>
#include <wtsapi32.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <vector>

namespace gesher::usb_storage {
namespace {
namespace container = appcontainer;
namespace wire = runtime_wire;
struct Close { void operator()(void* value) const { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); } };
struct Local { void operator()(void* value) const { if (value) LocalFree(value); } };
struct ServiceClose { void operator()(SC_HANDLE value) const { if (value) CloseServiceHandle(value); } };
using Handle = std::unique_ptr<void, Close>;
using LocalMemory = std::unique_ptr<void, Local>;
using Service = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, ServiceClose>;

std::wstring Wide(const std::u16string& value) {
  return {reinterpret_cast<const wchar_t*>(value.data()), value.size()};
}
bool Same(std::wstring_view first, std::wstring_view second) {
  return first.size() == second.size() && CompareStringOrdinal(first.data(), static_cast<int>(first.size()),
      second.data(), static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
}
std::wstring Quote(std::wstring_view argument) {
  std::wstring result(1, L'"');
  size_t slashes = 0;
  for (wchar_t c : argument) {
    if (c == L'\\') { ++slashes; continue; }
    result.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
    slashes = 0;
    result.push_back(c);
  }
  result.append(slashes * 2, L'\\');
  result.push_back(L'"');
  return result;
}
std::wstring GuestPath(std::wstring path) {
  if (path.size() < 3 || path[1] != L':' || path[2] != L'\\') return {};
  const wchar_t drive = path[0] | 0x20;
  std::replace(path.begin(), path.end(), L'\\', L'/');
  // ART and java.io.File use Unix paths. Match Zygote.fromWindowsPath: paths
  // on the installed runtime's drive use /..., other drives use ADR 0045's
  // explicit /mnt/<drive> form. Guest cwd starts on that runtime drive.
  wchar_t executable[32768]{};
  const DWORD length = GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(std::size(executable)));
  if (length > 2 && length < std::size(executable) && executable[1] == L':' &&
      (executable[0] | 0x20) == drive) return path.substr(2);
  return L"/mnt/" + std::wstring(1, drive) + path.substr(2);
}
bool LocalPath(std::wstring_view path) {
  if (path.size() < 4 || path[1] != L':' || path[2] != L'\\' ||
      (path[0] | 0x20) < L'a' || (path[0] | 0x20) > L'z' ||
      path.find_first_of(L"\"/:", 2) != std::wstring_view::npos ||
      path.find(L'\0') != std::wstring_view::npos) return false;
  size_t at = 3;
  while (at < path.size()) {
    size_t end = path.find(L'\\', at);
    if (end == std::wstring_view::npos) end = path.size();
    const auto component = path.substr(at, end - at);
    if (component.empty() || component == L"." || component == L".." ||
        component.back() == L'.' || component.back() == L' ') return false;
    at = end + 1;
  }
  return true;
}
std::wstring SidText(PSID sid) {
  wchar_t* raw = nullptr;
  if (!ConvertSidToStringSidW(sid, &raw)) return {};
  const LocalMemory release(raw);
  return raw;
}
DWORD HashText(std::wstring_view text, std::wstring* digest) {
  BCRYPT_ALG_HANDLE algorithm = nullptr; BCRYPT_HASH_HANDLE hash = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return ERROR_GEN_FAILURE;
  if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0) { BCryptCloseAlgorithmProvider(algorithm, 0); return ERROR_GEN_FAILURE; }
  std::array<BYTE, 32> bytes{};
  bool ok = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(text.data())),
      static_cast<ULONG>(text.size() * sizeof(wchar_t)), 0) >= 0 &&
      BCryptFinishHash(hash, bytes.data(), static_cast<ULONG>(bytes.size()), 0) >= 0;
  BCryptDestroyHash(hash); BCryptCloseAlgorithmProvider(algorithm, 0);
  if (!ok) return ERROR_GEN_FAILURE;
  constexpr wchar_t hex[] = L"0123456789abcdef"; digest->clear();
  for (BYTE byte : bytes) { digest->push_back(hex[byte >> 4]); digest->push_back(hex[byte & 15]); }
  return ERROR_SUCCESS;
}
uint64_t CreationTime(HANDLE process) {
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
  return (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}
bool HexDigest(std::wstring_view value) {
  return value.size() == 64 && value.find_first_not_of(L"0123456789abcdef") == std::wstring_view::npos;
}
bool PackageName(std::wstring_view value) {
  return !value.empty() && value.size() <= 255 && value.find_first_not_of(
      L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") == std::wstring_view::npos &&
      value.front() != L'.' && value.back() != L'.' && value.find(L"..") == std::wstring_view::npos;
}

DWORD Hash(HANDLE file, std::wstring* digest) {
  LARGE_INTEGER zero{};
  if (!SetFilePointerEx(file, zero, nullptr, FILE_BEGIN)) return GetLastError();
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return ERROR_GEN_FAILURE;
  struct CloseAlgorithm { BCRYPT_ALG_HANDLE value; ~CloseAlgorithm() { BCryptCloseAlgorithmProvider(value, 0); } } owner{algorithm};
  BCRYPT_HASH_HANDLE hash = nullptr;
  if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0) return ERROR_GEN_FAILURE;
  struct CloseHash { BCRYPT_HASH_HANDLE value; ~CloseHash() { BCryptDestroyHash(value); } } hash_owner{hash};
  std::array<BYTE, 65536> buffer{};
  for (;;) {
    DWORD bytes = 0;
    if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &bytes, nullptr)) return GetLastError();
    if (!bytes) break;
    if (BCryptHashData(hash, buffer.data(), bytes, 0) < 0) return ERROR_GEN_FAILURE;
  }
  BYTE result[32]{};
  if (BCryptFinishHash(hash, result, sizeof(result), 0) < 0) return ERROR_GEN_FAILURE;
  constexpr wchar_t hex[] = L"0123456789abcdef";
  digest->clear();
  for (BYTE value : result) { digest->push_back(hex[value >> 4]); digest->push_back(hex[value & 15]); }
  return SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) ? ERROR_SUCCESS : GetLastError();
}

// Android's per-package parents (data/data, data/user_de/0) are trusted roots:
// private-data isolation transitions require SYSTEM ownership and a protected
// DACL on them. Earlier sessions let the guest create them, owned by the
// runtime identity with an inherited DACL. Convert exactly that case, once,
// on the pinned directory; PrivateDirectory then validates the result as it
// validates every other root. Any other owner is left for that validation.
DWORD AdoptRuntimeDirectory(const std::wstring& path, PSID runtime_user) {
  const Handle directory(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_DAC | WRITE_OWNER,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (directory.get() == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ERROR_SUCCESS : error;
  }
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(directory.get(), &info)) return GetLastError();
  if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    return ERROR_ACCESS_DENIED;
  }
  PSID owner = nullptr;
  PSECURITY_DESCRIPTOR actual = nullptr;
  DWORD status = GetSecurityInfo(directory.get(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
      &owner, nullptr, nullptr, nullptr, &actual);
  const LocalMemory release(actual);
  if (status != ERROR_SUCCESS) return status;
  if (!owner || !runtime_user || !EqualSid(owner, runtime_user)) return ERROR_SUCCESS;
  PSECURITY_DESCRIPTOR raw = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &raw, nullptr)) return GetLastError();
  const LocalMemory security(raw);
  PSID system_owner = nullptr; PACL acl = nullptr; BOOL present = FALSE, defaulted = FALSE;
  if (!GetSecurityDescriptorOwner(raw, &system_owner, &defaulted) || !system_owner ||
      !GetSecurityDescriptorDacl(raw, &present, &acl, &defaulted) || !present || !acl) {
    return ERROR_INVALID_SECURITY_DESCR;
  }
  return SetSecurityInfo(directory.get(), SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
      system_owner, nullptr, acl, nullptr);
}

// Only RunProtectedAndroid calls this, after the installed LocalSystem
// entrypoint validated the fixed installation and its ancestors. The bounded
// last-startup record is outside the guest runtime/data and is never an input.
// Do not accept a caller-selected filename, export resources, or change the
// actual startup result if writing diagnostics fails.
enum class LifecycleLog { kStartup, kInstallation };
void RecordStartup(const std::wstring& directory, const char* stage, DWORD status,
                   const ProtectedIdentityCleanup& cleanup = {}, const char* launch_stage = "none",
                   const StartupExits& exits = {},
                   std::string_view runtime_acl_detail = {}, const char* runtime_acl_phase = nullptr,
                   LifecycleLog log = LifecycleLog::kStartup,
                   const char* private_directory_reason = nullptr) noexcept {
  struct PreserveError {
    DWORD value = GetLastError();
    ~PreserveError() { SetLastError(value); }
  } preserve_error;
  try {
    PSECURITY_DESCRIPTOR raw = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1, &raw, nullptr)) return;
    const LocalMemory security(raw);
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), raw, FALSE};
    const auto path = directory + (log == LifecycleLog::kInstallation ? L"\\protected-installation.log" : L"\\protected-startup.log");
    const Handle file(CreateFileW(path.c_str(),
        FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL, FILE_SHARE_READ,
        &attributes, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE) return;
    BY_HANDLE_FILE_INFORMATION information{};
    if (GetFileType(file.get()) != FILE_TYPE_DISK || !GetFileInformationByHandle(file.get(), &information) ||
        information.nNumberOfLinks != 1 || (information.dwFileAttributes &
        (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))) return;
    PSID owner = nullptr;
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR actual = nullptr;
    const DWORD queried = GetSecurityInfo(file.get(), SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &acl, nullptr, &actual);
    const LocalMemory actual_security(actual);
    if (queried != ERROR_SUCCESS || !owner || !acl || !IsValidAcl(acl) ||
        (!IsWellKnownSid(owner, WinLocalSystemSid) && !IsWellKnownSid(owner, WinBuiltinAdministratorsSid))) return;
    for (DWORD i = 0; i < acl->AceCount; ++i) {
      void* entry = nullptr;
      if (!GetAce(acl, i, &entry)) return;
      const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
      if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) return;
      PSID principal = const_cast<DWORD*>(&ace->SidStart);
      if (!IsWellKnownSid(principal, WinLocalSystemSid) &&
          !IsWellKnownSid(principal, WinBuiltinAdministratorsSid)) return;
    }
    const std::string exit_fields = StartupExitFields(exits);
    char record[1024]{};
    const int length = std::snprintf(record, sizeof(record),
        "Gesher protected startup: stage=%s win32=%lu profile_cleanup_win32=%lu privilege_restore_win32=%lu portable_commit_win32=%lu launch_stage=%s%s%s%s%.*s%s%s\r\n",
        stage, static_cast<unsigned long>(status), static_cast<unsigned long>(cleanup.profile_error.load()),
        static_cast<unsigned long>(cleanup.privilege_restore_error), static_cast<unsigned long>(cleanup.portable_commit_error.load()), launch_stage, exit_fields.c_str(),
        runtime_acl_phase ? " runtime_acl_phase=" : "", runtime_acl_phase ? runtime_acl_phase : "",
        static_cast<int>(runtime_acl_detail.size()), runtime_acl_detail.empty() ? "" : runtime_acl_detail.data(),
        // A fixed PrivateDirectoryReasonCode literal: no path, SID or name.
        private_directory_reason ? " private_directory_reason=" : "",
        private_directory_reason ? private_directory_reason : "");
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(record)) return;
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(file.get(), zero, nullptr, FILE_BEGIN) || !SetEndOfFile(file.get())) return;
    DWORD written = 0;
    WriteFile(file.get(), record, static_cast<DWORD>(length), &written, nullptr);
  } catch (...) {
    // Diagnostics are optional; the original API status remains authoritative.
  }
}

DWORD PipeSecurity(HANDLE process, LocalMemory* descriptor) {
  HANDLE raw = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &raw)) return GetLastError();
  const Handle token(raw);
  alignas(TOKEN_GROUPS) BYTE groups[sizeof(TOKEN_GROUPS) + SECURITY_MAX_SID_SIZE]{};
  alignas(TOKEN_APPCONTAINER_INFORMATION) BYTE lowbox[sizeof(TOKEN_APPCONTAINER_INFORMATION) + SECURITY_MAX_SID_SIZE]{};
  DWORD bytes = 0;
  if (!GetTokenInformation(raw, TokenLogonSid, groups, sizeof(groups), &bytes) ||
      !GetTokenInformation(raw, TokenAppContainerSid, lowbox, sizeof(lowbox), &bytes)) return GetLastError();
  const auto* logon = reinterpret_cast<const TOKEN_GROUPS*>(groups);
  const auto* app = reinterpret_cast<const TOKEN_APPCONTAINER_INFORMATION*>(lowbox);
  if (logon->GroupCount != 1) return ERROR_ACCESS_DENIED;
  alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  if (!app->TokenAppContainer && !GetTokenInformation(raw, TokenUser, user, sizeof(user), &bytes)) return GetLastError();
  const std::wstring logon_sid = SidText(logon->Groups[0].Sid), app_sid = SidText(app->TokenAppContainer ?
      app->TokenAppContainer : reinterpret_cast<TOKEN_USER*>(user)->User.Sid);
  if (logon_sid.empty() || app_sid.empty()) return ERROR_INVALID_SID;
  const std::wstring policy = L"O:SYG:SYD:P(A;;FA;;;SY)(A;;0x12018b;;;" + logon_sid +
      L")(A;;0x12018b;;;" + app_sid + L")S:(ML;;NW;;;LW)";
  PSECURITY_DESCRIPTOR converted = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(policy.c_str(), SDDL_REVISION_1,
      &converted, nullptr)) return GetLastError();
  descriptor->reset(converted);
  return ERROR_SUCCESS;
}

DWORD WaitIo(HANDLE pipe, OVERLAPPED* pending, HANDLE stop, HANDLE process, DWORD timeout, DWORD* bytes) {
  const HANDLE waits[] = {stop, process, pending->hEvent};
  const DWORD waited = WaitForMultipleObjects(3, waits, FALSE, timeout);
  if (waited == WAIT_OBJECT_0 + 2) return GetOverlappedResult(pipe, pending, bytes, FALSE) ? ERROR_SUCCESS : GetLastError();
  const DWORD error = waited == WAIT_TIMEOUT ? ERROR_TIMEOUT : waited == WAIT_FAILED ? GetLastError() : ERROR_OPERATION_ABORTED;
  CancelIoEx(pipe, pending);
  GetOverlappedResult(pipe, pending, bytes, TRUE);
  return error;
}
DWORD Transfer(AuthorityPeer& peer, HANDLE stop, void* data, DWORD bytes, bool writing, bool idle = false) {
  const Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!event) return GetLastError();
  auto* cursor = static_cast<std::byte*>(data);
  const ULONGLONG deadline = GetTickCount64() + 30000;
  while (bytes) {
    if (!idle && GetTickCount64() >= deadline) return ERROR_TIMEOUT;
    OVERLAPPED pending{};
    pending.hEvent = event.get();
    ResetEvent(event.get());
    DWORD count = 0;
    const BOOL done = writing ? WriteFile(peer.pipe(), cursor, bytes, nullptr, &pending)
                              : ReadFile(peer.pipe(), cursor, bytes, nullptr, &pending);
    if (!done && GetLastError() != ERROR_IO_PENDING) return GetLastError();
    const DWORD status = done ? (GetOverlappedResult(peer.pipe(), &pending, &count, FALSE) ? ERROR_SUCCESS : GetLastError())
        : WaitIo(peer.pipe(), &pending, stop, peer.process(), idle ? INFINITE : 30000, &count);
    if (status != ERROR_SUCCESS) return status;
    if (!count || count > bytes) return ERROR_BROKEN_PIPE;
    cursor += count;
    bytes -= count;
  }
  return ERROR_SUCCESS;
}

struct Profile {
  HANDLE token;
  std::wstring name;
  container::Sid sid;
  // Independent of each launch's pin: Entry destroys its Profile before its
  // launch, and a fresh Profile may reuse a separately authenticated leaf.
  Handle package_objects;
  DWORD Create() {
    if (!ImpersonateLoggedOnUser(token)) return GetLastError();
    const DWORD status = container::EnsureProfile(name, name, &sid);
    if (!RevertToSelf()) std::abort();
    return status;
  }
  DWORD PinPackageObjects(const AuthorityLaunch& launch) {
    const HANDLE source = launch.package_objects();
    if (!source) return ERROR_INVALID_HANDLE;
    using Compare = BOOL(WINAPI*)(HANDLE, HANDLE);
    const HMODULE base = GetModuleHandleW(L"kernelbase.dll");
    const auto compare = base ? reinterpret_cast<Compare>(GetProcAddress(base, "CompareObjectHandles")) : nullptr;
    if (!compare) return ERROR_PROC_NOT_FOUND;
    if (package_objects) return compare(package_objects.get(), source) ? ERROR_SUCCESS : ERROR_NOT_SAME_OBJECT;
    HANDLE raw = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &raw,
        READ_CONTROL | 0x0001 | 0x0002, FALSE, 0)) return GetLastError();
    Handle retained(raw);
    DWORD flags = 0;
    if (!GetHandleInformation(raw, &flags)) return GetLastError();
    if ((flags & HANDLE_FLAG_INHERIT) || !compare(raw, source)) return ERROR_NOT_SAME_OBJECT;
    // Startup is sequential; later callers hold Session::mutex_ through Create
    // and this publication. Never silently replace an already-retained leaf.
    package_objects = std::move(retained);
    return ERROR_SUCCESS;
  }
};

struct Entry {
  std::unique_ptr<NativeNetworkPolicy> native_network;
  std::unique_ptr<AuthorityLaunch> launch;
  std::unique_ptr<AuthorityPeer> peer;
  std::shared_ptr<Profile> profile;
  std::thread worker;
  uint64_t registration = 0;
  uint64_t parent = 0;
  uint64_t root_app = 0;
  uint64_t start_time = 0;
  uint32_t uid = 0;
  bool system_server = false;
  bool operator_process = false;
  bool fork_child = false;
  bool unisolated = false;
  bool initialized = false;
  bool internet = false;
  bool exit_observed = false;
  bool selected_initial = false;
  std::atomic<bool> finished{false};
  std::wstring package, digest, signer, apk, installation;
  Handle apk_pin;
  Handle proxy_reply;
  std::vector<Handle> archive_pins;
  std::array<Handle, 3> standard;
  std::shared_ptr<void> log_mutex;
  std::shared_ptr<BlockSession> block;
  std::unique_ptr<ProtectedSignalChannel> signals;
  std::vector<std::wstring> app_environment;
  std::wstring working_directory;
};

struct CompilerResources {
  std::shared_ptr<Profile> profile;
  std::vector<std::pair<std::wstring, bool>> grants;
  std::atomic<DWORD>* error = nullptr;
  ~CompilerResources() {
    if (!profile) return;
    DWORD status = ERROR_SUCCESS;
    for (const auto& [path, tree] : grants) {
      const DWORD result = tree ? container::RevokeTree(path, profile->sid.value) : container::Revoke(path, profile->sid.value);
      if (result != ERROR_SUCCESS && result != ERROR_FILE_NOT_FOUND && result != ERROR_PATH_NOT_FOUND) status = result;
    }
    profile->package_objects.reset();
    if (ImpersonateLoggedOnUser(profile->token)) {
      const DWORD result = container::DeleteContainerProfile(profile->name);
      if (!RevertToSelf()) std::abort();
      if (result != ERROR_SUCCESS) status = result;
    } else status = GetLastError();
    if (status != ERROR_SUCCESS && error) error->store(status);
  }
};

struct UsbQuery {
  UsbObservationKind kind{};
  std::wstring path;
};

DWORD CreateOwnedJob(Handle* output) {
  HANDLE raw = nullptr;
  const DWORD status = CreateProtectedOwnerJob(&raw);
  if (status == ERROR_SUCCESS) output->reset(raw);
  return status;
}

DWORD StopOwnedJob(HANDLE job, DWORD milliseconds = 5000) {
  return StopProtectedOwnerJob(job, milliseconds);
}

class Session {
 public:
  Session(std::wstring directory, const ProtectedSessionOptions& options, HANDLE stop,
          ProtectedIdentityCleanup& cleanup)
      : directory_(std::move(directory)), options_(options), stop_(stop), cleanup_(cleanup),
        desktop_ready_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
  ~Session() {
    SetEvent(stop_);
    DWORD users_stopped = ERROR_SUCCESS;
    const ULONGLONG job_deadline = GetTickCount64() + 15000;
    const auto terminate = [](const AuthorityLaunch* launch) {
      if (!launch || WaitForSingleObject(launch->process(), 0) == WAIT_OBJECT_0) return;
      // Initiate all exits before joining workers. Windows can return access
      // denied while an already-exiting process is not signaled yet. The
      // mandatory retained-process Stop/wait below decides success or failure
      // within the existing deadline; do not latch this provisional error.
      TerminateProcess(launch->process(), ERROR_OPERATION_ABORTED);
    };
    {
      std::lock_guard lock(mutex_);
      const auto stop_job = [&](HANDLE job) {
        const ULONGLONG now = GetTickCount64();
        const DWORD status = StopOwnedJob(job, now < job_deadline ? static_cast<DWORD>(job_deadline - now) : 0);
        if (status != ERROR_SUCCESS) users_stopped = status;
      };
      for (const auto& [owner, job] : installation_jobs_) stop_job(job.get());
      for (auto& [id, compiler] : compilers_) {
        const DWORD status = compiler.worker->Stop();
        if (status != ERROR_SUCCESS) users_stopped = status;
      }
      stop_job(system_job_.get());
      stop_job(broker_job_.get());
      for (auto& [id, entry] : processes_) terminate(entry->launch.get());
    }
    terminate(manager_.get());
    terminate(broker_.get());
    if (reaper_worker_.joinable()) reaper_worker_.join();
    for (auto& [id, entry] : processes_) if (entry->worker.joinable()) entry->worker.join();
    if (listener_worker_.joinable()) listener_worker_.join();
    if (media_worker_.joinable()) media_worker_.join();
    // TerminateProcess is asynchronous. Retain and wait on the exact creation
    // handles before unloading a hive which any guest may still be using.
    // A shared deadline bounds the wait even with many admitted commands.
    const ULONGLONG deadline = GetTickCount64() + 15000;
    const auto wait_stopped = [&users_stopped, deadline](AuthorityLaunch* launch) {
      if (!launch) return;
      const ULONGLONG now = GetTickCount64();
      const DWORD status = launch->Stop(now < deadline ? static_cast<DWORD>(deadline - now) : 0);
      if (status != ERROR_SUCCESS && users_stopped == ERROR_SUCCESS) users_stopped = status;
    };
    for (auto& [id, entry] : processes_) wait_stopped(entry->launch.get());
    wait_stopped(manager_.get());
    wait_stopped(broker_.get());
    processes_.clear();
    compilers_.clear();
    CleanupOwners(true);
    manager_.reset();
    broker_.reset();
    factory_.reset();
    registration_.reset();
    listeners_.reset();
    media_control_.reset();
    media_processes_.clear();
    control_panels_.clear();
    desktop_resources_.reset();
    system_view_pins_.reset();
    if (users_stopped == ERROR_SUCCESS) {
      for (auto* file : {&desktop_ready_file_, &desktop_state_file_}) {
        const DWORD retired = file->Retire();
        if (retired != ERROR_SUCCESS) {
          cleanup_.profile_error.store(retired);
          RecordStartup(directory_, "runtime.retire-device-state", retired, cleanup_);
        }
      }
    }
    if (portable_) {
      const DWORD committed = users_stopped == ERROR_SUCCESS ? portable_->Commit() : users_stopped;
      cleanup_.portable_commit_error.store(committed);
      if (committed != ERROR_SUCCESS) RecordStartup(directory_, "runtime.portable-data-save", committed, cleanup_);
      portable_.reset(); // Erase the session key before unloading its Windows identity.
    }
    service_profile_.reset();
    desktop_resources_.reset();
    const DWORD prior_cleanup = cleanup_.profile_error.load();
    const DWORD unloaded = identity_ ? identity_->UnloadProfile(users_stopped) : ERROR_SUCCESS;
    if (users_stopped != ERROR_SUCCESS || unloaded != ERROR_SUCCESS) {
      RecordStartup(directory_, users_stopped != ERROR_SUCCESS ? "runtime.stop-users" :
          prior_cleanup != ERROR_SUCCESS ? "runtime.prior-owner-stop" : "runtime.unload-profile",
          users_stopped != ERROR_SUCCESS ? users_stopped : unloaded, cleanup_);
    }
  }
  DWORD Run(const std::wstring& executable, std::unique_ptr<HostDisk> selected);
  DWORD ExecuteOperator(const PrivateDeviceRequest& request, HANDLE caller_token, HANDLE caller_process, PrivateDeviceReply* reply, const char** operation_stage);
  DWORD LaunchDesktopMedia(const binder::desktop_media_wire::Request& request, HANDLE broker, HANDLE* process);
  HANDLE ready_event() const { return desktop_ready_.get(); }
  bool desktop_ready() const { return desktop_booted_.load(); }
  DWORD PublishDesktopState(const Entry& server);
  DWORD ScopeProfile(std::wstring* name) const {
    if (!options_.persistent_device) return ERROR_SUCCESS;
    std::wstring hash; const DWORD status = HashText(data_ + L"|" + *name, &hash);
    if (status == ERROR_SUCCESS) *name = L"Gesher.Desktop." + hash.substr(0, 40);
    return status;
  }
  const char* startup_stage() const { return startup_stage_; }
  // Static PrivateDirectoryReasonCode literal, only while the stage that
  // failed private-directory validation is still the reported stage.
  const char* private_directory_reason() const {
    return private_directory_stage_ && private_directory_stage_ == startup_stage_ ? private_directory_reason_ : nullptr;
  }
  PortableUnlockPrompt portable_prompt() const { return portable_prompt_.load(); }
  const char* runtime_acl_phase() const { return runtime_acl_phase_; }
  void TakeRuntimeAclDetail(std::string* detail) { detail->swap(runtime_acl_detail_); }
  const char* launch_stage() const { return launch_stage_; }
  StartupExits startup_exits() const { return {broker_exit_, system_server_exit_}; }
 private:
  DWORD ValidatePrivateDirectory(const std::wstring& path, PSID runtime_user, bool allow_packages, PSID desktop_user) {
    PrivateDirectoryDiagnostic diagnostic;
    diagnostic.desktop_user = desktop_user;
    const DWORD status = PrivateDirectory(path, runtime_user, allow_packages, &diagnostic);
    private_directory_stage_ = status == ERROR_SUCCESS ? nullptr : startup_stage_;
    private_directory_reason_ = status == ERROR_SUCCESS ? nullptr : PrivateDirectoryReasonCode(diagnostic.reason);
    return status;
  }
  DWORD PrepareData(HANDLE desktop, const std::wstring& executable);
  DWORD MigrateDesktopData(HANDLE desktop);
  DWORD CreateProfile(const std::wstring& name, std::shared_ptr<Profile>* profile);
  DWORD StartEntry(std::unique_ptr<Entry> entry, const std::wstring& binary, std::wstring arguments,
                   std::vector<std::wstring> additions, Entry** created, const char** launch_stage = nullptr);
  void Serve(Entry& entry);
  void Reap();
  DWORD TerminateTree(Entry& entry, DWORD code);
  DWORD Dispatch(Entry& entry, const wire::Request& request, const std::vector<std::byte>& payload, wire::Reply* reply);
  DWORD ArchiveLegacyKeys(Entry& entry, const wire::Request& request, const std::vector<std::byte>& payload, wire::Reply* reply);
  DWORD ResolveProxy(Entry& entry, const wire::Request& request, const std::vector<std::byte>& payload, wire::Reply* reply);
  DWORD Spawn(Entry& requester, const wire::Request& request, const std::vector<std::byte>& payload, wire::Reply* reply);
  DWORD SpawnCompiler(Entry& requester, const wire::Request& request, const std::vector<std::byte>& payload, wire::Reply* reply);
  DWORD EnrollFork(Entry& requester, const wire::Request& request, const std::vector<std::byte>& payload, wire::Reply* reply);
  DWORD SpawnCommand(Entry& requester, const wire::Request& request, const std::vector<std::byte>& payload, wire::Reply* reply);
  DWORD Initialize(Entry& entry, wire::Reply* reply);
  DWORD ValidateUsbObservation(const Entry& entry, const wire::Request& request,
                              const std::vector<std::byte>& payload, UsbQuery* query);
  DWORD ObserveUsb(const Entry& entry, const UsbQuery& query, wire::Reply* reply);
  DWORD PinApk(const std::wstring& path, const std::wstring& digest, Handle* file);
  DWORD PinArchives(const wire::SpawnIdentity& identity, std::vector<Handle>* pins);
  DWORD ChangeInstallation(Entry& entry, const wire::Request& request, const std::vector<std::byte>& payload);
  DWORD RetireOwner(const std::wstring& package, const std::wstring& owner);
  DWORD Isolation(Entry& entry, const wire::Request& request, const std::vector<std::byte>& payload);
  PrivatePackageTransition Transition(const std::wstring& package, const std::wstring& owner, bool desktop);
  DWORD DesktopGrants(const std::wstring& package, bool enabled);
  DWORD OpenControlPanel();
  DWORD RecoverRevocations();
  DWORD StopInstallation(const std::wstring& package, const std::wstring& installation);
  DWORD PinOwner(const Entry& entry, Handle* marker);
  DWORD PrepareOwner(Entry& entry, ProtectedOwnerJournal& journal);
  DWORD PrepareOwnerDirectory(const std::wstring& package, std::wstring* directory);
  DWORD InstallationJob(const Entry& entry, HANDLE* job);
  DWORD StopLegacyProfile(PSID profile);
  void CleanupOwners(bool stopping = false);
  DWORD GrantAppFiles(Entry& entry);
  DWORD MakeLogs(Entry& entry);
  std::wstring Environment(uint32_t uid, const std::vector<std::wstring>& additions, const std::wstring& temporary);
  DWORD DesktopEnvironment(uint32_t uid, const std::vector<std::wstring>& additions, const std::wstring& temporary, std::wstring* result);
  std::wstring Temporary(const Entry& entry) const {
    return root_ + L"\\tmp\\" + (entry.system_server ? L"server" : entry.operator_process ?
        L"operator." + std::to_wstring(entry.registration) : entry.package + L"." + entry.installation);
  }
  std::wstring VmOptions() const;
  bool AllowedEnvironment(const std::wstring& entry, bool command = false) const;
  Entry* Find(uint32_t pid, uint64_t start_time);
  Entry* Root(Entry& entry);

  std::wstring directory_, runtime_, root_, data_, stage_, base_environment_, binder_data_, desktop_sid_, owner_state_;
  std::wstring system_view_;
  std::shared_ptr<void> system_view_pins_;
  std::unique_ptr<PortableProfile> portable_;
  std::atomic<PortableUnlockPrompt> portable_prompt_{PortableUnlockPrompt::kNone};
  ProtectedSessionOptions options_;
  HANDLE stop_;
  ProtectedIdentityCleanup& cleanup_;
  Handle ready_;
  Handle desktop_ready_;
  PublishedDeviceFile desktop_state_file_, desktop_ready_file_;
  std::atomic<bool> desktop_booted_{false};
  Handle staged_apk_;
  Handle media_root_pin_;
  std::wstring media_nt_root_;
  Handle desktop_token_;
  Handle system_job_;
  Handle broker_job_;
  std::map<std::pair<std::wstring, std::wstring>, Handle> installation_jobs_;
  std::map<std::pair<std::wstring, std::wstring>, uint64_t> stopped_through_;
  std::set<std::pair<std::wstring, std::wstring>> revoked_installations_;
  std::wstring staged_path_;
  wchar_t documents_drive_ = 0;
  std::unique_ptr<ProtectedIdentity> identity_;
  std::unique_ptr<DesktopResources> desktop_resources_;
  container::Sid runtime_capability_;
  std::shared_ptr<Profile> service_profile_;
  std::unique_ptr<AuthorityLaunch> broker_, manager_;
  std::vector<std::unique_ptr<AuthorityLaunch>> control_panels_;
  std::unique_ptr<BinderAuthorityControl> registration_, listeners_, media_control_;
  std::vector<std::unique_ptr<AuthorityLaunch>> media_processes_;
  std::set<const AuthorityLaunch*> filesystem_helpers_;
  std::unique_ptr<BinderListenerFactory> factory_;
  std::thread listener_worker_;
  std::thread media_worker_;
  std::thread reaper_worker_;
  std::mutex mutex_;
  std::map<uint64_t, std::unique_ptr<Entry>> processes_;
  struct Compile { std::wstring package; std::unique_ptr<CompilerWorker> worker; };
  std::map<uint64_t, Compile> compilers_;
  struct Exit {
    uint64_t parent, start_time;
    DWORD pid, code;
    bool application;
  };
  std::map<uint64_t, Exit> exits_;
  std::map<std::wstring, std::weak_ptr<void>> log_mutexes_;
  std::vector<std::wstring> retired_profiles_;
  ULONGLONG next_owner_cleanup_ = 0;
  std::unique_ptr<HostDisk> selected_;
  uint64_t next_id_ = 3;
  bool application_started_ = false;
  std::optional<DWORD> broker_exit_;
  std::optional<DWORD> system_server_exit_;
  const char* startup_stage_ = "runtime.begin";
  const char* private_directory_stage_ = nullptr;
  const char* private_directory_reason_ = nullptr;
  std::string runtime_acl_detail_;
  const char* runtime_acl_phase_ = nullptr;
  const char* launch_stage_ = "none";
};

DWORD Session::CreateProfile(const std::wstring& name, std::shared_ptr<Profile>* profile) {
  auto value = std::make_shared<Profile>();
  value->token = identity_->token();
  value->name = name;
  const DWORD status = value->Create();
  if (status == ERROR_SUCCESS) *profile = std::move(value);
  return status;
}

std::wstring Session::VmOptions() const {
  std::wstring jars;
  for (const wchar_t* name : {L"core-oj", L"core-libart", L"core-icu4j", L"framework", L"gesher-app"}) {
    if (!jars.empty()) jars.push_back(L':');
    jars += GuestPath(runtime_ + L"\\" + name + L".jar");
  }
  return Quote(L"-Xbootclasspath:" + jars) + L" " + Quote(L"-Ximage:" + GuestPath(runtime_ + L"\\framework\\boot.art"));
}
std::wstring Session::Environment(uint32_t uid, const std::vector<std::wstring>& additions,
                                 const std::wstring& temporary) {
  std::wstring result = PrivateProcessEnvironmentBase(base_environment_, additions);
  for (const auto& value : {L"GESHER_UID=" + std::to_wstring(uid),
                           L"GESHER_BINDER_UID=" + std::to_wstring(uid),
                           L"TEMP=" + temporary, L"TMP=" + temporary}) {
    result += value; result.push_back(L'\0');
  }
  for (const auto& value : additions) { result += value; result.push_back(L'\0'); }
  result.push_back(L'\0');
  return result;
}
DWORD Session::DesktopEnvironment(uint32_t uid, const std::vector<std::wstring>& additions,
    const std::wstring& temporary, std::wstring* result) {
  const auto original = Environment(uid, additions, temporary); result->clear();
  for (size_t at = 0; at < original.size() && original[at];) {
    const auto end = original.find(L'\0', at);
    const auto item = original.substr(at, end - at);
    const auto key = item.substr(0, item.find(L'=')); bool skip = false;
    for (const auto* profile : {L"USERPROFILE", L"APPDATA", L"LOCALAPPDATA", L"HOMEDRIVE", L"HOMEPATH", L"GESHER_DESKTOP_RESOURCES"})
      if (Same(key, profile)) skip = true;
    if (!skip) { *result += item; result->push_back(L'\0'); }
    at = end + 1;
  }
  for (const auto& item : {std::pair{&FOLDERID_Profile, L"USERPROFILE"}, std::pair{&FOLDERID_RoamingAppData, L"APPDATA"},
       std::pair{&FOLDERID_LocalAppData, L"LOCALAPPDATA"}}) {
    PWSTR path = nullptr;
    const HRESULT status = SHGetKnownFolderPath(*item.first, KF_FLAG_DONT_VERIFY, desktop_token_.get(), &path);
    if (FAILED(status)) return HRESULT_CODE(status);
    *result += std::wstring(item.second) + L"=" + path; result->push_back(L'\0'); CoTaskMemFree(path);
  }
  result->push_back(L'\0'); return ERROR_SUCCESS;
}

bool Session::AllowedEnvironment(const std::wstring& value, bool command) const {
  const size_t equal = value.find(L'=');
  if (equal == std::wstring::npos || value.find(L'\0') != std::wstring::npos || value.size() > 8192) return false;
  const auto key = std::wstring_view(value).substr(0, equal);
  // SystemServer selects this existing ABI adaptation from the installed APK.
  // It changes guest Build properties, never the authority's native executable.
  if (key == L"GESHER_APP_ABI") return !command && value == L"GESHER_APP_ABI=arm64-v8a";
  for (const wchar_t* allowed : {L"GESHER_DISPLAY", L"GESHER_APP_WINDOW", L"GESHER_SEPARATE_WINDOWS",
      L"GESHER_INET", L"GESHER_LAN", L"GESHER_HOST_LOOPBACK", L"GESHER_ISOLATION_APPROVED", L"GESHER_PROXY", L"HTTP_PROXY", L"HTTPS_PROXY", L"ALL_PROXY", L"NO_PROXY", L"GESHER_APP_USER_MODEL_ID"}) {
    if (key == allowed) return true;
  }
  if (command) {
    for (const wchar_t* allowed : {L"LANG", L"LC_ALL", L"LC_CTYPE", L"TZ", L"HOME", L"PWD", L"TMPDIR", L"LD_LIBRARY_PATH"}) {
      if (key == allowed) return true;
    }
  }
  return false;
}

DWORD Session::MigrateDesktopData(HANDLE desktop) {
  startup_stage_ = "data.private-migration.desktop-location";
  std::wstring source = options_.desktop_profile;
  if (source.empty()) {
    PWSTR value = nullptr;
    const HRESULT found = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, desktop, &value);
    if (FAILED(found)) return HRESULT_CODE(found);
    source = value; CoTaskMemFree(value); source += L"\\Gesher";
  }
  if (!LocalPath(source)) return ERROR_INVALID_NAME;
  source += L"\\data";
  Handle fence;
  bool owns_fence = false;
  struct ReleaseFence { Handle& handle; bool& owned; ~ReleaseFence() { if (owned) ReleaseMutex(handle.get()); } } release{fence, owns_fence};
  const auto stop_legacy = [&]() -> DWORD {
    // Retain exact generation handles while terminating only this installed
    // runtime's desktop-user processes. Other Windows programs are untouched.
    const auto stop_processes = [&]() -> DWORD {
      startup_stage_ = "data.private-migration.stop-legacy.snapshot";
      Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
      if (snapshot.get() == INVALID_HANDLE_VALUE) return GetLastError();
      PROCESSENTRY32W item{}; item.dwSize = sizeof(item);
      if (!Process32FirstW(snapshot.get(), &item)) return GetLastError();
      do {
        bool runtime_tool = false;
        for (const auto* name : {L"dalvikvm.exe", L"binderd.exe", L"servicemanager.exe", L"gesher-exec.exe", L"dex2oat.exe", L"profman.exe"})
          if (Same(item.szExeFile, name)) runtime_tool = true;
        if (!runtime_tool) continue;
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, item.th32ProcessID));
        if (!process || WaitForSingleObject(process.get(), 0) != WAIT_TIMEOUT) continue;
        // The process can retire between the liveness check and inspection.
        // Wait only on this retained object; no unverified process is stopped.
        const auto retired = [&] { return WaitForSingleObject(process.get(), 15000) == WAIT_OBJECT_0; };
        wchar_t image[32768]{}; DWORD length = static_cast<DWORD>(std::size(image));
        startup_stage_ = "data.private-migration.stop-legacy.image";
        if (!QueryFullProcessImageNameW(process.get(), 0, image, &length)) {
          const DWORD error = GetLastError(); if (retired()) continue; return error;
        }
        if (!Same(std::wstring_view(image, length), runtime_ + L"\\" + item.szExeFile)) continue;
        HANDLE token_raw = nullptr;
        startup_stage_ = "data.private-migration.stop-legacy.token";
        if (!OpenProcessToken(process.get(), TOKEN_QUERY, &token_raw)) {
          const DWORD error = GetLastError(); if (retired()) continue; return error;
        }
        Handle token(token_raw); DWORD session = 0, size = 0;
        alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
        startup_stage_ = "data.private-migration.stop-legacy.identity";
        if (!GetTokenInformation(token.get(), TokenUser, user, sizeof(user), &size) ||
            !GetTokenInformation(token.get(), TokenSessionId, &session, sizeof(session), &size)) {
          const DWORD error = GetLastError(); if (retired()) continue; return error;
        }
        if (session != options_.desktop_session || SidText(reinterpret_cast<TOKEN_USER*>(user)->User.Sid) != desktop_sid_) continue;
        startup_stage_ = "data.private-migration.stop-legacy.terminate";
        const DWORD stopped = StopRetainedProcess(process.get(), ERROR_OPERATION_ABORTED, 15000);
        if (stopped != ERROR_SUCCESS) return stopped;
      } while (Process32NextW(snapshot.get(), &item));
      return GetLastError() == ERROR_NO_MORE_FILES ? ERROR_SUCCESS : GetLastError();
    };
    DWORD status = stop_processes();
    if (status != ERROR_SUCCESS) return status;
    std::wstring guest = GuestPath(source);
    uint32_t hash = 0;
    for (wchar_t value : guest) hash = 31 * hash + static_cast<uint16_t>(towlower(value));
    wchar_t hex[9]{}; swprintf_s(hex, L"%x", hash);
    const std::wstring name = L"\\Sessions\\" + std::to_wstring(options_.desktop_session) +
        L"\\BaseNamedObjects\\gesher-" + hex + L"-device";
    using Create = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, BOOLEAN);
    const auto create = reinterpret_cast<Create>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateMutant"));
    startup_stage_ = "data.private-migration.stop-legacy.fence-create";
    if (!create || name.size() > USHRT_MAX / 2) return ERROR_PROC_NOT_FOUND;
    UNICODE_STRING text{static_cast<USHORT>(name.size() * 2), static_cast<USHORT>(name.size() * 2), const_cast<wchar_t*>(name.data())};
    OBJECT_ATTRIBUTES attributes{}; attributes.Length = sizeof(attributes); attributes.ObjectName = &text;
    attributes.Attributes = 0x80 | 0x40; // OBJ_OPENIF | OBJ_CASE_INSENSITIVE
    HANDLE raw = nullptr; const NTSTATUS result = create(&raw, SYNCHRONIZE | MUTANT_QUERY_STATE | 0x0001, &attributes, FALSE);
    if (result < 0) return ERROR_ACCESS_DENIED;
    startup_stage_ = "data.private-migration.stop-legacy.fence-wait";
    fence.reset(raw); const DWORD wait = WaitForSingleObject(raw, 15000);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) return wait == WAIT_TIMEOUT ? ERROR_BUSY : GetLastError();
    owns_fence = true;
    return stop_processes();
  };
  PrivateDataMigration migration;
  migration.source_data = source; migration.target_data = data_; migration.journal_directory = owner_state_;
  migration.desktop_token = desktop; migration.private_token = identity_->token();
  migration.elevated_consent = options_.elevated_migration_consent;
  migration.system_server_sid = service_profile_->sid.value; migration.stop_legacy = stop_legacy;
  migration.diagnostic_stage = &startup_stage_;
  return MigratePrivateData(migration);
}

DWORD Session::PrepareData(HANDLE desktop, const std::wstring& executable) {
  // Only classifies an ACE PrivateDirectory already rejected; it grants or
  // accepts nothing. data.desktop-token-user still performs the required query.
  alignas(TOKEN_USER) BYTE diagnostic_user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  DWORD diagnostic_bytes = 0;
  const PSID desktop_user = GetTokenInformation(desktop, TokenUser, diagnostic_user, sizeof(diagnostic_user),
      &diagnostic_bytes) ? reinterpret_cast<TOKEN_USER*>(diagnostic_user)->User.Sid : nullptr;
  startup_stage_ = "data.program-data-location";
  PWSTR raw = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DONT_VERIFY, nullptr, &raw))) return ERROR_PATH_NOT_FOUND;
  std::wstring parent(raw);
  CoTaskMemFree(raw);
  if (!LocalPath(parent) || GetDriveTypeW(parent.substr(0, 3).c_str()) != DRIVE_FIXED) return ERROR_ACCESS_DENIED;
  parent += L"\\Gesher Protected Android";
  startup_stage_ = "data.protected-parent.validate";
  DWORD status = ValidatePrivateDirectory(parent, identity_->sid(), true, desktop_user);
  if (status != ERROR_SUCCESS) return status;
  startup_stage_ = "data.protected-parent.grant";
  status = container::Grant(parent, identity_->sid(), FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, false);
  if (status != ERROR_SUCCESS) return status;
  alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  DWORD bytes = 0;
  startup_stage_ = "data.desktop-token-user";
  if (!GetTokenInformation(desktop, TokenUser, user, sizeof(user), &bytes)) return GetLastError();
  desktop_sid_ = SidText(reinterpret_cast<TOKEN_USER*>(user)->User.Sid);
  if (desktop_sid_.empty()) return ERROR_INVALID_SID;
  startup_stage_ = "data.installation-state-root";
  owner_state_ = directory_ + L"\\installation-state";
  status = ValidatePrivateDirectory(owner_state_, nullptr, false, desktop_user);
  if (status != ERROR_SUCCESS) return status;
  startup_stage_ = "data.installation-state-owner";
  owner_state_ += L"\\" + desktop_sid_;
  status = ValidatePrivateDirectory(owner_state_, nullptr, false, desktop_user);
  if (status != ERROR_SUCCESS) return status;
  root_ = parent + L"\\" + desktop_sid_;
  if (options_.persistent_device) {
    startup_stage_ = "data.desktop-owner-root.validate";
    status = ValidatePrivateDirectory(root_, identity_->sid(), true, desktop_user);
    if (status != ERROR_SUCCESS) return status;
    // The private runtime user opens its data component by component from
    // the drive root (an isolation transition impersonates it). This desktop
    // user's directory only contains the profile roots: traverse, no listing.
    startup_stage_ = "data.desktop-owner-root.grant";
    status = container::Grant(root_, identity_->sid(), FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, false);
    if (status != ERROR_SUCCESS) return status;
    startup_stage_ = "data.desktop-profile-hash";
    std::wstring profile_hash; status = HashText(options_.desktop_profile, &profile_hash);
    if (status != ERROR_SUCCESS) return status;
    root_ += L"\\desktop-" + profile_hash;
    owner_state_ += L"\\desktop-" + profile_hash;
    startup_stage_ = "data.installation-state-profile";
    status = ValidatePrivateDirectory(owner_state_, nullptr, false, desktop_user);
    if (status != ERROR_SUCCESS) return status;
    // Legacy SAF IDs beginning with '/' were relative to the desktop
    // executable's drive. Bind that actual launch drive once, before import;
    // moving the installed runtime later must never reinterpret saved URIs.
    startup_stage_ = "data.documents-drive.open";
    const auto path = owner_state_ + L"\\documents-drive";
    Handle record(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (record.get() == INVALID_HANDLE_VALUE) {
      const DWORD error = GetLastError();
      if (error != ERROR_FILE_NOT_FOUND) return error;
      startup_stage_ = "data.documents-drive.source-profile";
      std::wstring source = options_.desktop_profile;
      if (source.empty()) {
        PWSTR local = nullptr;
        const HRESULT found = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, desktop, &local);
        if (FAILED(found)) return HRESULT_CODE(found);
        source = local; CoTaskMemFree(local); source += L"\\Gesher";
      }
      startup_stage_ = "data.documents-drive.scan-grants";
      bool legacy_grants = false;
      for (const auto* suffix : {L"\\system\\urigrants.xml", L"\\system\\urigrants.xml.bak"}) {
        status = LegacyDocumentsNeedDrive(source + L"\\data" + suffix, desktop, &legacy_grants);
        if (status == ERROR_SUCCESS) status = LegacyDocumentsNeedDrive(root_ + L"\\data" + suffix, nullptr, &legacy_grants);
        if (status != ERROR_SUCCESS) return status;
      }
      startup_stage_ = "data.documents-drive.original-drive-required";
      if (legacy_grants && !options_.legacy_documents_drive) return ERROR_INVALID_DRIVE;
      startup_stage_ = "data.documents-drive.consent";
      if (legacy_grants && !options_.elevated_migration_consent) return ERROR_ELEVATION_REQUIRED;
      startup_stage_ = "data.documents-drive.validate-choice";
      if (!legacy_grants && options_.legacy_documents_drive) return ERROR_INVALID_PARAMETER;
      const wchar_t source_drive = legacy_grants ? options_.legacy_documents_drive : options_.desktop_launcher_drive;
      startup_stage_ = "data.documents-drive.launcher-drive";
      if (source_drive < L'A' || source_drive > L'Z') return ERROR_INVALID_DRIVE;
      startup_stage_ = "data.documents-drive.write";
      const auto pending = path + L"." + std::to_wstring(GetTickCount64()) + L".pending";
      struct RemovePending { std::wstring path; ~RemovePending() { DeleteFileW(path.c_str()); } } remove_pending{pending};
      Handle created(CreateFileW(pending.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
          FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
      if (created.get() == INVALID_HANDLE_VALUE) return GetLastError();
      const char value[] = {static_cast<char>(source_drive), '\n'};
      DWORD written = 0;
      if (!WriteFile(created.get(), value, sizeof(value), &written, nullptr) || written != sizeof(value) ||
          !FlushFileBuffers(created.get())) return ERROR_WRITE_FAULT;
      created.reset();
      if (!MoveFileExW(pending.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) return GetLastError();
      documents_drive_ = source_drive;
    } else {
      startup_stage_ = "data.documents-drive.read";
      if (options_.legacy_documents_drive) return ERROR_ALREADY_INITIALIZED;
      BY_HANDLE_FILE_INFORMATION info{}; char value[2]{}; DWORD read = 0;
      if (!GetFileInformationByHandle(record.get(), &info) ||
          (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
          info.nNumberOfLinks != 1 || info.nFileSizeHigh || info.nFileSizeLow != 2 ||
          !ReadFile(record.get(), value, sizeof(value), &read, nullptr) || read != 2 ||
          value[0] < 'A' || value[0] > 'Z' || value[1] != '\n') return ERROR_INVALID_DATA;
      documents_drive_ = value[0];
    }
  }
  startup_stage_ = "data.desktop-private-root.validate";
  status = ValidatePrivateDirectory(root_, identity_->sid(), true, desktop_user);
  if (status != ERROR_SUCCESS) return status;
  startup_stage_ = "data.desktop-private-root.grant";
  status = container::Grant(root_, identity_->sid(), FILE_ALL_ACCESS, true);
  if (status != ERROR_SUCCESS) return status;
  data_ = root_ + L"\\data";
  stage_ = root_ + L"\\stage";
  std::wstring profile_name;
  startup_stage_ = "data.server-profile-name";
  status = ProtectedProfileName(desktop_sid_, {}, {}, &profile_name);
  if (status != ERROR_SUCCESS) return status;
  status = ScopeProfile(&profile_name);
  if (status != ERROR_SUCCESS) return status;
  startup_stage_ = "data.server-appcontainer-profile";
  status = CreateProfile(profile_name, &service_profile_);
  if (status != ERROR_SUCCESS) return status;
  if (options_.persistent_device) {
    startup_stage_ = "data.private-migration";
    PortableProfileSpec spec;
    spec.desktop_profile = options_.desktop_profile; spec.private_data = data_; spec.journal_directory = owner_state_;
    spec.desktop_token = desktop_token_.get(); spec.private_token = identity_->token(); spec.system_server_sid = service_profile_->sid.value;
    spec.elevated_setup_consent = options_.elevated_migration_consent;
    spec.unlock = options_.portable_unlock;
    spec.initial_migration = [this, desktop] { return MigrateDesktopData(desktop); };
    spec.cancelled = [this] { return WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT; };
    spec.phase = [this](const char* phase) { startup_stage_ = phase; };
    PortableUnlockPrompt prompt = PortableUnlockPrompt::kNone;
    status = PortableProfile::Open(spec, &portable_, &prompt); portable_prompt_.store(prompt);
    if (status == ERROR_SUCCESS && !portable_) status = MigrateDesktopData(desktop);
    if (status != ERROR_SUCCESS) return status;
  }
  for (const auto& path : {data_, stage_, root_ + L"\\logs", root_ + L"\\tmp",
                          data_ + L"\\media", data_ + L"\\media\\0",
                          data_ + L"\\data", data_ + L"\\user_de", data_ + L"\\user_de\\0"}) {
    startup_stage_ = "data.protected-directories.adopt";
    status = AdoptRuntimeDirectory(path, identity_->sid());
    if (status != ERROR_SUCCESS) return status;
    startup_stage_ = "data.protected-directories.validate";
    status = ValidatePrivateDirectory(path, identity_->sid(), true, desktop_user);
    if (status != ERROR_SUCCESS) return status;
    startup_stage_ = "data.protected-directories.grant";
    status = container::Grant(path, identity_->sid(), FILE_ALL_ACCESS, true);
    if (status != ERROR_SUCCESS) return status;
  }
  startup_stage_ = "data.server-acls";
  for (const auto& path : {root_, data_, stage_, root_ + L"\\logs", root_ + L"\\tmp",
                          data_ + L"\\media", data_ + L"\\media\\0",
                          data_ + L"\\data", data_ + L"\\user_de", data_ + L"\\user_de\\0"}) {
    // Each trusted root intentionally protects its DACL from inheritance.
    // Give the server its explicit lowbox grant on every such boundary.
    status = container::Grant(path, service_profile_->sid.value, FILE_ALL_ACCESS, true);
    if (status != ERROR_SUCCESS) return status;
  }
  status = container::Grant(parent, service_profile_->sid.value,
      FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, false);
  if (status != ERROR_SUCCESS) return status;
  // A lowbox can open a runtime file while DOS-volume name translation fails.
  // Supply the same real NT media-root identity as the developer launcher so
  // the post-open storage policy can distinguish that file from shared media.
  // Keep the root pinned, and never grant applications direct media access.
  startup_stage_ = "data.media-kernel-path";
  media_root_pin_.reset(CreateFileW((data_ + L"\\media\\0").c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (media_root_pin_.get() == INVALID_HANDLE_VALUE) return GetLastError();
  BY_HANDLE_FILE_INFORMATION media_info{};
  if (!GetFileInformationByHandle(media_root_pin_.get(), &media_info)) return GetLastError();
  if (!(media_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      (media_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_ACCESS_DENIED;
  wchar_t media_name[32768]{};
  const DWORD media_units = GetFinalPathNameByHandleW(media_root_pin_.get(), media_name,
      static_cast<DWORD>(std::size(media_name)), FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
  if (!media_units || media_units >= std::size(media_name)) return ERROR_PATH_NOT_FOUND;
  media_nt_root_.assign(media_name, media_units);
  if (!media_nt_root_.starts_with(L"\\Device\\")) return ERROR_INVALID_NAME;
  container::GrantFailure acl_failure;
  startup_stage_ = "data.runtime-private-read-execute-acls";
  status = container::Grant(runtime_, identity_->sid(), FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, true, &acl_failure);
  if (status == ERROR_SUCCESS) {
    startup_stage_ = "data.runtime-capability-read-execute-acls";
    status = container::Grant(runtime_, runtime_capability_.value,
                              FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, true, &acl_failure);
  }
  if (status != ERROR_SUCCESS) {
    runtime_acl_phase_ = acl_failure.phase ? acl_failure.phase : "unavailable";
    // Grant itself never logs paths. Export only a bounded name within the
    // validated immutable runtime, never names from the private Android tree.
    try {
      std::wstring relative;
      if (acl_failure.path == runtime_) relative = L".";
      else if (acl_failure.path.starts_with(runtime_ + L"\\")) relative = acl_failure.path.substr(runtime_.size() + 1);
      if (relative.empty()) {
        runtime_acl_detail_ = acl_failure.path.empty() ? " runtime_acl_path=unavailable" : " runtime_acl_path=outside-runtime";
      } else {
        // Keep the phase even when the complete relative name cannot be
        // printed. The prefix is bounded; length and hash identify that name.
        std::string prefix;
        for (wchar_t value : std::wstring_view(relative).substr(0, 160)) {
          prefix += value >= 32 && value < 127 && value != L'"' ? static_cast<char>(value) : '?';
        }
        runtime_acl_detail_ = " runtime_acl_relative=\"" + prefix + "\" runtime_acl_relative_chars=" + std::to_string(relative.size());
        std::wstring hash;
        if (HashText(relative, &hash) == ERROR_SUCCESS) runtime_acl_detail_ += " runtime_acl_relative_sha256=" + std::string(hash.begin(), hash.end());
      }
    } catch (...) {}  // Optional diagnostics must not replace the original status.
    return status;
  }
  if (options_.persistent_device) {
    startup_stage_ = "data.desktop-resources-create";
    status = DesktopResources::Create(desktop, options_.desktop_profile, data_, runtime_, identity_->sid(), runtime_capability_.value,
                                      &desktop_resources_, &startup_stage_);
    if (status != ERROR_SUCCESS) return status;
  }
  startup_stage_ = "data.private-system-view";
  status = PreparePrivateSystemView(runtime_, root_, identity_->sid(), service_profile_->sid.value,
      runtime_capability_.value, &system_view_, &system_view_pins_, &startup_stage_);
  if (status != ERROR_SUCCESS) return status;

  // The desktop helper can only grant the distinct runtime principal access to
  // windows. Its complete arguments are chosen here, and its process remains
  // owned by SYSTEM, with legacy extension-point injection disabled.
  startup_stage_ = "data.desktop-helper-attributes";
  const std::wstring sid = SidText(identity_->sid()), capability = SidText(runtime_capability_.value);
  std::wstring command = Quote(executable) + L" prepare-desktop " + Quote(sid) + L" " + Quote(capability);
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:SYG:SYD:P(A;;GA;;;SY)",
      SDDL_REVISION_1, &descriptor, nullptr)) return GetLastError();
  const LocalMemory own_descriptor(descriptor);
  SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::vector<BYTE> storage(size);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
  if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size)) return GetLastError();
  struct DeleteAttributes { LPPROC_THREAD_ATTRIBUTE_LIST value; ~DeleteAttributes() { DeleteProcThreadAttributeList(value); } } release{attributes};
  DWORD64 mitigation = PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON;
  if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
      &mitigation, sizeof(mitigation), nullptr, nullptr)) return GetLastError();
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  wchar_t desktop_name[] = L"winsta0\\default";
  startup.StartupInfo.lpDesktop = desktop_name;
  startup.lpAttributeList = attributes;
  PROCESS_INFORMATION process{};
  startup_stage_ = "data.desktop-helper-create";
  if (!CreateProcessAsUserW(desktop, executable.c_str(), command.data(), &security, &security,
      FALSE, EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, directory_.c_str(),
      &startup.StartupInfo, &process)) return GetLastError();
  const Handle helper(process.hProcess), thread(process.hThread);
  startup_stage_ = "data.desktop-helper-completion";
  const DWORD waited = WaitForSingleObject(helper.get(), 15000);
  if (waited != WAIT_OBJECT_0) { TerminateProcess(helper.get(), ERROR_TIMEOUT); return ERROR_TIMEOUT; }
  DWORD exit_code = 0;
  if (!GetExitCodeProcess(helper.get(), &exit_code)) return GetLastError();
  if (exit_code != ERROR_SUCCESS) return exit_code;

  if (options_.persistent_device) return ERROR_SUCCESS;

  // Open the user-selected source under that user's real token. The authority
  // cannot be used to copy an APK from a file that desktop user cannot read.
  startup_stage_ = "data.apk-source-open-as-desktop";
  if (!ImpersonateLoggedOnUser(desktop)) return GetLastError();
  HANDLE source = CreateFileW(options_.source_apk.c_str(), GENERIC_READ, FILE_SHARE_READ,
      nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  const DWORD open_error = source == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  if (!RevertToSelf()) std::abort();
  const Handle source_owner(source);
  if (open_error != ERROR_SUCCESS) return open_error;
  BY_HANDLE_FILE_INFORMATION source_info{};
  if (!GetFileInformationByHandle(source, &source_info)) return GetLastError();
  if (source_info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_ACCESS_DENIED;
  std::wstring source_digest;
  startup_stage_ = "data.apk-source-digest";
  status = Hash(source, &source_digest);
  if (status != ERROR_SUCCESS || source_digest != options_.apk_sha256) return status ? status : ERROR_FILE_INVALID;
  const std::wstring staged_directory = stage_ + L"\\" + source_digest;
  startup_stage_ = "data.apk-staging-directory";
  status = PrivateDirectory(staged_directory, identity_->sid());
  if (status == ERROR_SUCCESS) status = container::Grant(staged_directory, identity_->sid(), FILE_ALL_ACCESS, true);
  if (status == ERROR_SUCCESS) status = container::Grant(staged_directory, service_profile_->sid.value, FILE_ALL_ACCESS, true);
  if (status != ERROR_SUCCESS) return status;
  staged_path_ = staged_directory + L"\\base.apk";
  startup_stage_ = "data.apk-staging-file";
  HANDLE output = CreateFileW(staged_path_.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
      nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (output == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_EXISTS) {
    output = CreateFileW(staged_path_.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  } else if (output != INVALID_HANDLE_VALUE) {
    Handle writer(output);
    std::array<BYTE, 65536> buffer{};
    for (;;) {
      DWORD count = 0, wrote = 0;
      if (!ReadFile(source, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)) return GetLastError();
      if (!count) break;
      if (!WriteFile(output, buffer.data(), count, &wrote, nullptr)) return GetLastError();
      if (wrote != count) return ERROR_WRITE_FAULT;
    }
    if (!FlushFileBuffers(output)) return GetLastError();
    writer.reset();
    output = CreateFileW(staged_path_.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  }
  staged_apk_.reset(output);
  if (output == INVALID_HANDLE_VALUE) return GetLastError();
  BY_HANDLE_FILE_INFORMATION staged_info{};
  if (!GetFileInformationByHandle(output, &staged_info)) return GetLastError();
  if ((staged_info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
      staged_info.nNumberOfLinks != 1) return ERROR_ACCESS_DENIED;
  std::wstring staged_digest;
  startup_stage_ = "data.apk-staged-digest";
  status = Hash(output, &staged_digest);
  if (status != ERROR_SUCCESS) return status;
  if (staged_digest != source_digest) return ERROR_FILE_INVALID;
  // ART loads this copied source for the initial Activity as well as the
  // installed APK. Seal the actual pinned file before either process starts;
  // a sharing lock alone does not make access(W_OK) report read-only.
  startup_stage_ = "data.apk-staged-read-only";
  FILE_BASIC_INFO basic{};
  if (!GetFileInformationByHandleEx(output, FileBasicInfo, &basic, sizeof(basic))) return GetLastError();
  if (!(basic.FileAttributes & FILE_ATTRIBUTE_READONLY)) {
    basic.FileAttributes = (basic.FileAttributes & ~FILE_ATTRIBUTE_NORMAL) | FILE_ATTRIBUTE_READONLY;
    if (!SetFileInformationByHandle(output, FileBasicInfo, &basic, sizeof(basic))) return GetLastError();
  }
  if (!GetFileInformationByHandleEx(output, FileBasicInfo, &basic, sizeof(basic))) return GetLastError();
  return (basic.FileAttributes & FILE_ATTRIBUTE_READONLY) ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
}

DWORD Session::MakeLogs(Entry& entry) {
  std::erase_if(log_mutexes_, [](const auto& item) { return item.second.expired(); });
  const std::wstring key = entry.system_server ? L"system" : L"app:" + entry.package + L":" + entry.installation;
  auto& shared = log_mutexes_[key];
  entry.log_mutex = shared.lock();
  if (!entry.log_mutex) {
    HANDLE mutex = CreateMutexW(nullptr, FALSE, nullptr);
    if (!mutex) return GetLastError();
    entry.log_mutex = std::shared_ptr<void>(mutex, Close{});
    shared = entry.log_mutex;
  }
  entry.standard[0].reset(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, 0, nullptr));
  if (entry.standard[0].get() == INVALID_HANDLE_VALUE) return GetLastError();
  const std::wstring name = entry.system_server ? L"system_server" : entry.package + L"." + entry.installation;
  const std::wstring path = root_ + L"\\logs\\" + name + L".log";
  entry.standard[1].reset(CreateFileW(path.c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (entry.standard[1].get() == INVALID_HANDLE_VALUE) return GetLastError();
  HANDLE duplicate = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), entry.standard[1].get(), GetCurrentProcess(), &duplicate,
      0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  entry.standard[2].reset(duplicate);
  const std::wstring logcat_path = path + L"cat";
  const Handle logcat(CreateFileW(logcat_path.c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (logcat.get() == INVALID_HANDLE_VALUE) return GetLastError();
  const DWORD granted = container::Grant(logcat_path, entry.profile->sid.value,
      FILE_GENERIC_READ | FILE_GENERIC_WRITE, false);
  if (granted != ERROR_SUCCESS) return granted;
  return ERROR_SUCCESS;
}

DWORD Session::StartEntry(std::unique_ptr<Entry> entry, const std::wstring& binary,
    std::wstring arguments, std::vector<std::wstring> additions, Entry** created, const char** launch_stage) {
  // Admission and reaping share mutex_. Bound live Windows objects independently
  // of how often an app starts short shell commands.
  if (processes_.size() >= 128) return ERROR_NOT_ENOUGH_QUOTA;
  std::wstring locator;
  DWORD status = BinderListenerFactory::CreateLocator(&locator);
  if (status != ERROR_SUCCESS) return status;
  arguments = L"--gesher-protected-services " + binder_data_ + L" " + std::to_wstring(GetCurrentProcessId()) + L" " +
      std::to_wstring(options_.desktop_session) + L" " + desktop_sid_ + L" --gesher-protected-runtime " + locator + L" " +
      std::to_wstring(GetCurrentProcessId()) + L" " + std::to_wstring(options_.desktop_session) + L" " + arguments;
  const std::wstring temporary = Temporary(*entry);
  if (!CreateDirectoryW(temporary.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return GetLastError();
  status = container::Grant(temporary, entry->profile->sid.value, FILE_ALL_ACCESS, true);
  if (status != ERROR_SUCCESS) return status;
  if (entry->unisolated) {
    PSID user = nullptr;
    if (!ConvertStringSidToSidW(desktop_sid_.c_str(), &user)) return GetLastError();
    LocalMemory own_user(user);
    status = container::Grant(temporary, user, FILE_ALL_ACCESS, true);
    if (status != ERROR_SUCCESS) return status;
    const auto path = root_ + L"\\logs\\" + entry->package + L"." + entry->installation + L".logcat";
    Handle log(CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (log.get() == INVALID_HANDLE_VALUE) return GetLastError();
    status = container::Grant(path, user, FILE_GENERIC_READ | FILE_GENERIC_WRITE, false);
    if (status != ERROR_SUCCESS) return status;
  }
  additions.push_back(L"GESHER_LOG_FILE=" + root_ + L"\\logs\\" +
      (entry->system_server ? L"system_server" : entry->package + L"." + entry->installation) + L".logcat");
  // Freeze scoped-storage identity before any guest constructors run. The
  // sealed process record also supplies this for every shell descendant;
  // neither spawn RPC permits clients to override it through environment data.
  if (!entry->system_server && !entry->operator_process) additions.push_back(L"GESHER_APP_PACKAGE=" + entry->package);
  std::wstring environment;
  if (entry->unisolated) status = DesktopEnvironment(entry->uid, additions, temporary, &environment);
  else environment = Environment(entry->uid, additions, temporary);
  if (status != ERROR_SUCCESS) return status;
  container::Sid internet, network;
  std::vector<container::Sid> hardware;
  std::vector<SID_AND_ATTRIBUTES> caps{{runtime_capability_.value, SE_GROUP_ENABLED}};
  if (entry->system_server) {
    status = container::CapabilitySid(L"internetClient", &internet);
    if (status == ERROR_SUCCESS) status = container::CapabilitySid(L"privateNetworkClientServer", &network);
    if (status != ERROR_SUCCESS) return status;
    caps.push_back({internet.value, SE_GROUP_ENABLED});
    caps.push_back({network.value, SE_GROUP_ENABLED});
  }
  if (!entry->system_server && !entry->operator_process) {
    hardware.reserve(7);
    for (const auto& grant : {std::pair{L"GESHER_INET=1", L"gesherInternet"},
         std::pair{L"GESHER_LAN=1", L"gesherLan"}, std::pair{L"GESHER_HOST_LOOPBACK=1", L"gesherHostLoopback"}}) {
      if (std::find(entry->app_environment.begin(), entry->app_environment.end(), grant.first) == entry->app_environment.end()) continue;
      hardware.emplace_back();
      status = container::CapabilitySid(grant.second, &hardware.back());
      if (status != ERROR_SUCCESS) return status;
      caps.push_back({hardware.back().value, SE_GROUP_ENABLED});
    }
  }
  if (entry->system_server) {
    hardware.reserve(4);
    for (const auto* capability : {L"webcam", L"microphone", L"bluetooth", L"location"}) {
      hardware.emplace_back();
      status = container::CapabilitySid(capability, &hardware.back());
      if (status != ERROR_SUCCESS) return status;
      caps.push_back({hardware.back().value, SE_GROUP_ENABLED});
    }
  }
  const std::wstring& working = entry->working_directory.empty() ? runtime_ : entry->working_directory;
  HANDLE job = nullptr;
  status = InstallationJob(*entry, &job);
  if (status != ERROR_SUCCESS) return status;
  if (!entry->system_server && !entry->operator_process && !entry->unisolated) {
    const auto granted = [&](const wchar_t* value) {
      return std::find(entry->app_environment.begin(), entry->app_environment.end(), value) != entry->app_environment.end();
    };
    const network_policy::Grants grants{granted(L"GESHER_INET=1"), granted(L"GESHER_LAN=1"),
                                       granted(L"GESHER_HOST_LOOPBACK=1")};
    if (launch_stage) *launch_stage = "launch.native-network-policy";
    status = NativeNetworkPolicy::Create(entry->profile->sid.value, identity_->sid(), runtime_ + L"\\binderd.exe", grants, job, &entry->native_network);
    if (status != ERROR_SUCCESS) return status;
    if (grants.internet) {
      status = container::CapabilitySid(L"internetClient", &internet);
      if (status != ERROR_SUCCESS) return status;
      caps.push_back({internet.value, SE_GROUP_ENABLED});
      if (grants.private_network) {
        status = container::CapabilitySid(L"privateNetworkClientServer", &network);
        if (status != ERROR_SUCCESS) return status;
        caps.push_back({network.value, SE_GROUP_ENABLED});
      }
    }
  }
  // caps may have grown after its initial construction. Publish only the
  // final array, after the native endpoint policy transaction has succeeded.
  const SECURITY_CAPABILITIES final_capabilities{entry->profile->sid.value, caps.data(), static_cast<DWORD>(caps.size()), 0};
  AuthorityLaunchSpec spec{binary.c_str(), working.c_str(), arguments, environment,
      final_capabilities, identity_->sid(), identity_->session(), &cleanup_.profile_error, job,
      identity_->session_objects(), identity_->app_container_objects(), entry->profile->package_objects.get()};
  LocalMemory desktop_sid;
  if (entry->unisolated) {
    PSID user = nullptr;
    if (!ConvertStringSidToSidW(desktop_sid_.c_str(), &user)) return GetLastError();
    desktop_sid.reset(user);
    spec.capabilities = {}; spec.desktop_user = user;
    spec.token_query_reader = identity_->sid();
    spec.session_objects = spec.app_container_objects = spec.expected_package_objects = nullptr;
    // Initialize hands these same handles over once the guest authenticates.
    // Inherit them at creation too, so a bootstrap failure before that point
    // still reaches the app's own log instead of disappearing.
    if (entry->standard[0] && entry->standard[1] && entry->standard[2])
      for (size_t i = 0; i < spec.standard_handles.size(); ++i) spec.standard_handles[i] = entry->standard[i].get();
    status = AuthorityLaunch::CreateDesktop(desktop_token_.get(), spec, &entry->launch, launch_stage, true);
  } else status = AuthorityLaunch::Create(identity_->token(), spec, &entry->launch, launch_stage);
  if (status == ERROR_SUCCESS && !entry->unisolated) {
    if (launch_stage) *launch_stage = "launch.pin-profile-package-namespace";
    status = entry->profile->PinPackageObjects(*entry->launch);
  }
  if (status != ERROR_SUCCESS) return status;
  if (launch_stage) *launch_stage = "launch.read-process-creation-time";
  entry->start_time = CreationTime(entry->launch->process());
  if (!entry->start_time) return ERROR_INVALID_DATA;
  if (launch_stage) *launch_stage = "launch.create-signal-channel";
  status = ProtectedSignalChannel::Create(entry->launch->process(), &entry->signals);
  if (status != ERROR_SUCCESS) return status;
  if (launch_stage) *launch_stage = "launch.prepare-authority-peer";
  LocalMemory descriptor;
  status = PipeSecurity(entry->launch->process(), &descriptor);
  if (status != ERROR_SUCCESS) return status;
  SECURITY_ATTRIBUTES security{sizeof(security), descriptor.get(), FALSE};
  status = AuthorityPeer::Create(entry->launch->process(), locator.c_str(), &security, &entry->peer,
      entry->unisolated ? AuthorityPeer::Kind::kTrustedLaunch : AuthorityPeer::Kind::kAppContainer);
  if (status != ERROR_SUCCESS) return status;
  if (launch_stage) *launch_stage = "launch.allow-binder-listener";
  status = entry->unisolated ? factory_->AllowDesktopUser(desktop_sid.get()) : factory_->AllowAppContainer(entry->profile->sid.value);
  if (status != ERROR_SUCCESS) return status;
  if (launch_stage) *launch_stage = "launch.register-binder-peer";
  status = registration_->Register(entry->registration, entry->uid,
      entry->system_server ? binder::PeerRole::kSystemServer :
          entry->operator_process ? binder::PeerRole::kOperator : binder::PeerRole::kClient, *entry->launch,
      entry->uid >= 10000 ? std::wstring_view(entry->installation) : std::wstring_view{},
      entry->uid >= 10000 ? std::wstring_view(entry->package) : std::wstring_view{});
  if (status != ERROR_SUCCESS) return status;
  Entry* pointer = entry.get();
  processes_.emplace(entry->registration, std::move(entry));
  pointer->worker = std::thread([this, pointer] { Serve(*pointer); });
  if (launch_stage) *launch_stage = "launch.resume-guest-thread";
  status = pointer->launch->Resume();
  if (status != ERROR_SUCCESS) { registration_->Revoke(pointer->registration); return status; }
  *created = pointer;
  return ERROR_SUCCESS;
}

Entry* Session::Find(uint32_t pid, uint64_t start_time) {
  for (auto& [id, entry] : processes_) {
    if (entry->launch->pid() == pid && entry->start_time == start_time) return entry.get();
  }
  return nullptr;
}
Entry* Session::Root(Entry& entry) {
  const auto found = processes_.find(entry.root_app);
  return found == processes_.end() ? (!entry.app_environment.empty() ? &entry : nullptr) : found->second.get();
}

DWORD Session::PinApk(const std::wstring& path, const std::wstring& digest, Handle* file) {
  if (!LocalPath(path) || !HexDigest(digest)) return ERROR_INVALID_PARAMETER;
  // PackageManager's verified code lives in its protected install tree. App
  // data and temporary files are never eligible, even with a matching digest:
  // they can change between Android signature verification and this request.
  const std::wstring prefix = data_ + L"\\app\\";
  if (!Same(path, staged_path_) && (path.size() <= prefix.size() ||
      !Same(std::wstring_view(path).substr(0, prefix.size()), prefix))) {
    return ERROR_ACCESS_DENIED;
  }
  file->reset(CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (file->get() == INVALID_HANDLE_VALUE) return GetLastError();
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(file->get(), &info)) return GetLastError();
  if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT) || info.nNumberOfLinks != 1) {
    return ERROR_ACCESS_DENIED;
  }
  std::wstring final(32768, L'\0');
  const DWORD count = GetFinalPathNameByHandleW(file->get(), final.data(), static_cast<DWORD>(final.size()), FILE_NAME_NORMALIZED);
  if (!count || count >= final.size()) return ERROR_INVALID_DATA;
  final.resize(count);
  if (!Same(final, L"\\\\?\\" + path)) return ERROR_ACCESS_DENIED;
  std::wstring actual;
  const DWORD status = Hash(file->get(), &actual);
  return status == ERROR_SUCCESS && actual != digest ? ERROR_FILE_INVALID : status;
}

DWORD Session::PinArchives(const wire::SpawnIdentity& identity, std::vector<Handle>* pins) {
  if (!pins || identity.archives.empty() || identity.archives.size() > 128) return ERROR_INVALID_PARAMETER;
  const std::wstring base = Wide(identity.apk);
  const size_t slash = base.find_last_of(L'\\');
  if (slash == base.npos || !Same(base.substr(slash + 1), L"base.apk")) return ERROR_INVALID_NAME;
  const std::wstring parent = base.substr(0, slash);
  std::set<std::wstring> names;
  bool found_base = false;
  for (const auto& archive : identity.archives) {
    const std::wstring file = Wide(archive.file), digest = Wide(archive.digest);
    if (file.size() < 5 || file.size() > 255 || file.find_first_of(L"\\/:\"\0") != file.npos ||
        file == L"." || file == L".." || file.ends_with(L" ") || file.ends_with(L".")) return ERROR_INVALID_NAME;
    std::wstring lower = file;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) { return wchar_t(towlower(c)); });
    if (!lower.ends_with(L".apk") || !names.insert(lower).second) return ERROR_INVALID_DATA;
    if (lower == L"base.apk") {
      if (found_base || !Same(digest, Wide(identity.digest))) return ERROR_INVALID_DATA;
      found_base = true;
    }
    Handle pin;
    const DWORD status = PinApk(parent + L"\\" + file, digest, &pin);
    if (status != ERROR_SUCCESS) return status;
    pins->push_back(std::move(pin));
  }
  if (!found_base) return ERROR_INVALID_DATA;
  Handle directory(CreateFileW(parent.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (directory.get() == INVALID_HANDLE_VALUE) return GetLastError();
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(directory.get(), &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_ACCESS_DENIED;
  alignas(FILE_ID_BOTH_DIR_INFO) std::array<BYTE, 16384> buffer{};
  bool restart = true; size_t scanned = 0;
  std::set<std::wstring> actual;
  for (;;) {
    if (!GetFileInformationByHandleEx(directory.get(), restart ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
        buffer.data(), static_cast<DWORD>(buffer.size()))) {
      if (GetLastError() == ERROR_NO_MORE_FILES) break;
      return GetLastError();
    }
    restart = false; size_t offset = 0;
    for (;;) {
      if (offset > buffer.size() - offsetof(FILE_ID_BOTH_DIR_INFO, FileName)) return ERROR_INVALID_DATA;
      auto* leaf = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(buffer.data() + offset);
      if (++scanned > 4096 || leaf->FileNameLength % sizeof(wchar_t) ||
          leaf->FileNameLength > buffer.size() - offset - offsetof(FILE_ID_BOTH_DIR_INFO, FileName)) return ERROR_INVALID_DATA;
      std::wstring name(leaf->FileName, leaf->FileNameLength / sizeof(wchar_t));
      std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return wchar_t(towlower(c)); });
      if (name.ends_with(L".apk")) {
        if (leaf->FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_ACCESS_DENIED;
        actual.insert(std::move(name));
      }
      if (!leaf->NextEntryOffset) break;
      if (leaf->NextEntryOffset < offsetof(FILE_ID_BOTH_DIR_INFO, FileName) ||
          leaf->NextEntryOffset > buffer.size() - offset) return ERROR_INVALID_DATA;
      offset += leaf->NextEntryOffset;
    }
  }
  if (actual != names) return ERROR_FILE_INVALID;
  pins->push_back(std::move(directory));
  return ERROR_SUCCESS;
}

DWORD Session::StopInstallation(const std::wstring& package, const std::wstring& installation) {
  const auto key = std::make_pair(package, installation);
  auto found = installation_jobs_.find(key);
  DWORD result = found == installation_jobs_.end() ? ERROR_SUCCESS : StopOwnedJob(found->second.get());
  for (auto it = compilers_.begin(); it != compilers_.end();) {
    if (it->second.package != package) { ++it; continue; }
    const DWORD status = it->second.worker->Stop();
    // As in the explicit compiler stop path, release the drained job's
    // installation directory and APK pins before the server moves its code.
    if (status == ERROR_SUCCESS) it = compilers_.erase(it);
    else { result = status; ++it; }
  }
  for (auto& [id, child] : processes_) {
    if (child->package != package || child->installation != installation) continue;
    DWORD status = TerminateTree(*child, ERROR_OPERATION_ABORTED);
    if (status != ERROR_SUCCESS) result = status;
    if (WaitForSingleObject(child->launch->process(), 0) == WAIT_OBJECT_0) {
      child->archive_pins.clear(); child->apk_pin.reset();
    }
  }
  if (result == ERROR_SUCCESS && found != installation_jobs_.end()) installation_jobs_.erase(found);
  return result;
}
DWORD Session::ChangeInstallation(Entry& entry, const wire::Request& request,
    const std::vector<std::byte>& payload) {
  const auto failure = [this](DWORD status, const char* phase) {
    RecordStartup(directory_, phase, status, {}, "none", {}, {}, nullptr, LifecycleLog::kInstallation);
    return status;
  };
  if (!entry.system_server || !entry.initialized || request.pid || request.start_time || request.uid ||
      request.target_sdk || request.flags || request.lifetime_milliseconds) return ERROR_ACCESS_DENIED;
  if (request.operation != wire::Operation::kStopInstallation && request.start_sequence) return ERROR_INVALID_DATA;
  wire::Reader reader(payload); std::u16string raw_package, raw_owner;
  if (!reader.Read(&raw_package) || !reader.Read(&raw_owner) || !reader.empty()) return ERROR_INVALID_DATA;
  const std::wstring package = Wide(raw_package), owner = Wide(raw_owner);
  if (!PackageName(package) || !ValidInstallationOwner(owner)) return ERROR_INVALID_PARAMETER;
  if (request.operation == wire::Operation::kRetireInstallation) return RetireOwner(package, owner);
  RecordStartup(directory_, "installation.begin", ERROR_SUCCESS, {}, "none", {}, {}, nullptr, LifecycleLog::kInstallation);
  Entry marker; marker.package = package; marker.installation = owner;
  Handle owner_pin; DWORD status = PinOwner(marker, &owner_pin);
  if (status != ERROR_SUCCESS) return failure(status, "installation.pin-owner");
  if (options_.persistent_device && request.operation == wire::Operation::kRevokeInstallation) {
    auto transition = Transition(package, owner, false); PrivatePackageMode mode{};
    status = QueryPrivatePackageTransition(transition, &mode);
    if (status != ERROR_SUCCESS) return status;
    if (mode == PrivatePackageMode::kPendingPrivate || mode == PrivatePackageMode::kPendingDesktop) return ERROR_BUSY;
  }
  const auto key = std::make_pair(package, owner);
  const bool already_revoked = revoked_installations_.count(key) != 0;
  if (request.operation == wire::Operation::kStopInstallation) {
    auto& barrier = stopped_through_[key]; barrier = (std::max)(barrier, request.start_sequence);
  }
  revoked_installations_.insert(key);
  const auto revocation_path = ProtectedRevocationPath(owner_state_, owner, package);
  if (request.operation == wire::Operation::kRevokeInstallation) {
    status = ProtectedRevocationMarker(revocation_path, true);
    if (status != ERROR_SUCCESS) return failure(status, "installation.write-revoke-marker");
  }
  status = registration_->RevokeInstallation(owner);
  if (status != ERROR_SUCCESS) return failure(status, "installation.revoke-binder");
  status = StopInstallation(package, owner);
  if (status != ERROR_SUCCESS) return failure(status, "installation.stop-users");
  if (request.operation == wire::Operation::kRestoreInstallation ||
      (request.operation == wire::Operation::kStopInstallation && !already_revoked)) {
    if (options_.persistent_device && request.operation == wire::Operation::kRestoreInstallation) {
      auto transition = Transition(package, owner, false);
      // A committed clear-data legitimately replaces the CE and DE roots.
      // Refresh must validate and seal those new roots before Query checks
      // published IDs. Only a genuine pending journal may defer admission.
      bool deferred = false;
      status = RefreshPrivatePackageTransition(transition, deferred);
      if (status != ERROR_SUCCESS) return failure(status, "installation.refresh-data-identities");
      if (deferred) {
        // An isolation transition that did not finish must not stop the whole
        // device from starting: the system server restores every installation
        // at boot and gives up on the first refusal. Keep this installation
        // fenced (it stays revoked, nothing can run it) and let the same request
        // that left it pending, or the next launch, finish or retry it.
        RecordStartup(directory_, "installation.restore-deferred-pending-transition", ERROR_SUCCESS, {}, "none",
            {}, {}, nullptr, LifecycleLog::kInstallation);
        return ERROR_SUCCESS;
      }
      PrivatePackageMode mode{};
      status = QueryPrivatePackageTransition(transition, &mode);
      if (status != ERROR_SUCCESS) return failure(status, "installation.query-data-mode");
      if (status == ERROR_SUCCESS) status = DesktopGrants(package, mode == PrivatePackageMode::kDesktop);
      if (status != ERROR_SUCCESS) return failure(status, "installation.restore-data-acls");
    }
    std::wstring owner_directory;
    status = PrepareOwnerDirectory(package, &owner_directory);
    if (status != ERROR_SUCCESS) return failure(status, "installation.owner-directory");
    ProtectedOwnerJournal journal;
    status = journal.Open(owner_directory);
    bool retired = false;
    if (status == ERROR_SUCCESS) status = journal.Retired(owner, &retired);
    if (status != ERROR_SUCCESS || retired) return failure(status != ERROR_SUCCESS ? status : ERROR_ACCESS_DENIED, "installation.owner-journal");
    status = registration_->RestoreInstallation(owner);
    if (status != ERROR_SUCCESS) return failure(status, "installation.restore-binder");
    revoked_installations_.erase(key);
    status = ProtectedRevocationMarker(revocation_path, false);
    if (status != ERROR_SUCCESS) return failure(status, "installation.clear-revoke-marker");
    RecordStartup(directory_, "installation.restored", ERROR_SUCCESS, {}, "none", {}, {}, nullptr, LifecycleLog::kInstallation);
  }
  return ERROR_SUCCESS;
}

PrivatePackageTransition Session::Transition(const std::wstring& package, const std::wstring& owner, bool desktop) {
  PrivatePackageTransition transition;
  transition.data_root = data_; transition.package = package; transition.owner = owner;
  transition.journal_directory = owner_state_; transition.private_token = identity_->token();
  transition.desktop_token = desktop_token_.get(); transition.system_server_sid = service_profile_->sid.value;
  transition.to_desktop = desktop;
  transition.stop_installation = [this, package, owner] {
    revoked_installations_.insert({package, owner});
    DWORD status = registration_->RevokeInstallation(owner);
    if (status == ERROR_SUCCESS) status = StopInstallation(package, owner);
    return status;
  };
  return transition;
}

DWORD Session::DesktopGrants(const std::wstring& package, bool enabled) {
  PSID desktop = nullptr;
  if (!ConvertStringSidToSidW(desktop_sid_.c_str(), &desktop)) return GetLastError();
  LocalMemory own_sid(desktop);
  for (const auto& path : {data_ + L"\\data\\" + package, data_ + L"\\user_de\\0\\" + package,
      data_ + L"\\misc\\profiles\\cur\\0\\" + package}) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
      const DWORD error = GetLastError();
      if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) continue;
      return error;
    }
    DWORD status = enabled ? container::Grant(path, desktop, FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | DELETE, true) :
        container::RevokeTree(path, desktop);
    if (status != ERROR_SUCCESS) return status;
  }
  return ERROR_SUCCESS;
}

DWORD Session::Isolation(Entry& entry, const wire::Request& request, const std::vector<std::byte>& payload) {
  const auto failure = [this](DWORD status, const char* phase) {
    RecordStartup(root_ + L"\\logs", phase, status);
    return status;
  };
  if (!options_.persistent_device || !entry.system_server || !entry.initialized || request.flags > 1 ||
      request.pid || request.start_time || request.uid || request.target_sdk || request.start_sequence || request.lifetime_milliseconds)
    return failure(ERROR_ACCESS_DENIED, "isolation.request-role");
  wire::Reader reader(payload); std::u16string raw_package, raw_owner;
  if (!reader.Read(&raw_package) || !reader.Read(&raw_owner) || !reader.empty()) return failure(ERROR_INVALID_DATA, "isolation.request-payload");
  const auto package = Wide(raw_package), owner = Wide(raw_owner);
  if (!PackageName(package) || !ValidInstallationOwner(owner)) return failure(ERROR_INVALID_PARAMETER, "isolation.request-identity");
  Entry marker; marker.package = package; marker.installation = owner;
  Handle pin; DWORD status = PinOwner(marker, &pin);
  if (status != ERROR_SUCCESS) return failure(status, "isolation.pin-owner");
  auto transition = Transition(package, owner, request.flags != 0);
  if (request.operation == wire::Operation::kPrepareIsolation) {
    const char* phase = "isolation.prepare";
    transition.diagnostic_stage = &phase;
    status = PreparePrivatePackageTransition(transition);
    if (status != ERROR_SUCCESS) RecordStartup(root_ + L"\\logs", phase, status);
    return status;
  }
  PrivatePackageMode mode{};
  status = QueryPrivatePackageTransition(transition, &mode);
  if (status != ERROR_SUCCESS) return status;
  const bool pending = mode == PrivatePackageMode::kPendingPrivate || mode == PrivatePackageMode::kPendingDesktop;
  const bool desktop = mode == PrivatePackageMode::kDesktop || mode == PrivatePackageMode::kPendingDesktop;
  if (desktop != transition.to_desktop) return ERROR_ACCESS_DENIED;
  if (pending) {
    status = DesktopGrants(package, desktop);
    if (status == ERROR_SUCCESS) status = CommitPrivatePackageTransition(transition);
    if (status != ERROR_SUCCESS) return status;
  }
  status = registration_->RestoreInstallation(owner);
  if (status == ERROR_SUCCESS) revoked_installations_.erase({package, owner});
  return status;
}

DWORD Session::RecoverRevocations() {
  WIN32_FIND_DATAW item{};
  HANDLE search = FindFirstFileW(ProtectedStateFilePath(owner_state_, L"revoked.*").c_str(), &item);
  if (search == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : GetLastError();
  struct CloseSearch { HANDLE value; ~CloseSearch() { FindClose(value); } } close{search};
  unsigned count = 0;
  do {
    if (++count > 256 || (item.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return ERROR_INVALID_DATA;
    const std::wstring leaf(item.cFileName);
    if (leaf.size() < 46 || leaf.substr(0, 8) != L"revoked." || leaf[44] != L'.') return ERROR_INVALID_DATA;
    const auto owner = leaf.substr(8, 36), package = leaf.substr(45);
    if (!ValidInstallationOwner(owner) || !PackageName(package)) return ERROR_INVALID_DATA;
    Entry marker; marker.package = package; marker.installation = owner;
    Handle pin; const DWORD present = PinOwner(marker, &pin);
    if (present == ERROR_FILE_NOT_FOUND || present == ERROR_PATH_NOT_FOUND) {
      const DWORD status = RetireOwner(package, owner);
      if (status != ERROR_SUCCESS) return status;
    } else if (present != ERROR_SUCCESS) return present;
    // Existing marker is a rolled-back/transient maintenance fence. Its owner
    // may be readmitted; revoked network endpoints from the old process tree
    // were destroyed with the previous service epoch.
  } while (FindNextFileW(search, &item));
  return GetLastError() == ERROR_NO_MORE_FILES ? ERROR_SUCCESS : GetLastError();
}

DWORD Session::RetireOwner(const std::wstring& package, const std::wstring& owner) {
  // A committed removal must have removed its durable owner marker. A
  // transient clear/backup fence cannot retire an installed identity.
  Entry marker; marker.package = package; marker.installation = owner;
  Handle owner_pin; DWORD status = PinOwner(marker, &owner_pin);
  if (status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND)
    return status == ERROR_SUCCESS ? ERROR_BUSY : status;
  revoked_installations_.insert({package, owner});
  status = registration_->RevokeInstallation(owner);
  if (status == ERROR_SUCCESS) status = StopInstallation(package, owner);
  if (status != ERROR_SUCCESS) return status;
  std::wstring directory; status = PrepareOwnerDirectory(package, &directory);
  ProtectedOwnerJournal journal;
  if (status == ERROR_SUCCESS) status = journal.Open(directory);
  std::vector<ProtectedOwnerRecord> profiles;
  if (status == ERROR_SUCCESS) status = journal.Profiles(owner, &profiles);
  if (status != ERROR_SUCCESS) return status;
  ProtectedOwnerRecord current{}; bool exists = false;
  status = journal.Current(&current, &exists);
  if (status != ERROR_SUCCESS) return status;
  if (exists && std::wstring_view(current.installation) == owner && profiles.empty()) profiles.push_back(current);
  if (!profiles.empty()) {
    bool retired = false; status = journal.Retired(owner, &retired);
    if (status == ERROR_SUCCESS && !retired) status = journal.Retire(
        exists && std::wstring_view(current.installation) == owner ? current : profiles.back());
    if (status != ERROR_SUCCESS) return status;
  }
  for (const auto& record : profiles) {
    std::wstring name;
    status = ProtectedProfileName(desktop_sid_, package, record.signer, owner, &name);
    if (status == ERROR_SUCCESS) status = ScopeProfile(&name);
    if (status != ERROR_SUCCESS) return status;
    if (std::find(retired_profiles_.begin(), retired_profiles_.end(), name) == retired_profiles_.end()) {
      if (retired_profiles_.size() >= 256) return ERROR_NOT_ENOUGH_QUOTA;
      retired_profiles_.push_back(std::move(name));
    }
  }
  return ProtectedRevocationMarker(ProtectedRevocationPath(owner_state_, owner, package), false);
}

DWORD Session::InstallationJob(const Entry& entry, HANDLE* job) {
  if (entry.system_server || entry.operator_process) { *job = system_job_.get(); return *job ? ERROR_SUCCESS : ERROR_NOT_READY; }
  if (!ValidInstallationOwner(entry.installation)) return ERROR_INVALID_PARAMETER;
  const auto key = std::make_pair(entry.package, entry.installation);
  auto found = installation_jobs_.find(key);
  if (found == installation_jobs_.end()) {
    if (installation_jobs_.size() >= 128) return ERROR_NOT_ENOUGH_QUOTA;
    Handle owned;
    const DWORD status = CreateOwnedJob(&owned);
    if (status != ERROR_SUCCESS) return status;
    found = installation_jobs_.emplace(key, std::move(owned)).first;
  }
  *job = found->second.get();
  return ERROR_SUCCESS;
}

DWORD Session::PinOwner(const Entry& entry, Handle* marker) {
  HANDLE raw = nullptr;
  const DWORD status = PinProtectedOwnerMarker(data_, entry.package, entry.installation, &raw);
  if (status == ERROR_SUCCESS) marker->reset(raw);
  return status;
}

DWORD Session::PrepareOwnerDirectory(const std::wstring& package, std::wstring* directory) {
  // This is a file key only, never an AppContainer identity used for launch.
  std::wstring key;
  DWORD status = LegacyProtectedApplicationProfileName(desktop_sid_, package, std::wstring(64, L'0'), &key);
  if (status != ERROR_SUCCESS) return status;
  *directory = owner_state_ + L"\\" + key;
  return PrivateDirectory(*directory, nullptr, false);
}

DWORD Session::StopLegacyProfile(PSID profile) {
  // Older machine-authority profiles did not include an installation owner.
  // Retire matching processes under the authority's own private user before
  // removing their current-tree grants. PPL/system processes that cannot be
  // opened are not processes this non-PPL lowbox launcher can have created.
  Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
  if (snapshot.get() == INVALID_HANDLE_VALUE) return GetLastError();
  PROCESSENTRY32W item{}; item.dwSize = sizeof(item);
  if (!Process32FirstW(snapshot.get(), &item)) return GetLastError();
  do {
    if (!item.th32ProcessID || item.th32ProcessID == GetCurrentProcessId()) continue;
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, item.th32ProcessID));
    if (!process || WaitForSingleObject(process.get(), 0) != WAIT_TIMEOUT) continue;
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(process.get(), TOKEN_QUERY, &raw_token)) continue;
    Handle token(raw_token);
    alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    alignas(TOKEN_APPCONTAINER_INFORMATION) BYTE app[sizeof(TOKEN_APPCONTAINER_INFORMATION) + SECURITY_MAX_SID_SIZE]{};
    DWORD size = 0;
    if (!GetTokenInformation(token.get(), TokenUser, user, sizeof(user), &size) ||
        !EqualSid(reinterpret_cast<TOKEN_USER*>(user)->User.Sid, identity_->sid())) continue;
    if (!GetTokenInformation(token.get(), TokenAppContainerSid, app, sizeof(app), &size)) return GetLastError();
    PSID actual = reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION*>(app)->TokenAppContainer;
    if (!actual || !EqualSid(actual, profile)) continue;
    if (!TerminateProcess(process.get(), ERROR_OPERATION_ABORTED) &&
        WaitForSingleObject(process.get(), 0) != WAIT_OBJECT_0) return GetLastError();
    if (WaitForSingleObject(process.get(), 5000) != WAIT_OBJECT_0) return ERROR_TIMEOUT;
  } while (Process32NextW(snapshot.get(), &item));
  return GetLastError() == ERROR_NO_MORE_FILES ? ERROR_SUCCESS : GetLastError();
}

DWORD Session::PrepareOwner(Entry& entry, ProtectedOwnerJournal& journal) {
  bool retired = false;
  DWORD status = journal.Retired(entry.installation, &retired);
  if (status != ERROR_SUCCESS || retired) return status != ERROR_SUCCESS ? status : ERROR_ACCESS_DENIED;
  ProtectedOwnerRecord previous{}; bool exists = false;
  status = journal.Current(&previous, &exists);
  if (status != ERROR_SUCCESS) return status;
  // This one-run route has no installed signing-lineage transaction. A package
  // spelling and retained owner marker cannot authorize a different signer.
  const bool rotation = exists && entry.installation == previous.installation && entry.signer != previous.signer;
  if (rotation && !options_.persistent_device)
    return ERROR_ACCESS_DENIED;
  if (rotation) {
    revoked_installations_.insert({entry.package, entry.installation});
    status = registration_->RevokeInstallation(entry.installation);
    if (status == ERROR_SUCCESS) status = StopInstallation(entry.package, entry.installation);
    if (status != ERROR_SUCCESS) return status;
    std::vector<ProtectedOwnerRecord> history;
    status = journal.Profiles(entry.installation, &history);
    if (status != ERROR_SUCCESS) return status;
    for (const auto& old : history) {
      if (entry.signer == old.signer) continue;
      std::wstring profile;
      status = ProtectedProfileName(desktop_sid_, entry.package, old.signer, entry.installation, &profile);
      if (status == ERROR_SUCCESS) status = ScopeProfile(&profile);
      container::Sid sid;
      if (status == ERROR_SUCCESS) status = container::ContainerSid(profile, &sid);
      if (status != ERROR_SUCCESS) return status;
      for (const auto& path : {data_ + L"\\data\\" + entry.package, data_ + L"\\user_de\\0\\" + entry.package,
          data_ + L"\\misc\\profiles\\cur\\0\\" + entry.package}) {
        status = container::RevokeTree(path, sid.value);
        if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND) return status;
      }
      if (std::find(retired_profiles_.begin(), retired_profiles_.end(), profile) == retired_profiles_.end()) {
        if (retired_profiles_.size() >= 256) return ERROR_NOT_ENOUGH_QUOTA;
        retired_profiles_.push_back(profile);
      }
    }
  }
  const bool changed = !exists || entry.installation != previous.installation;
  if (exists && changed) {
    // Revoke transferred networking capabilities before retiring the old owner.
    status = registration_->RevokeInstallation(previous.installation);
    if (status != ERROR_SUCCESS) return status;
    // Persist the fence before killing anything or changing a new owner's ACLs.
    status = journal.Retire(previous);
    if (status != ERROR_SUCCESS) return status;
    auto job = installation_jobs_.find(std::make_pair(entry.package, std::wstring(previous.installation)));
    if (job != installation_jobs_.end()) {
      status = StopOwnedJob(job->second.get());
      if (status != ERROR_SUCCESS) return status;
      installation_jobs_.erase(job);
    }
    std::vector<ProtectedOwnerRecord> old_profiles;
    status = journal.Profiles(previous.installation, &old_profiles);
    if (status != ERROR_SUCCESS) return status;
    // The verified head itself remains authority even if an immutable history
    // file was lost. Missing history must not skip its active-tree checks.
    if (std::none_of(old_profiles.begin(), old_profiles.end(), [&](const auto& record) {
          return std::wstring_view(record.signer) == previous.signer;
        })) old_profiles.push_back(previous);
    for (const auto& old : old_profiles) {
      std::wstring profile;
      status = ProtectedProfileName(desktop_sid_, entry.package, old.signer, old.installation, &profile);
      if (status == ERROR_SUCCESS) status = ScopeProfile(&profile);
      if (status != ERROR_SUCCESS) return status;
      container::Sid retired_profile_sid;
      status = container::ContainerSid(profile, &retired_profile_sid);
      if (status == ERROR_SUCCESS) status = StopLegacyProfile(retired_profile_sid.value);
      if (status != ERROR_SUCCESS) return status;
      for (const auto& path : {data_ + L"\\data\\" + entry.package,
           data_ + L"\\user_de\\0\\" + entry.package}) {
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
          const DWORD error = GetLastError();
          if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) continue;
          return error;
        }
        // A recreated marker is not proof that existing userdata is fresh.
        // Retain old contents and fail instead of regranting them to a new SID.
        status = container::RequireNoGrantTree(path, retired_profile_sid.value);
        if (status != ERROR_SUCCESS) return status;
      }
      if (std::find(retired_profiles_.begin(), retired_profiles_.end(), profile) == retired_profiles_.end()) {
        if (retired_profiles_.size() >= 256) return ERROR_NOT_ENOUGH_QUOTA;
        retired_profiles_.push_back(std::move(profile));
      }
    }
    for (auto& [id, old] : processes_) {
      if (old->installation != previous.installation || old->package != entry.package) continue;
      status = TerminateTree(*old, ERROR_OPERATION_ABORTED);
      if (status != ERROR_SUCCESS) return status;
      old->apk_pin.reset(); old->archive_pins.clear();
    }
  }
  if (changed && !options_.persistent_device) {
    std::wstring legacy_name;
    status = LegacyProtectedApplicationProfileName(desktop_sid_, entry.package, entry.signer, &legacy_name);
    container::Sid legacy;
    if (status == ERROR_SUCCESS) status = container::ContainerSid(legacy_name, &legacy);
    if (status == ERROR_SUCCESS) status = StopLegacyProfile(legacy.value);
    if (status != ERROR_SUCCESS) return status;
    // These are verified CURRENT paths only. An unsupported descendant prevents
    // admission; no archive or trash tree is visited or given the new SID.
    for (const auto& path : {entry.apk.substr(0, entry.apk.find_last_of(L'\\')),
         data_ + L"\\data\\" + entry.package, data_ + L"\\user_de\\0\\" + entry.package,
         data_ + L"\\system\\storage-policy\\" + entry.package}) {
      if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) continue;
        return GetLastError();
      }
      if (!exists && (path == data_ + L"\\data\\" + entry.package ||
          path == data_ + L"\\user_de\\0\\" + entry.package)) {
        status = container::RequireAppTrusteesTree(path, {legacy.value, service_profile_->sid.value});
        if (status != ERROR_SUCCESS) return status;
      }
      status = container::RevokeTree(path, legacy.value);
      if (status != ERROR_SUCCESS) return status;
    }
    const std::wstring profile = data_ + L"\\misc\\profiles\\cur\\0\\" + entry.package;
    if (GetFileAttributesW(profile.c_str()) != INVALID_FILE_ATTRIBUTES) {
      const std::wstring archive = root_ + L"\\retired-app-state";
      status = PrivateDirectory(archive, nullptr, false);
      if (status != ERROR_SUCCESS) return status;
      GUID nonce{};
      if (CoCreateGuid(&nonce) != S_OK) return ERROR_GEN_FAILURE;
      wchar_t suffix[40]{};
      if (!StringFromGUID2(nonce, suffix, 40)) return ERROR_GEN_FAILURE;
      if (!MoveFileExW(profile.c_str(), (archive + L"\\profile-" + suffix).c_str(), MOVEFILE_WRITE_THROUGH)) return GetLastError();
      if (!CreateDirectoryW(profile.c_str(), nullptr)) return GetLastError();
      status = container::Grant(profile, service_profile_->sid.value, FILE_ALL_ACCESS, true);
      if (status != ERROR_SUCCESS) return status;
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) return GetLastError();
  }
  ProtectedOwnerRecord current{};
  std::copy(entry.installation.begin(), entry.installation.end(), current.installation);
  std::copy(entry.signer.begin(), entry.signer.end(), current.signer);
  status = journal.Publish(current, options_.persistent_device);
  if (status == ERROR_SUCCESS && rotation) status = registration_->RestoreInstallation(entry.installation);
  if (status == ERROR_SUCCESS && rotation) revoked_installations_.erase({entry.package, entry.installation});
  return status;
}

void Session::CleanupOwners(bool stopping) {
  const ULONGLONG now = GetTickCount64();
  if (!stopping && now < next_owner_cleanup_) return;
  next_owner_cleanup_ = now + 5000;
  unsigned visited = 0;
  for (auto at = retired_profiles_.begin(); at != retired_profiles_.end() && visited < 8;) {
    ++visited;
    const bool retained = std::any_of(processes_.begin(), processes_.end(),
        [&](const auto& item) { return item.second->profile && item.second->profile->name == *at; });
    if (retained) { ++at; continue; }
    DWORD status = ERROR_SUCCESS;
    container::Sid network_sid;
    status = container::ContainerSid(*at, &network_sid);
    if (status == ERROR_SUCCESS) status = NativeNetworkPolicy::Retire(network_sid.value);
    if (status != ERROR_SUCCESS) {
      RecordStartup(directory_, "network.retired-cleanup", status);
      ++at; continue;
    }
    if (!ImpersonateLoggedOnUser(identity_->token())) status = GetLastError();
    else {
      status = container::DeleteContainerProfile(*at);
      if (!RevertToSelf()) std::abort();
    }
    if (status == ERROR_SUCCESS) at = retired_profiles_.erase(at);
    else {
      // Keep the exact queued identity and immutable journal; a failed cleanup
      // never removes its retirement fence or claims profile deletion.
      RecordStartup(directory_, "profile.retired-cleanup", status);
      ++at;
    }
  }
}

DWORD Session::GrantAppFiles(Entry& entry) {
  const std::wstring code = entry.apk.substr(0, entry.apk.find_last_of(L'\\'));
  DWORD status = container::Grant(code, entry.profile->sid.value, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, true);
  if (status != ERROR_SUCCESS) return status;
  const std::wstring package = entry.package;
  for (const auto& path : {data_ + L"\\data\\" + package, data_ + L"\\user_de\\0\\" + package,
      data_ + L"\\misc\\profiles\\cur\\0\\" + package}) {
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
    status = container::Grant(path, entry.profile->sid.value, FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | DELETE, true);
    if (status != ERROR_SUCCESS) return status;
  }
  status = GrantProtectedStoragePolicy(data_, package, entry.profile->sid.value);
  if (status != ERROR_SUCCESS) return status;
  const std::wstring properties = data_ + L"\\system\\gesher-properties";
  if (GetFileAttributesW(properties.c_str()) != INVALID_FILE_ATTRIBUTES) {
    status = container::Grant(properties, runtime_capability_.value, FILE_GENERIC_READ, true);
  }
  if (status == ERROR_SUCCESS && entry.unisolated) {
    PSID user = nullptr;
    if (!ConvertStringSidToSidW(desktop_sid_.c_str(), &user)) return GetLastError();
    LocalMemory own_user(user);
    status = container::Grant(code, user, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, true);
    if (status == ERROR_SUCCESS) status = GrantPrivateSystemViewReader(system_view_, user);
    if (status == ERROR_SUCCESS) status = DesktopGrants(package, true);
    if (status == ERROR_SUCCESS) status = GrantProtectedStoragePolicy(data_, package, user);
    if (status == ERROR_SUCCESS && GetFileAttributesW(properties.c_str()) != INVALID_FILE_ATTRIBUTES)
      status = container::Grant(properties, user, FILE_GENERIC_READ, true);
  }
  return status;
}

DWORD Session::EnrollFork(Entry& parent, const wire::Request& request,
    const std::vector<std::byte>& payload, wire::Reply* reply) {
  if (!parent.initialized || parent.system_server || parent.operator_process || !payload.empty() ||
      request.pid || request.uid || request.target_sdk || request.flags || request.start_time || request.start_sequence ||
      request.lifetime_milliseconds || !request.standard_handles[0] || request.standard_handles[0] > UINTPTR_MAX ||
      request.standard_handles[1] || request.standard_handles[2] || processes_.size() >= 128) return ERROR_ACCESS_DENIED;
  Entry* root = Root(parent);
  if (!root || revoked_installations_.count({parent.package, parent.installation})) return ERROR_ACCESS_DENIED;
  Handle marker; DWORD status = PinOwner(parent, &marker);
  if (status != ERROR_SUCCESS) return status;
  HANDLE raw = nullptr;
  if (!DuplicateHandle(parent.launch->process(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(request.standard_handles[0])),
      GetCurrentProcess(), &raw, PROCESS_ALL_ACCESS, FALSE, 0)) return GetLastError();
  Handle captured(raw);
  if (Find(GetProcessId(raw), CreationTime(raw))) return ERROR_ALREADY_EXISTS;
  HANDLE job = nullptr; status = InstallationJob(parent, &job);
  if (status != ERROR_SUCCESS) return status;
  auto child = std::make_unique<Entry>();
  status = AuthorityLaunch::AdoptFork(*parent.launch, raw, job, &cleanup_.profile_error, &child->launch);
  if (status != ERROR_SUCCESS) return status;
  child->fork_child = true; child->unisolated = parent.unisolated; child->uid = parent.uid; child->parent = parent.registration;
  child->root_app = parent.root_app; child->registration = next_id_++;
  child->package = parent.package; child->signer = parent.signer; child->digest = parent.digest;
  child->apk = parent.apk; child->installation = parent.installation;
  child->profile = parent.profile; child->app_environment = parent.app_environment; child->internet = parent.internet;
  child->block = root->block;
  child->working_directory = parent.working_directory;
  child->start_time = CreationTime(raw);
  if (!child->start_time) return ERROR_INVALID_DATA;
  for (const auto& pin : parent.archive_pins) {
    HANDLE duplicated = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), pin.get(), GetCurrentProcess(), &duplicated, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
    child->archive_pins.emplace_back(duplicated);
  }
  if (parent.apk_pin) {
    HANDLE duplicated = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), parent.apk_pin.get(), GetCurrentProcess(), &duplicated, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
    child->apk_pin.reset(duplicated);
  }
  status = MakeLogs(*child);
  if (status == ERROR_SUCCESS) status = ProtectedSignalChannel::Create(raw, &child->signals);
  LocalMemory descriptor;
  if (status == ERROR_SUCCESS) status = PipeSecurity(raw, &descriptor);
  if (status != ERROR_SUCCESS) return status;
  SECURITY_ATTRIBUTES security{sizeof(security), descriptor.get(), FALSE};
  const auto locator = wire::ForkLocator(child->launch->pid(), child->start_time);
  status = AuthorityPeer::Create(raw, locator.c_str(), &security, &child->peer,
      child->unisolated ? AuthorityPeer::Kind::kTrustedLaunch : AuthorityPeer::Kind::kAppContainer);
  if (status == ERROR_SUCCESS) status = registration_->Register(child->registration, child->uid,
      binder::PeerRole::kClient, *child->launch, child->installation, child->package);
  if (status != ERROR_SUCCESS) return status;
  Entry* admitted = child.get();
  processes_.emplace(child->registration, std::move(child));
  try { admitted->worker = std::thread([this, admitted] { Serve(*admitted); }); }
  catch (const std::system_error&) {
    registration_->Revoke(admitted->registration);
    const uint64_t id = admitted->registration;
    admitted->launch->Stop(5000); processes_.erase(id);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  reply->pid = admitted->launch->pid(); reply->start_time = admitted->start_time;
  return ERROR_SUCCESS;
}

DWORD Session::SpawnCompiler(Entry& requester, const wire::Request& request,
    const std::vector<std::byte>& payload, wire::Reply* reply) {
  const char* phase = "compiler.request";
  const DWORD result = [&]() -> DWORD {
  if (!requester.system_server || !requester.initialized || request.uid || request.target_sdk ||
      request.start_sequence || request.pid || request.start_time || request.flags ||
      request.lifetime_milliseconds || compilers_.size() >= 16) return ERROR_ACCESS_DENIED;
  wire::Reader reader(payload); wire::SpawnIdentity identity;
  std::u16string raw_tool, memory, cpu, count;
  if (!wire::ReadSpawnIdentity(reader, &identity) || !reader.Read(&raw_tool) ||
      !reader.Read(&memory) || !reader.Read(&cpu) || !reader.Read(&count)) return ERROR_INVALID_DATA;
  const auto number = [](std::u16string_view value, uint32_t limit, uint32_t* output) {
    if (value.empty() || value.size() > 10) return false;
    uint64_t result = 0;
    for (char16_t c : value) { if (c < u'0' || c > u'9') return false; result = result * 10 + c - u'0'; if (result > limit) return false; }
    *output = static_cast<uint32_t>(result); return true;
  };
  uint32_t memory_mib = 0, cpu_rate = 0, arguments_count = 0;
  if (!number(memory, 4096, &memory_mib) || !number(cpu, 10000, &cpu_rate) ||
      !number(count, 128, &arguments_count) || !arguments_count) return ERROR_INVALID_PARAMETER;
  std::vector<std::wstring> arguments;
  for (uint32_t index = 0; index < arguments_count; ++index) {
    std::u16string argument; if (!reader.Read(&argument)) return ERROR_INVALID_DATA;
    arguments.push_back(Wide(argument));
  }
  const auto package = Wide(identity.package), base = Wide(identity.apk), tool = Wide(raw_tool);
  const auto scope = Wide(identity.installation);
  if (!reader.empty() || !PackageName(package) || !ValidInstallationOwner(scope) ||
      !HexDigest(Wide(identity.signer)) || (tool != L"dex2oat" && tool != L"profman")) return ERROR_INVALID_PARAMETER;
  // Installation-time compilation precedes publication of the installation
  // owner marker. Its complete code generation is instead verified and pinned
  // by the already authenticated package manager and this exact manifest.
  const auto generation = base.substr(0, base.find_last_of(L'\\'));
  const auto prefix = data_ + L"\\app\\" + package + L"-";
  if (generation.size() <= prefix.size() || !Same(std::wstring_view(generation).substr(0, prefix.size()), prefix) ||
      generation.find(L'\\', prefix.size()) != std::wstring::npos) return ERROR_ACCESS_DENIED;
  std::vector<Handle> pins;
  phase = "compiler.archives";
  DWORD status = PinArchives(identity, &pins);
  if (status != ERROR_SUCCESS) return status;
  CompilerAdmission admission;
  phase = "compiler.admission";
  status = AdmitCompiler(runtime_, data_, package, base, tool, arguments, &admission, system_view_);
  if (status != ERROR_SUCCESS) return status;
  std::wstring profile_name = L"Gesher.Compile." + scope;
  profile_name += L"." + std::to_wstring(next_id_++);
  phase = "compiler.profile-name";
  status = ScopeProfile(&profile_name);
  if (status != ERROR_SUCCESS) return status;
  std::shared_ptr<Profile> profile;
  phase = "compiler.profile";
  status = CreateProfile(profile_name, &profile);
  if (status != ERROR_SUCCESS) return status;
  auto resources = std::make_shared<CompilerResources>();
  resources->profile = profile; resources->error = &cleanup_.profile_error;
  const auto admit = [&](const std::wstring& path, bool directory, DWORD rights) -> DWORD {
    Handle pin(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
        directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : 0), nullptr));
    if (pin.get() == INVALID_HANDLE_VALUE) return GetLastError();
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(pin.get(), &info)) return GetLastError();
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory || (!directory && info.nNumberOfLinks != 1)) return ERROR_ACCESS_DENIED;
    std::wstring final(32768, L'\0');
    const DWORD size = GetFinalPathNameByHandleW(pin.get(), final.data(), static_cast<DWORD>(final.size()), FILE_NAME_NORMALIZED);
    if (!size || size >= final.size()) return ERROR_INVALID_DATA;
    final.resize(size); if (!Same(final, L"\\\\?\\" + path)) return ERROR_ACCESS_DENIED;
    const DWORD granted = container::Grant(path, profile->sid.value, rights, directory);
    if (granted != ERROR_SUCCESS) return granted;
    resources->grants.emplace_back(path, directory);
    pins.push_back(std::move(pin)); return ERROR_SUCCESS;
  };
  phase = "compiler.read-inputs";
  for (const auto& file : admission.read_only_files) {
    status = admit(file, false, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE);
    if (status != ERROR_SUCCESS) return status;
  }
  phase = "compiler.apk-grants";
  for (const auto& archive : identity.archives) {
    status = admit(generation + L"\\" + Wide(archive.file), false, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE);
    if (status != ERROR_SUCCESS) return status;
  }
  phase = "compiler.output-grants";
  for (const auto& directory : admission.writable_directories) {
    status = admit(directory, true, FILE_ALL_ACCESS);
    if (status != ERROR_SUCCESS) return status;
  }
  const auto temporary = root_ + L"\\tmp\\compiler-" + scope;
  phase = "compiler.temporary";
  status = PrivateDirectory(temporary, identity_->sid());
  if (status == ERROR_SUCCESS) status = container::Grant(temporary, identity_->sid(), FILE_ALL_ACCESS, true);
  if (status == ERROR_SUCCESS) status = container::Grant(temporary, profile->sid.value, FILE_ALL_ACCESS, true);
  if (status != ERROR_SUCCESS) return status;
  resources->grants.emplace_back(temporary, true);
  const auto environment = Environment(1000, {}, temporary);
  const auto executable = runtime_ + L"\\" + tool + L".exe";
  std::wstring command;
  for (const auto& argument : arguments) { if (!command.empty()) command += L" "; command += Quote(argument); }
  if (command.size() >= 30000) return ERROR_BUFFER_OVERFLOW;
  phase = "compiler.standard-handles";
  Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
  Handle log(CreateFileW((root_ + L"\\logs\\dexopt.log").c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (input.get() == INVALID_HANDLE_VALUE || log.get() == INVALID_HANDLE_VALUE) return GetLastError();
  SID_AND_ATTRIBUTES cap{runtime_capability_.value, SE_GROUP_ENABLED};
  const SECURITY_CAPABILITIES capabilities{profile->sid.value, &cap, 1, 0};
  AuthorityLaunchSpec spec{executable.c_str(), runtime_.c_str(), command, environment,
      capabilities, identity_->sid(), identity_->session(), &cleanup_.profile_error, nullptr,
      identity_->session_objects(), identity_->app_container_objects(), profile->package_objects.get()};
  spec.standard_handles = {input.get(), log.get(), log.get()};
  std::vector<HANDLE> raw_pins; for (const auto& pin : pins) raw_pins.push_back(pin.get());
  std::unique_ptr<CompilerWorker> worker;
  phase = "compiler.create";
  status = CompilerWorker::Create(identity_->token(), spec, memory_mib, cpu_rate, raw_pins, resources, &worker);
  phase = "compiler.package-objects";
  if (status == ERROR_SUCCESS) status = profile->PinPackageObjects(worker->launch());
  HANDLE wait = nullptr;
  phase = "compiler.wait-handle";
  if (status == ERROR_SUCCESS) status = worker->DuplicateWaitHandle(requester.launch->process(), &wait);
  if (status != ERROR_SUCCESS) return status;
  const uint64_t id = next_id_++;
  reply->pid = worker->pid(); reply->start_time = worker->start_time();
  auto inserted = compilers_.emplace(id, Compile{package, std::move(worker)}).first;
  phase = "compiler.start";
  status = inserted->second.worker->Start();
  if (status != ERROR_SUCCESS) {
    HANDLE local = nullptr;
    if (DuplicateHandle(requester.launch->process(), wait, GetCurrentProcess(), &local, 0, FALSE,
        DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS)) CloseHandle(local);
    inserted->second.worker->Stop();
    return status;
  }
  reply->wait_handle = reinterpret_cast<uintptr_t>(wait);
  return ERROR_SUCCESS;
  }();
  if (result != ERROR_SUCCESS) {
    try { RecordStartup(root_ + L"\\logs", phase, result); }
    catch (...) {}  // Diagnostics cannot alter admission or cleanup.
  }
  return result;
}

DWORD Session::Spawn(Entry& requester, const wire::Request& request,
    const std::vector<std::byte>& payload, wire::Reply* reply) {
  if (!requester.system_server || request.uid < 10000 || request.uid > 19999 ||
      !request.start_sequence || !request.target_sdk || request.pid || request.start_time || request.flags ||
      request.lifetime_milliseconds) return ERROR_ACCESS_DENIED;
  size_t applications = 0;
  for (const auto& [id, entry] : processes_) if (entry->registration == entry->root_app) ++applications;
  for (const auto& [id, exited] : exits_) if (exited.application) ++applications;
  // Android must observe prior application exits before more process slots are
  // admitted. Command exits have a separate bounded short-lived history.
  if (applications >= 64) return ERROR_NOT_ENOUGH_QUOTA;
  wire::Reader reader(payload);
  wire::SpawnIdentity identity;
  if (!wire::ReadSpawnIdentity(reader, &identity)) return ERROR_INVALID_DATA;
  auto entry = std::make_unique<Entry>();
  entry->package = Wide(identity.package); entry->apk = Wide(identity.apk);
  entry->digest = Wide(identity.digest); entry->signer = Wide(identity.signer);
  entry->installation = Wide(identity.installation);
  const std::wstring process_name = Wide(identity.process);
  if (!PackageName(entry->package) || !HexDigest(entry->digest) || !HexDigest(entry->signer) ||
      !ValidInstallationOwner(entry->installation) ||
      (process_name != entry->package && !process_name.starts_with(entry->package + L":"))) return ERROR_INVALID_PARAMETER;
  std::vector<std::wstring> environment;
  std::map<std::wstring, bool> keys;
  while (!reader.empty()) {
    std::u16string value;
    if (!reader.Read(&value) || environment.size() >= 32) return ERROR_INVALID_DATA;
    const std::wstring setting = Wide(value);
    if (!AllowedEnvironment(setting) || !keys.emplace(setting.substr(0, setting.find(L'=')), true).second) return ERROR_INVALID_PARAMETER;
    environment.push_back(setting);
  }
  const auto installation_key = std::make_pair(entry->package, entry->installation);
  const auto stopped = stopped_through_.find(installation_key);
  if (stopped != stopped_through_.end() && request.start_sequence <= stopped->second) return ERROR_ACCESS_DENIED;
  DWORD status = PinArchives(identity, &entry->archive_pins);
  if (status != ERROR_SUCCESS) return status;
  // The protected marker is the installer's durable authority, not a caller's
  // UUID assertion. Keep the exact marker pinned without DELETE sharing until
  // all ACL work, enrollment and the suspended child's resume have completed.
  Handle owner_marker;
  status = PinOwner(*entry, &owner_marker);
  if (status != ERROR_SUCCESS) return status;
  std::wstring owner_directory;
  status = PrepareOwnerDirectory(entry->package, &owner_directory);
  ProtectedOwnerJournal owner_journal;
  if (status == ERROR_SUCCESS) status = owner_journal.Open(owner_directory);
  if (status == ERROR_SUCCESS) status = PrepareOwner(*entry, owner_journal);
  if (status != ERROR_SUCCESS) return status;
  entry->uid = request.uid;
  for (const auto* policy : {L"GESHER_INET", L"GESHER_LAN", L"GESHER_HOST_LOOPBACK", L"GESHER_ISOLATION_APPROVED"}) {
    const auto zero = std::wstring(policy) + L"=0", one = std::wstring(policy) + L"=1";
    if (std::find(environment.begin(), environment.end(), zero) == environment.end() &&
        std::find(environment.begin(), environment.end(), one) == environment.end()) return ERROR_INVALID_PARAMETER;
  }
  entry->internet = std::find(environment.begin(), environment.end(), L"GESHER_INET=1") != environment.end();
  entry->unisolated = std::find(environment.begin(), environment.end(), L"GESHER_ISOLATION_APPROVED=1") != environment.end();
  if (entry->unisolated && !options_.persistent_device) return ERROR_ACCESS_DENIED;
  if (options_.persistent_device) {
    auto transition = Transition(entry->package, entry->installation, entry->unisolated);
    PrivatePackageMode mode{};
    status = QueryPrivatePackageTransition(transition, &mode);
    if (status != ERROR_SUCCESS) return status;
    // An update invalidates a generation-bound Java opt-out receipt. Restore
    // private storage with actual old-handle retirement before running it.
    if (mode == PrivatePackageMode::kDesktop && !entry->unisolated) {
      status = PreparePrivatePackageTransition(transition);
      if (status != ERROR_SUCCESS) return status;
      mode = PrivatePackageMode::kPendingPrivate;
    }
    const bool desktop_mode = mode == PrivatePackageMode::kDesktop || mode == PrivatePackageMode::kPendingDesktop;
    const bool pending = mode == PrivatePackageMode::kPendingDesktop || mode == PrivatePackageMode::kPendingPrivate;
    if (desktop_mode != entry->unisolated) return ERROR_ACCESS_DENIED;
    if (pending) {
      // Only the trusted SystemServer's canonical, durable receipt can finish
      // a matching prepared transaction after a crash.
      status = DesktopGrants(entry->package, desktop_mode);
      if (status == ERROR_SUCCESS) status = CommitPrivatePackageTransition(transition);
      if (status == ERROR_SUCCESS) status = registration_->RestoreInstallation(entry->installation);
      if (status != ERROR_SUCCESS) return status;
      revoked_installations_.erase(installation_key);
    }
  }
  if (revoked_installations_.count(installation_key)) return ERROR_ACCESS_DENIED;
  entry->app_environment = environment;
  entry->parent = requester.registration;
  entry->root_app = entry->registration = next_id_++;
  std::wstring profile_name;
  status = ProtectedProfileName(desktop_sid_, entry->package, entry->signer, entry->installation, &profile_name);
  if (status == ERROR_SUCCESS) status = ScopeProfile(&profile_name);
  if (status == ERROR_SUCCESS) status = CreateProfile(profile_name, &entry->profile);
  if (status == ERROR_SUCCESS) status = GrantAppFiles(*entry);
  if (status == ERROR_SUCCESS) status = MakeLogs(*entry);
  if (status != ERROR_SUCCESS) return status;
  std::wstring arguments = VmOptions() + L" -Xusejit:true android.app.GesherAppProcess --package " +
      Quote(entry->package) + L" --start-seq " + std::to_wstring(request.start_sequence) +
      L" --target-sdk " + std::to_wstring(request.target_sdk);
  const bool selected_package = entry->digest == options_.apk_sha256 && Same(entry->apk, staged_path_);
  entry->selected_initial = selected_package && process_name == entry->package;
  Entry* launched = nullptr;
  status = StartEntry(std::move(entry), runtime_ + L"\\dalvikvm.exe", arguments, std::move(environment), &launched);
  if (status != ERROR_SUCCESS) return status;
  // The selected physical object is retained from the elevated chooser. Grant
  // it once, only to the exact verified APK's primary process.
  if (selected_package && selected_ && process_name == launched->package) {
    std::unique_ptr<BlockSession> selected_block;
    status = BlockSession::Adopt(std::move(selected_), launched->launch->process(),
        GetTickCount64() + 3600000, &selected_block);
    if (status == ERROR_SUCCESS) launched->block = std::move(selected_block);
    if (status != ERROR_SUCCESS) {
      registration_->Revoke(launched->registration);
      TerminateProcess(launched->launch->process(), status);
      return status;
    }
  }
  reply->pid = launched->launch->pid();
  reply->start_time = launched->start_time;
  reply->running = 1;
  return ERROR_SUCCESS;
}

DWORD Session::Initialize(Entry& entry, wire::Reply* reply) {
  if (entry.initialized) return ERROR_ALREADY_ASSIGNED;
  HANDLE log_mutex = nullptr;
  if (!entry.log_mutex) return ERROR_NOT_READY;
  if (!DuplicateHandle(GetCurrentProcess(), entry.log_mutex.get(),
      entry.launch->process(), &log_mutex, SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, 0)) return GetLastError();
  reply->log_mutex = reinterpret_cast<uintptr_t>(log_mutex);
  HANDLE signal_section = nullptr, signal_event = nullptr;
  DWORD signal_status = entry.signals->Handoff(&signal_section, &signal_event);
  if (signal_status != ERROR_SUCCESS) return signal_status;
  reply->signal_section = reinterpret_cast<uintptr_t>(signal_section);
  reply->signal_event = reinterpret_cast<uintptr_t>(signal_event);
  // No generic numeric HANDLE is accepted on this path. All transferred
  // resources were created or type-checked by this authority for this process.
  for (size_t i = 0; !entry.fork_child && i < 3; ++i) {
    HANDLE handle = nullptr;
    if (!entry.standard[i] || !DuplicateHandle(GetCurrentProcess(), entry.standard[i].get(),
        entry.launch->process(), &handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
    reply->standard_handles[i] = reinterpret_cast<uintptr_t>(handle);
  }
  Entry* root = Root(entry);
  if (!entry.fork_child && root && root->block) {
    BlockGuestHandles handles;
    const DWORD status = root->block->AttachChild(entry.launch->process(), &handles);
    if (status != ERROR_SUCCESS) return status;
    reply->block_pipe = reinterpret_cast<uintptr_t>(handles.pipe);
    reply->block_gate = reinterpret_cast<uintptr_t>(handles.gate);
    reply->block_revoked = reinterpret_cast<uintptr_t>(handles.revoked);
  }
  reply->uid = reply->gid = entry.uid;
  reply->role = entry.system_server ? 1 : 0;
  entry.initialized = true;
  for (auto& standard : entry.standard) standard.reset();
  if (entry.root_app == entry.registration) application_started_ = true;
  if (entry.selected_initial && ready_) {
    SetEvent(ready_.get());
  }
  return ERROR_SUCCESS;
}

DWORD Session::Dispatch(Entry& entry, const wire::Request& request,
    const std::vector<std::byte>& payload, wire::Reply* reply) {
  if (WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT) return ERROR_OPERATION_ABORTED;
  if (request.magic != wire::kMagic || request.version != wire::kVersion || request.reserved ||
      request.payload_bytes != payload.size() || request.payload_bytes > wire::kMaximumPayload) return ERROR_INVALID_DATA;
  if (request.operation != wire::Operation::kSpawnCommand && request.operation != wire::Operation::kEnrollFork &&
      (request.standard_handles[0] || request.standard_handles[1] || request.standard_handles[2])) return ERROR_INVALID_DATA;
  if (!entry.initialized) {
    if (request.operation != wire::Operation::kInitialize || !payload.empty() || request.uid ||
        request.target_sdk || request.flags || request.start_sequence || request.lifetime_milliseconds ||
        request.pid != entry.launch->pid() || request.start_time != entry.start_time) return ERROR_ACCESS_DENIED;
    reply->pid = request.pid; reply->start_time = request.start_time;
    return Initialize(entry, reply);
  }
  if (request.operation == wire::Operation::kStopInstallation ||
      request.operation == wire::Operation::kRevokeInstallation || request.operation == wire::Operation::kRestoreInstallation ||
      request.operation == wire::Operation::kRetireInstallation)
    return ChangeInstallation(entry, request, payload);
  if (request.operation == wire::Operation::kPrepareIsolation || request.operation == wire::Operation::kCommitIsolation)
    return Isolation(entry, request, payload);
  if (request.operation == wire::Operation::kDesktopProcessAlive) {
    if (!entry.system_server || !payload.empty() || !request.pid || !request.start_time || request.uid ||
        request.target_sdk || request.flags || request.start_sequence || request.lifetime_milliseconds)
      return ERROR_ACCESS_DENIED;
    reply->pid = request.pid; reply->start_time = request.start_time;
    // Return only liveness of this exact WTS user's process generation. Never
    // give the private server access to a desktop process or its handle table.
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, request.pid));
    if (!process.get() || process.get() == INVALID_HANDLE_VALUE || WaitForSingleObject(process.get(), 0) != WAIT_TIMEOUT)
      return ERROR_SUCCESS;
    FILETIME born{}, exited{}, kernel{}, user_time{};
    if (!GetProcessTimes(process.get(), &born, &exited, &kernel, &user_time) ||
        ((static_cast<uint64_t>(born.dwHighDateTime) << 32) | born.dwLowDateTime) != request.start_time)
      return ERROR_SUCCESS;
    HANDLE raw = nullptr; if (!OpenProcessToken(process.get(), TOKEN_QUERY, &raw)) return ERROR_SUCCESS;
    Handle token(raw); DWORD size = 0, session = 0, contained = 1;
    TOKEN_STATISTICS stats{}, desktop_stats{};
    alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    if (GetTokenInformation(raw, TokenUser, user, sizeof(user), &size) &&
        GetTokenInformation(raw, TokenSessionId, &session, sizeof(session), &size) &&
        GetTokenInformation(raw, TokenIsAppContainer, &contained, sizeof(contained), &size) &&
        GetTokenInformation(raw, TokenStatistics, &stats, sizeof(stats), &size) &&
        GetTokenInformation(desktop_token_.get(), TokenStatistics, &desktop_stats, sizeof(desktop_stats), &size) &&
        !contained && session == options_.desktop_session && SidText(reinterpret_cast<TOKEN_USER*>(user)->User.Sid) == desktop_sid_ &&
        stats.AuthenticationId.LowPart == desktop_stats.AuthenticationId.LowPart &&
        stats.AuthenticationId.HighPart == desktop_stats.AuthenticationId.HighPart)
      reply->running = 1;
    return ERROR_SUCCESS;
  }
  if (request.operation == wire::Operation::kRefreshDesktopResources) {
    if (!entry.system_server || !payload.empty() || request.pid || request.start_time || request.uid ||
        request.target_sdk || request.flags || request.start_sequence || request.lifetime_milliseconds)
      return ERROR_ACCESS_DENIED;
    return desktop_resources_ ? desktop_resources_->RefreshNow() : ERROR_NOT_READY;
  }
  if (request.operation == wire::Operation::kOpenControlPanel) {
    if (!entry.system_server || !payload.empty() || request.pid || request.start_time || request.uid ||
        request.target_sdk || request.flags || request.start_sequence || request.lifetime_milliseconds)
      return ERROR_ACCESS_DENIED;
    return OpenControlPanel();
  }
  if (request.operation == wire::Operation::kSpawn) return Spawn(entry, request, payload, reply);
  if (request.operation == wire::Operation::kSpawnCompiler) return SpawnCompiler(entry, request, payload, reply);
  if (request.operation == wire::Operation::kSpawnCommand) return SpawnCommand(entry, request, payload, reply);
  if (request.operation == wire::Operation::kEnrollFork) return EnrollFork(entry, request, payload, reply);
  if (request.operation == wire::Operation::kInitialize || request.uid || request.target_sdk || request.start_sequence) return ERROR_INVALID_DATA;
  // USB observation is dispatched separately, after releasing mutex_. Driver
  // I/O must not hold the process registry or delay another process's revoke.
  if (request.operation == wire::Operation::kUsbObservation) return ERROR_INVALID_FUNCTION;
  Entry* child = Find(request.pid, request.start_time);
  reply->pid = request.pid; reply->start_time = request.start_time;
  if (!child && entry.system_server && request.operation == wire::Operation::kKill &&
      payload.empty() && !request.flags && !request.lifetime_milliseconds) {
    for (auto found = compilers_.begin(); found != compilers_.end(); ++found) {
      auto& worker = found->second.worker;
      if (worker->pid() != request.pid || worker->start_time() != request.start_time) continue;
      const DWORD stopped = worker->Stop();
      // Stop drains the entire job. A successful reply must also release its
      // output pins and profile grants, rather than defer them to Reap().
      if (stopped == ERROR_SUCCESS) compilers_.erase(found);
      return stopped;
    }
  }
  if (!child) {
    for (auto found = exits_.begin(); found != exits_.end(); ++found) {
      const Exit& exited = found->second;
      if (exited.pid != request.pid || exited.start_time != request.start_time) continue;
      if (!entry.system_server && exited.parent != entry.registration) return ERROR_ACCESS_DENIED;
      if (!payload.empty() || request.lifetime_milliseconds) return ERROR_INVALID_DATA;
      if (request.operation == wire::Operation::kStatus && !request.flags) {
        reply->exit_code = exited.code;
        reply->running = 0;
        exits_.erase(found);
        return ERROR_SUCCESS;
      }
      if ((request.operation == wire::Operation::kKill && !request.flags) ||
          (request.operation == wire::Operation::kSignal && request.flags == 9)) return ERROR_SUCCESS;
      return ERROR_PROCESS_ABORTED;
    }
    return ERROR_NOT_FOUND;
  }
  if (!entry.system_server && child->parent != entry.registration) return ERROR_ACCESS_DENIED;
  switch (request.operation) {
    case wire::Operation::kSignal:
      if (!payload.empty() || request.flags > 64 || request.lifetime_milliseconds) return ERROR_INVALID_DATA;
      if (request.flags == 9) return TerminateTree(*child, 137);
      return child->signals->Send(static_cast<int>(request.flags), entry.launch->pid());
    case wire::Operation::kStatus: {
      if (!payload.empty() || request.flags || request.lifetime_milliseconds) return ERROR_INVALID_DATA;
      const DWORD wait = WaitForSingleObject(child->launch->process(), 0);
      if (wait == WAIT_FAILED) return GetLastError();
      reply->running = wait == WAIT_TIMEOUT;
      DWORD code = 0;
      if (!GetExitCodeProcess(child->launch->process(), &code)) return GetLastError();
      reply->exit_code = code;
      if (!reply->running) child->exit_observed = true;
      return ERROR_SUCCESS;
    }
    case wire::Operation::kKill:
      if (!payload.empty() || request.flags || request.lifetime_milliseconds) return ERROR_INVALID_DATA;
      return TerminateTree(*child, 137);
    case wire::Operation::kRevokeBlock:
      if (!entry.system_server || !payload.empty() || request.flags || request.lifetime_milliseconds) return ERROR_ACCESS_DENIED;
      return child->block ? child->block->Revoke() : ERROR_NOT_FOUND;
    case wire::Operation::kGrantBlock: {
      // Ordinary Android UI cannot create a new machine grant. It may only
      // confirm the exact already-authorized selected object and access mode.
      if (!entry.system_server || request.flags > 1 || !request.lifetime_milliseconds ||
          request.lifetime_milliseconds > 3600000 || !child->block) return ERROR_ACCESS_DENIED;
      wire::Reader reader(payload); std::u16string selected;
      if (!reader.Read(&selected) || !reader.empty() || !Same(Wide(selected), options_.selected_interface) ||
          (request.flags && !options_.allow_write)) return ERROR_ACCESS_DENIED;
      return child->block->Validate();
    }
    default: return ERROR_INVALID_FUNCTION;
  }
}

DWORD Session::ResolveProxy(Entry& entry, const wire::Request& request,
    const std::vector<std::byte>& payload, wire::Reply* reply) try {
  std::u16string raw_url;
  {
    std::lock_guard lock(mutex_);
    if (!entry.initialized || (!entry.system_server && !entry.internet) || entry.operator_process ||
        WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT ||
        WaitForSingleObject(entry.launch->process(), 0) != WAIT_TIMEOUT ||
        revoked_installations_.count({entry.package, entry.installation})) return ERROR_ACCESS_DENIED;
    if (request.magic != wire::kMagic || request.version != wire::kVersion || request.reserved ||
        request.operation != wire::Operation::kResolveDesktopProxy || request.payload_bytes != payload.size() ||
        request.pid || request.uid || request.target_sdk || request.flags || request.start_time || request.start_sequence ||
        request.lifetime_milliseconds || request.standard_handles[0] || request.standard_handles[1] || request.standard_handles[2])
      return ERROR_INVALID_DATA;
    wire::Reader reader(payload);
    if (!reader.Read(&raw_url) || !reader.empty()) return ERROR_INVALID_DATA;
  }
  std::wstring result;
  DWORD status = ResolveDesktopProxy(desktop_token_.get(), entry.launch->process(), stop_, options_.service_stop,
      Wide(raw_url), &result);
  if (status != ERROR_SUCCESS) return status;
  std::lock_guard lock(mutex_);
  if (WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT || WaitForSingleObject(entry.launch->process(), 0) != WAIT_TIMEOUT ||
      revoked_installations_.count({entry.package, entry.installation})) return ERROR_CANCELLED;
  if (result.empty() || result.size() > 32768) return ERROR_BUFFER_OVERFLOW;
  const DWORD bytes = static_cast<DWORD>(result.size() * sizeof(wchar_t));
  // One bounded response section per admitted process. A caller retaining old
  // read handles cannot cause unbounded pagefile allocation in the service.
  if (!entry.proxy_reply) entry.proxy_reply.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 65536, nullptr));
  if (!entry.proxy_reply) return GetLastError();
  void* mapped = MapViewOfFile(entry.proxy_reply.get(), FILE_MAP_WRITE, 0, 0, bytes);
  if (!mapped) return GetLastError();
  std::memcpy(mapped, result.data(), bytes); UnmapViewOfFile(mapped);
  HANDLE delivered = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), entry.proxy_reply.get(), entry.launch->process(), &delivered,
      SECTION_MAP_READ | SECTION_QUERY, FALSE, 0)) return GetLastError();
  reply->observation_section = reinterpret_cast<uintptr_t>(delivered); reply->observation_bytes = bytes;
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

DWORD Session::ArchiveLegacyKeys(Entry& entry, const wire::Request& request,
    const std::vector<std::byte>& payload, wire::Reply* reply) try {
  std::u16string admitted, archive, binding;
  {
    std::lock_guard lock(mutex_);
    if (WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT) return ERROR_OPERATION_ABORTED;
    if (request.magic != wire::kMagic || request.version != wire::kVersion || request.reserved ||
        request.operation != wire::Operation::kArchiveLegacyKeys ||
        request.payload_bytes != payload.size() || request.payload_bytes > wire::kMaximumPayload ||
        request.standard_handles[0] || request.standard_handles[1] || request.standard_handles[2] ||
        request.uid || request.target_sdk || request.flags || request.start_sequence ||
        request.lifetime_milliseconds) return ERROR_INVALID_DATA;
    // Role/generation are authority-owned enrollment, not caller claims.
    if (!entry.initialized || !entry.system_server || entry.uid != 1000 ||
        request.pid != entry.launch->pid() || request.start_time != entry.start_time)
      return ERROR_ACCESS_DENIED;
    if (!ResolveLegacyArchivePaths(data_, payload, &admitted, &archive, &binding))
      return ERROR_INVALID_DATA;
  }
  // Like ObserveUsb, this Entry and its exact peer/process stay alive for this
  // Serve worker. The registry lock is released before provider-lock waits and
  // disk I/O, so other clients and shutdown/reaping can continue. Synchronous
  // filesystem flushes have no invented cancellation or finite-time guarantee.
  DWORD status = entry.peer->Authenticate();
  if (status == ERROR_SUCCESS && WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT)
    status = ERROR_OPERATION_ABORTED;
  if (status == ERROR_SUCCESS) {
    const char* phase = "legacy-archive.begin";
    status = gesher::keystore::ArchiveLegacy(admitted, archive, binding, &phase);
    if (status != ERROR_SUCCESS) {
      try { RecordStartup(root_ + L"\\logs", phase, status); }
      catch (...) {}  // Optional diagnostics must preserve the archive result.
    }
  }
  if (status == ERROR_SUCCESS) status = entry.peer->Authenticate();
  if (status == ERROR_SUCCESS && WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT)
    status = ERROR_OPERATION_ABORTED;
  reply->pid = request.pid;
  reply->start_time = request.start_time;
  return status;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

DWORD Session::ValidateUsbObservation(const Entry& entry, const wire::Request& request,
    const std::vector<std::byte>& payload, UsbQuery* query) try {
  if (WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT) return ERROR_OPERATION_ABORTED;
  if (request.magic != wire::kMagic || request.version != wire::kVersion || request.reserved ||
      request.payload_bytes != payload.size() || request.payload_bytes > wire::kMaximumPayload ||
      request.standard_handles[0] || request.standard_handles[1] || request.standard_handles[2] ||
      request.operation != wire::Operation::kUsbObservation || request.uid || request.target_sdk ||
      request.start_sequence || request.lifetime_milliseconds) return ERROR_INVALID_DATA;
  // This role came from authority-owned process creation and its Binder
  // registration. Neither the opcode nor a claimed PID grants the role.
  if (!entry.initialized || !entry.system_server || entry.uid != 1000 ||
      request.pid != entry.launch->pid() || request.start_time != entry.start_time) return ERROR_ACCESS_DENIED;
  if (request.flags < static_cast<uint32_t>(UsbObservationKind::Paths) ||
      request.flags > static_cast<uint32_t>(UsbObservationKind::Available)) return ERROR_INVALID_PARAMETER;
  const auto kind = static_cast<UsbObservationKind>(request.flags);
  const bool needs_path = kind == UsbObservationKind::Inspect || kind == UsbObservationKind::Version;
  std::u16string path;
  if (needs_path) {
    wire::Reader reader(payload);
    if (!reader.Read(&path) || path.empty() || !reader.empty()) return ERROR_INVALID_DATA;
  } else if (!payload.empty()) {
    return ERROR_INVALID_DATA;
  }
  query->kind = kind;
  query->path = Wide(path);
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

DWORD Session::ObserveUsb(const Entry& entry, const UsbQuery& query, wire::Reply* reply) try {
  // This worker owns entry until it marks finished; the reaper cannot erase
  // it during this query. No process-map lock is held across synchronous host
  // driver I/O. Such I/O has no hard deadline, but must not hold up the other
  // entries' signal, grant-revocation or shutdown handling.
  const auto authenticate = [&]() -> DWORD {
    if (WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT) return ERROR_OPERATION_ABORTED;
    const DWORD status = entry.peer->Authenticate();
    if (status != ERROR_SUCCESS) return status;
    return WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT ? ERROR_SUCCESS : ERROR_OPERATION_ABORTED;
  };
  DWORD status = authenticate();
  if (status != ERROR_SUCCESS) return status;
  std::vector<std::byte> snapshot;
  status = QueryProtectedUsbObservation(query.kind, query.path, &snapshot);
  if (status != ERROR_SUCCESS) return status;
  status = authenticate();
  if (status != ERROR_SUCCESS) return status;
  if (snapshot.empty() || snapshot.size() > kUsbObservationLimit) return ERROR_BUFFER_OVERFLOW;
  const auto size = static_cast<DWORD>(snapshot.size());
  const Handle section(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, size, nullptr));
  if (!section) return GetLastError();
  void* view = MapViewOfFile(section.get(), FILE_MAP_WRITE, 0, 0, size);
  if (!view) return GetLastError();
  std::memcpy(view, snapshot.data(), size);
  if (!UnmapViewOfFile(view)) return GetLastError();
  HANDLE readonly = nullptr;
  // The only remote capability is read access to this newly-created metadata
  // snapshot. No hub/disk handle or caller-selected handle is ever accepted.
  if (!DuplicateHandle(GetCurrentProcess(), section.get(), entry.launch->process(), &readonly,
      FILE_MAP_READ, FALSE, 0)) return GetLastError();
  status = authenticate();
  if (status != ERROR_SUCCESS) {
    // This numeric value was just created here in this exact retained
    // process, and has not been published to the client. Remove it if the
    // peer disconnected or shutdown began during the handoff.
    HANDLE reclaimed = nullptr;
    if (DuplicateHandle(entry.launch->process(), readonly, GetCurrentProcess(), &reclaimed,
        0, FALSE, DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS)) CloseHandle(reclaimed);
    return status;
  }
  reply->pid = entry.launch->pid();
  reply->start_time = entry.start_time;
  reply->observation_section = reinterpret_cast<uintptr_t>(readonly);
  reply->observation_bytes = size;
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

void Session::Serve(Entry& entry) {
  const Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  DWORD status = event ? ERROR_SUCCESS : GetLastError();
  if (status == ERROR_SUCCESS) {
    OVERLAPPED pending{}; pending.hEvent = event.get();
    if (!ConnectNamedPipe(entry.peer->pipe(), &pending)) {
      status = GetLastError();
      if (status == ERROR_IO_PENDING) { DWORD count = 0; status = WaitIo(entry.peer->pipe(), &pending, stop_, entry.launch->process(), 30000, &count); }
      else if (status == ERROR_PIPE_CONNECTED) status = ERROR_SUCCESS;
    }
  }
  while (status == ERROR_SUCCESS) {
    wire::Request request{};
    status = Transfer(*entry.peer, stop_, &request, 1, false, true);
    if (status == ERROR_SUCCESS) status = Transfer(*entry.peer, stop_, reinterpret_cast<std::byte*>(&request) + 1, sizeof(request) - 1, false);
    if (status != ERROR_SUCCESS) break;
    if (request.payload_bytes > wire::kMaximumPayload) { status = ERROR_INVALID_DATA; break; }
    std::vector<std::byte> payload(request.payload_bytes);
    if (!payload.empty()) status = Transfer(*entry.peer, stop_, payload.data(), request.payload_bytes, false);
    if (status == ERROR_SUCCESS) status = entry.peer->Authenticate();
    if (status != ERROR_SUCCESS) break;
    wire::Reply reply{};
    if (request.operation == wire::Operation::kUsbObservation) {
      UsbQuery query;
      {
        std::lock_guard lock(mutex_);
        reply.status = ValidateUsbObservation(entry, request, payload, &query);
      }
      if (reply.status == ERROR_SUCCESS) reply.status = ObserveUsb(entry, query, &reply);
    } else if (request.operation == wire::Operation::kResolveDesktopProxy) {
      reply.status = ResolveProxy(entry, request, payload, &reply);
    } else if (request.operation == wire::Operation::kArchiveLegacyKeys) {
      reply.status = ArchiveLegacyKeys(entry, request, payload, &reply);
    } else {
      std::lock_guard lock(mutex_);
      reply.status = Dispatch(entry, request, payload, &reply);
    }
    status = Transfer(*entry.peer, stop_, &reply, sizeof(reply), true);
    if (request.operation == wire::Operation::kInitialize && reply.status != ERROR_SUCCESS) break;
  }
  {
    std::lock_guard lock(mutex_);
    const DWORD stopped = TerminateTree(entry, status);
    if (stopped != ERROR_SUCCESS) RecordStartup(root_ + L"\\logs", "runtime.peer-termination", stopped);
    if (stopped != ERROR_SUCCESS || entry.system_server) SetEvent(stop_);
    // These are service-side duplicates of the child's pipe writers. Holding
    // them after exit would keep ProcessBuilder readers from ever seeing EOF.
    for (auto& standard : entry.standard) standard.reset();
  }
  entry.finished.store(true);
}

DWORD Session::TerminateTree(Entry& entry, DWORD code) {
  if (entry.block && std::none_of(processes_.begin(), processes_.end(), [&](const auto& item) {
      return item.second.get() != &entry && item.second->fork_child && item.second->block == entry.block &&
          WaitForSingleObject(item.second->launch->process(), 0) == WAIT_TIMEOUT;
    })) entry.block->Revoke();
  DWORD result = ERROR_SUCCESS;
  for (auto& [id, child] : processes_) {
    if (child->parent != entry.registration || child->fork_child) continue;
    const DWORD status = TerminateTree(*child, code);
    if (status != ERROR_SUCCESS) result = status;
  }
  registration_->Revoke(entry.registration);
  const DWORD stopped = StopRetainedProcess(entry.launch->process(), code, 5000);
  if (stopped != ERROR_SUCCESS) return stopped;
  return result;
}

void Session::Reap() {
  while (WaitForSingleObject(stop_, 100) == WAIT_TIMEOUT) {
    std::vector<std::unique_ptr<Entry>> completed;
    {
      std::lock_guard lock(mutex_);
      for (auto item = compilers_.begin(); item != compilers_.end();) {
        if (item->second.worker->Exited()) item = compilers_.erase(item); else ++item;
      }
      for (auto found = processes_.begin(); found != processes_.end();) {
        Entry& entry = *found->second;
        if (entry.system_server || !entry.finished.load()) { ++found; continue; }
        if (WaitForSingleObject(entry.launch->process(), 0) != WAIT_OBJECT_0) {
          // A completed IPC worker may have reported a termination timeout.
          // Keep its exact process for final teardown and profile-user checks.
          SetEvent(stop_);
          ++found;
          continue;
        }
        DWORD code = ERROR_PROCESS_ABORTED;
        GetExitCodeProcess(entry.launch->process(), &code);
        if (!entry.exit_observed) {
          exits_[entry.registration] = {entry.parent, entry.start_time, entry.launch->pid(), code,
                                       entry.root_app == entry.registration};
        }
        completed.push_back(std::move(found->second));
        found = processes_.erase(found);
      }
      size_t commands = 0;
      for (const auto& [id, exited] : exits_) if (!exited.application) ++commands;
      for (auto found = exits_.begin(); commands > 256 && found != exits_.end();) {
        if (!found->second.application) { found = exits_.erase(found); --commands; }
        else ++found;
      }
      if (application_started_) {
        bool live = false;
        for (const auto& [id, entry] : processes_) {
          if (!entry->system_server && WaitForSingleObject(entry->launch->process(), 0) == WAIT_TIMEOUT) {
            live = true;
            break;
          }
        }
        // A completed protected application session releases the optional
        // authority for the next explicit launch. Never stop another live app
        // or a still-running admitted command to make room for it.
        if (!live && !options_.persistent_device) SetEvent(stop_);
      }
    }
    // The workers and media brokers can finish while acquiring their own
    // locks. Never join or destroy those owners while holding mutex_.
    for (auto& entry : completed) if (entry->worker.joinable()) entry->worker.join();
    completed.clear();
    {
      std::lock_guard lock(mutex_);
      CleanupOwners();
    }
  }
}

DWORD Session::Run(const std::wstring& executable, std::unique_ptr<HostDisk> selected) {
  selected_ = std::move(selected);
  runtime_ = directory_ + L"\\runtime";
  const DWORD job_status = CreateOwnedJob(&system_job_);
  if (job_status != ERROR_SUCCESS) return job_status;
  // A Windows job cannot span sessions. Native Binder runs headless in session
  // zero; system_server and desktop-user helpers retain their selected session.
  const DWORD broker_job_status = CreateOwnedJob(&broker_job_);
  if (broker_job_status != ERROR_SUCCESS) return broker_job_status;
  HANDLE desktop_raw = nullptr;
  startup_stage_ = "runtime.wts-desktop-token";
  if (!WTSQueryUserToken(options_.desktop_session, &desktop_raw)) return GetLastError();
  const Handle desktop(desktop_raw);
  HANDLE retained_desktop = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), desktop.get(), GetCurrentProcess(), &retained_desktop,
      0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  desktop_token_.reset(retained_desktop);
  DWORD status = ProtectedIdentity::Create(executable, options_.desktop_session, &identity_,
                                           &startup_stage_, &cleanup_);
  if (status != ERROR_SUCCESS) return status;
  startup_stage_ = "runtime.files-capability";
  status = container::CapabilitySid(container::kRuntimeFilesCapability, &runtime_capability_);
  if (status != ERROR_SUCCESS) return status;
  std::wstring registration, listeners, media_locator;
  startup_stage_ = "runtime.binder-locators";
  status = BinderAuthorityControl::CreateLocator(&registration);
  if (status == ERROR_SUCCESS) status = BinderAuthorityControl::CreateLocator(&listeners);
  if (status == ERROR_SUCCESS) status = BinderAuthorityControl::CreateLocator(&media_locator);
  if (status == ERROR_SUCCESS) status = BinderListenerFactory::CreateLocator(&binder_data_);
  if (status != ERROR_SUCCESS) return status;
  status = PrepareData(desktop.get(), executable);
  if (status != ERROR_SUCCESS) return status;
  if (options_.persistent_device && !DeleteFileW((data_ + L"\\system\\gesher-device.ready").c_str())) {
    const DWORD error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return error;
  }
  startup_stage_ = "runtime.open-readiness-event";
  if (!options_.ready_event.empty()) {
    ready_.reset(OpenEventW(EVENT_MODIFY_STATE, FALSE, options_.ready_event.c_str()));
    if (!ready_) return GetLastError();
  }
  wchar_t windows[MAX_PATH]{};
  startup_stage_ = "runtime.windows-directory";
  const UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
  if (!length || length >= MAX_PATH) return ERROR_PATH_NOT_FOUND;
  std::vector<std::wstring> base = {
      L"PATH=" + runtime_ + L";" + windows + L"\\System32", L"SystemRoot=" + std::wstring(windows),
      L"WINDIR=" + std::wstring(windows), L"ANDROID_ROOT=" + GuestPath(system_view_),
      L"ANDROID_ART_ROOT=" + GuestPath(runtime_ + L"\\art"), L"ANDROID_I18N_ROOT=" + GuestPath(runtime_ + L"\\i18n"),
      L"ANDROID_TZDATA_ROOT=" + GuestPath(runtime_ + L"\\tzdata"), L"ANDROID_DATA=" + GuestPath(data_),
      L"GESHER_STORAGE_MEDIA_NT_PATH=" + media_nt_root_,
      L"GESHER_LOGS=" + GuestPath(root_ + L"\\logs"), L"GESHER_SHORTCUTS=0",
      L"GESHER_BINDER=protected-" + binder_data_.substr(binder_data_.size() - 32)};
  if (!options_.presentation.display.empty()) base.push_back(L"GESHER_DISPLAY=" +
      std::wstring(options_.presentation.display.begin(), options_.presentation.display.end()));
  if (options_.presentation.surface_trace) base.push_back(L"GESHER_SURFACE_TRACE_INVALIDATION=1");
  if (options_.presentation.window_debug) base.push_back(L"GESHER_WINDOW_DEBUG=1");
  if (portable_) {
    base.push_back(L"GESHER_PORTABLE_CONTEXT=" + portable_->context());
    base.push_back(portable_->accepts_legacy_context() ? L"GESHER_PORTABLE_LEGACY_CONTEXT=1" : L"GESHER_PORTABLE_LEGACY_CONTEXT=0");
  }
  startup_stage_ = "runtime.machine-environment";
  status = AppendWindowsMachineEnvironment(&base);
  if (status != ERROR_SUCCESS) return status;
  if (desktop_resources_) base.push_back(L"GESHER_DESKTOP_RESOURCES=" + desktop_resources_->directory());
  if (documents_drive_) base.push_back(L"GESHER_DOCUMENTS_DRIVE=" + std::wstring(1, documents_drive_));
  PWSTR desktop_profile = nullptr;
  const HRESULT profile_status = SHGetKnownFolderPath(FOLDERID_Profile, KF_FLAG_DONT_VERIFY, desktop.get(), &desktop_profile);
  if (FAILED(profile_status)) return HRESULT_CODE(profile_status);
  base.push_back(L"GESHER_DESKTOP_USER_PROFILE=" + std::wstring(desktop_profile));
  CoTaskMemFree(desktop_profile);
  startup_stage_ = "runtime.private-profile-environment";
  status = identity_->AppendProfileEnvironment(&base);
  if (status != ERROR_SUCCESS) return status;
  for (const auto& value : base) { base_environment_ += value; base_environment_.push_back(L'\0'); }
  const std::wstring environment = Environment(1000, {}, root_ + L"\\tmp\\server");
  const std::wstring broker_environment = Environment(1000,
      {L"GESHER_ANDROID_DATA_HOST_PATH=" + data_}, root_ + L"\\tmp\\server");
  SID_AND_ATTRIBUTES caps[] = {{runtime_capability_.value, SE_GROUP_ENABLED}};
  const SECURITY_CAPABILITIES capabilities{service_profile_->sid.value, caps, 1, 0};
  const std::wstring broker_image = runtime_ + L"\\binderd.exe";
  const std::wstring broker_arguments = L"--gesher-protected-binder " + registration + L" " + listeners + L" " + binder_data_ + L" --desktop-media-authority " + media_locator;
  const AuthorityLaunchSpec broker_spec{broker_image.c_str(), runtime_.c_str(), broker_arguments,
      broker_environment, {}, identity_->sid(), identity_->session(), &cleanup_.profile_error, broker_job_.get()};
  startup_stage_ = "runtime.create-binder-broker";
  // Only this trusted native broker owns network sockets. Guest AppContainers
  // retain custom grant SIDs only: they cannot bypass per-request authorization
  // through native Winsock, and no profile gets a loopback exemption.
  status = AuthorityLaunch::CreatePrivateBroker(*identity_, broker_spec, &broker_, &launch_stage_);
  if (status != ERROR_SUCCESS) return status;
  PSID packages[] = {service_profile_->sid.value};
  startup_stage_ = "runtime.binder-listener-factory";
  status = BinderListenerFactory::Create(*broker_, binder_data_, packages, &factory_);
  if (status != ERROR_SUCCESS) return status;
  startup_stage_ = "runtime.binder-authority-connect";
  status = BinderAuthorityControl::Connect(*broker_, registration, listeners, stop_, &registration_,
                                            &listeners_, &broker_exit_, media_locator, &media_control_);
  if (status != ERROR_SUCCESS) return status;
  status = RecoverRevocations();
  if (status != ERROR_SUCCESS) return status;
  listener_worker_ = std::thread([this] { listeners_->ServeListeners(*factory_); SetEvent(stop_); });
  media_worker_ = std::thread([this] {
    media_control_->ServeDesktopMedia([this](const auto& request, HANDLE broker, HANDLE* process) {
      return LaunchDesktopMedia(request, broker, process);
    }, [this](const auto& request,HANDLE broker,uint32_t* seals) -> DWORD {
      if (!request.data_handle || request.policy_handle || request.controls_handle || request.info_only ||
          request.owner || request.label_chars || request.stream || request.acquired ||
          !std::all_of(request.label.begin(),request.label.end(),[](auto c){return c==0;}) ||
          !std::all_of(request.package_sid.begin(),request.package_sid.end(),[](auto c){return c==0;}) ||
          request.endpoint.family || request.endpoint.port || request.endpoint.scope || request.endpoint.reserved ||
          !std::all_of(std::begin(request.endpoint.address),std::end(request.endpoint.address),[](auto c){return c==0;}))
        return ERROR_INVALID_PARAMETER;
      return InspectBrokerFileSeals(broker,request.data_handle,desktop_token_.get(),seals);
    });
    SetEvent(stop_);
  });
  const std::wstring manager_image = runtime_ + L"\\servicemanager.exe";
  const std::wstring manager_arguments = L"--gesher-protected-services " + binder_data_ + L" " +
      std::to_wstring(GetCurrentProcessId()) + L" " + std::to_wstring(options_.desktop_session) + L" " + desktop_sid_;
  const AuthorityLaunchSpec manager_spec{manager_image.c_str(), runtime_.c_str(), manager_arguments,
      environment, capabilities, identity_->sid(), identity_->session(), &cleanup_.profile_error, system_job_.get(),
      identity_->session_objects(), identity_->app_container_objects(), service_profile_->package_objects.get()};
  startup_stage_ = "runtime.create-service-manager";
  status = AuthorityLaunch::Create(identity_->token(), manager_spec, &manager_, &launch_stage_);
  if (status == ERROR_SUCCESS) {
    startup_stage_ = "runtime.pin-manager-package-namespace";
    launch_stage_ = "launch.pin-profile-package-namespace";
    status = service_profile_->PinPackageObjects(*manager_);
  }
  if (status != ERROR_SUCCESS) return status;
  startup_stage_ = "runtime.register-service-manager";
  launch_stage_ = "launch.register-binder-peer";
  status = registration_->Register(1, 1000, binder::PeerRole::kContextManager, *manager_);
  if (status != ERROR_SUCCESS) return status;
  startup_stage_ = "runtime.resume-service-manager";
  launch_stage_ = "launch.resume-guest-thread";
  status = manager_->Resume();
  if (status != ERROR_SUCCESS) return status;
  auto system = std::make_unique<Entry>();
  system->registration = 2;
  system->uid = 1000;
  system->system_server = true;
  system->profile = service_profile_;
  startup_stage_ = "runtime.server-logs";
  status = MakeLogs(*system);
  if (status != ERROR_SUCCESS) return status;
  std::vector<std::wstring> server_environment;
  if (desktop_resources_ && desktop_resources_->StageMicrog(stage_))
    server_environment.push_back(L"GESHER_MICROG_INPUT=" + GuestPath(stage_));
  Entry* server = nullptr;
  const std::wstring arguments = VmOptions() + L" -Xusejit:false com.gesher.server.SystemServer " +
      (options_.persistent_device ? L"--persistent --protected-launch" :
          L"--launch-initial-apk " + Quote(GuestPath(staged_path_)));
  {
    std::lock_guard lock(mutex_);
    startup_stage_ = "runtime.create-system-server";
    status = StartEntry(std::move(system), runtime_ + L"\\dalvikvm.exe", arguments,
                        std::move(server_environment), &server, &launch_stage_);
  }
  if (status != ERROR_SUCCESS) return status;
  if (options_.persistent_device) {
    status = PublishDesktopState(*server);
    if (status != ERROR_SUCCESS) return status;
  }
  RecordStartup(directory_, "runtime.system-server-created", ERROR_SUCCESS);
  startup_stage_ = "runtime.guest-lifetime";
  reaper_worker_ = std::thread([this] { Reap(); });
  if (options_.persistent_device) {
    const ULONGLONG deadline = GetTickCount64() + 90000;
    const std::string expected = std::to_string(server->launch->pid());
    const std::wstring ready_path = data_ + L"\\system\\gesher-device.ready";
    bool found = false;
    while (GetTickCount64() < deadline && WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT &&
        WaitForSingleObject(server->launch->process(), 0) == WAIT_TIMEOUT) {
      const Handle ready(CreateFileW(ready_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
          nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
      if (ready.get() != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info{}; char text[32]{}; DWORD count = 0;
        if (GetFileInformationByHandle(ready.get(), &info) && !(info.dwFileAttributes &
            (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
            ReadFile(ready.get(), text, sizeof(text) - 1, &count, nullptr) &&
            std::string(text, count) == expected) { found = true; break; }
      }
      Sleep(25);
    }
    if (!found) {
      if (WaitForSingleObject(server->launch->process(), 0) == WAIT_OBJECT_0) {
        // Exit-code diagnostics must not change early-exit classification if
        // querying the optional detail fails.
        system_server_exit_ = ExitCodeIfEnded(server->launch->process());
        startup_stage_ = "runtime.system-server-exited-before-ready";
        return ERROR_PROCESS_ABORTED;
      }
      if (WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT) return ERROR_CANCELLED;
      return ERROR_TIMEOUT;
    }
    status = desktop_ready_file_.Remember(ready_path);
    if (status != ERROR_SUCCESS) return status;
    desktop_booted_.store(true);
    SetEvent(desktop_ready_.get());
  }
  const HANDLE waits[] = {stop_, server->launch->process(), manager_->process(), broker_->process(), options_.service_stop};
  TOKEN_STATISTICS logon{}; DWORD bytes = 0;
  if (!GetTokenInformation(desktop.get(), TokenStatistics, &logon, sizeof(logon), &bytes)) return GetLastError();
  for (;;) {
    const DWORD waited = WaitForMultipleObjects(options_.service_stop ? 5 : 4, waits, FALSE, 1000);
    if (waited == WAIT_OBJECT_0 || (options_.service_stop && waited == WAIT_OBJECT_0 + 4)) return ERROR_SUCCESS;
    if (waited != WAIT_TIMEOUT) return waited == WAIT_FAILED ? GetLastError() : ERROR_PROCESS_ABORTED;
    HANDLE current_raw = nullptr;
    if (!WTSQueryUserToken(options_.desktop_session, &current_raw)) return ERROR_SUCCESS;
    Handle current(current_raw); TOKEN_STATISTICS current_logon{};
    alignas(TOKEN_USER) BYTE current_user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    if (!GetTokenInformation(current_raw, TokenStatistics, &current_logon, sizeof(current_logon), &bytes) ||
        !GetTokenInformation(current_raw, TokenUser, current_user, sizeof(current_user), &bytes)) return GetLastError();
    if (current_logon.AuthenticationId.LowPart != logon.AuthenticationId.LowPart ||
        current_logon.AuthenticationId.HighPart != logon.AuthenticationId.HighPart ||
        SidText(reinterpret_cast<TOKEN_USER*>(current_user)->User.Sid) != desktop_sid_) return ERROR_SUCCESS;
  }
}


DWORD Session::PublishDesktopState(const Entry& server) {
  const std::wstring name = L"protected-" + binder_data_.substr(binder_data_.size() - 32);
  std::string narrow_name;
  for (wchar_t c : name) narrow_name.push_back(static_cast<char>(c));
  std::string text = "device=" + narrow_name + "\nprotected_binder=true\n";
  const auto append = [&](const char* key, HANDLE process, DWORD pid) {
    text += std::string(key) + "=" + std::to_string(pid) + "\n" + key + ".start=" +
        std::to_string(CreationTime(process)) + "\n";
  };
  append("binderd", broker_->process(), broker_->pid());
  append("servicemanager", manager_->process(), manager_->pid());
  append("system_server", server.launch->process(), server.launch->pid());
  const std::wstring directory = data_ + L"\\system";
  if (!CreateDirectoryW(directory.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return GetLastError();
  const std::wstring temporary = directory + L"\\gesher-device.native.tmp";
  const std::wstring target = directory + L"\\gesher-device";
  {
    Handle file(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD written = 0;
    if (!WriteFile(file.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr)) return GetLastError();
    if (written != text.size()) return ERROR_WRITE_FAULT;
    if (!FlushFileBuffers(file.get())) return GetLastError();
  }
  if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    return GetLastError();
  return desktop_state_file_.Remember(target);
}

// Fixed desktop operation: no caller-selected command, path or inherited private
// handles. Per-user program files run only with that user's restricted WTS token.
DWORD Session::OpenControlPanel() try {
  for (auto at = control_panels_.begin(); at != control_panels_.end();) {
    if (WaitForSingleObject((*at)->process(), 0) == WAIT_OBJECT_0) at = control_panels_.erase(at);
    else ++at;
  }
  // A fresh invocation activates an already hidden/minimized panel through
  // its ordinary desktop singleton protocol, as a desktop shortcut does.
  if (control_panels_.size() >= 8) return ERROR_NOT_ENOUGH_QUOTA;
  std::wstring installed;
  if (!ImpersonateLoggedOnUser(desktop_token_.get())) return GetLastError();
  HKEY user = nullptr;
  if (RegOpenCurrentUser(KEY_READ, &user) == ERROR_SUCCESS) {
    wchar_t value[32768]{}; DWORD bytes = sizeof(value);
    if (RegGetValueW(user, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{6A1F3C2E-5B7D-4E8A-9C0F-1D2E3F4A5B6C}_is1",
        L"InstallLocation", RRF_RT_REG_SZ, nullptr, value, &bytes) == ERROR_SUCCESS) installed = value;
    RegCloseKey(user);
  }
  if (!RevertToSelf()) std::abort();
  if (installed.empty()) {
    PWSTR local = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, desktop_token_.get(), &local);
    if (FAILED(hr)) return HRESULT_CODE(hr);
    installed = std::wstring(local) + L"\\Programs\\Gesher"; CoTaskMemFree(local);
  }
  const auto script = installed + L"\\gesher-control-panel.ps1";
  if (GetFileAttributesW(script.c_str()) == INVALID_FILE_ATTRIBUTES) return ERROR_FILE_NOT_FOUND;
  wchar_t windows[MAX_PATH]{}; if (!GetWindowsDirectoryW(windows, MAX_PATH)) return GetLastError();
  const auto image = std::wstring(windows) + L"\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
  void* raw = nullptr;
  if (!CreateEnvironmentBlock(&raw, desktop_token_.get(), FALSE)) return GetLastError();
  std::wstring environment;
  for (const wchar_t* at = static_cast<wchar_t*>(raw); *at; at += std::wcslen(at) + 1) {
    const std::wstring item(at);
    if (Same(item.substr(0, item.find(L'=')), L"GESHER_PROFILE")) continue;
    environment += item; environment.push_back(L'\0');
  }
  DestroyEnvironmentBlock(raw);
  if (!options_.desktop_profile.empty()) { environment += L"GESHER_PROFILE=" + options_.desktop_profile; environment.push_back(L'\0'); }
  environment.push_back(L'\0');
  PSID sid = nullptr; if (!ConvertStringSidToSidW(desktop_sid_.c_str(), &sid)) return GetLastError();
  LocalMemory own_sid(sid);
  const auto arguments = L"-NoProfile -ExecutionPolicy Bypass -File " + Quote(script);
  AuthorityLaunchSpec spec{image.c_str(), installed.c_str(), arguments, environment, {}, sid,
      options_.desktop_session, &cleanup_.profile_error, system_job_.get()};
  std::unique_ptr<AuthorityLaunch> child;
  DWORD status = AuthorityLaunch::CreateDesktop(desktop_token_.get(), spec, &child, nullptr, true);
  if (status == ERROR_SUCCESS) status = child->Resume();
  if (status == ERROR_SUCCESS) control_panels_.push_back(std::move(child));
  return status;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

// The user's NFC reader markings ("+NAME"/"-NAME" lines; nfc_session.h) from
// the desktop resources snapshot the private system server reads for
// android.hardware.nfc, joined with '|' into the NFC host's one argument
// (docs/decisions/0099-nfc-reader-mode-over-pcsc.md). No snapshot, no file or
// anything unreadable: no markings, so no reader counts as NFC.
static std::wstring NfcReaderMarkings(const std::wstring& directory) {
  constexpr DWORD kMaxBytes = 4096;  // nfc_session.h's kMaxMarkingsText
  if (directory.empty()) return {};
  const HANDLE file = CreateFileW((directory + L"\\nfc-readers").c_str(), GENERIC_READ,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) return {};
  std::string bytes(kMaxBytes + 1, '\0');
  DWORD read = 0;
  const BOOL ok = GetFileType(file) == FILE_TYPE_DISK &&
      ReadFile(file, bytes.data(), kMaxBytes + 1, &read, nullptr);
  CloseHandle(file);
  if (!ok || read == 0 || read > kMaxBytes) return {};
  const int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(read), nullptr, 0);
  if (chars <= 0) return {};
  std::wstring text(static_cast<size_t>(chars), L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(read), text.data(), chars);
  std::wstring label;
  for (wchar_t ch : text) {
    if (ch == L'\r' || ch == 0xFEFF) continue;
    if (ch == L'\n') ch = L'|';
    if (ch < 32 || ch == 127) return {};
    label.push_back(ch);
  }
  return label;
}

DWORD Session::LaunchDesktopMedia(const binder::desktop_media_wire::Request& request, HANDLE broker, HANDLE* process) try {
  namespace media = binder::desktop_media_wire;
  if (request.kind == media::Kind::kRedeemFilesystemHandle) {
    if (!process || *process || !request.data_handle || !request.policy_handle || request.controls_handle ||
        request.info_only || request.owner || request.label_chars || request.stream || request.acquired)
      return ERROR_INVALID_PARAMETER;
    HANDLE captured = nullptr;
    if (!DuplicateHandle(broker, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(request.data_handle)),
        GetCurrentProcess(), &captured, SYNCHRONIZE, FALSE, 0)) return GetLastError();
    Handle candidate(captured);
    using Compare = BOOL (WINAPI*)(HANDLE, HANDLE);
    const auto compare = reinterpret_cast<Compare>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles"));
    if (!compare) return ERROR_PROC_NOT_FOUND;
    const AuthorityLaunch* helper = nullptr;
    for (const auto& entry : media_processes_) if (filesystem_helpers_.contains(entry.get()) &&
        compare(entry->process(), captured)) { helper = entry.get(); break; }
    if (!helper || WaitForSingleObject(helper->process(), 0) != WAIT_TIMEOUT) return ERROR_ACCESS_DENIED;
    HANDLE local = nullptr;
    if (!DuplicateHandle(helper->process(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(request.policy_handle)),
        GetCurrentProcess(), &local, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
    Handle file(local);
    // The helper never receives any private process authority. Even a forged
    // numeric offer cannot export a helper process, thread, token, pipe or key.
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(local) != FILE_TYPE_DISK || !GetFileInformationByHandle(local, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_INVALID_HANDLE;
    using Query = NTSTATUS (NTAPI*)(HANDLE, OBJECT_INFORMATION_CLASS, PVOID, ULONG, PULONG);
    auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
    PUBLIC_OBJECT_BASIC_INFORMATION basic{}; ULONG bytes = 0;
    if (!query || query(local, ObjectBasicInformation, &basic, sizeof(basic), &bytes) < 0) return ERROR_INVALID_HANDLE;
    constexpr DWORD allowed = FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | DELETE;
    const DWORD access = basic.GrantedAccess & allowed;
    if (!access) return ERROR_ACCESS_DENIED;
    return DuplicateHandle(GetCurrentProcess(), local, broker, process, access, FALSE, 0) ? ERROR_SUCCESS : GetLastError();
  }
  if (request.kind == media::Kind::kNetworkEndpoint) {
    if (!process || *process || request.stream > 1 || request.acquired > 1 || request.info_only ||
        request.data_handle || request.policy_handle || request.controls_handle || request.owner || request.label_chars ||
        !std::all_of(request.label.begin(), request.label.end(), [](auto c) { return c == 0; })) return ERROR_INVALID_DATA;
    PSID package = const_cast<uint8_t*>(request.package_sid.data());
    if (!IsValidSid(package) || GetLengthSid(package) > request.package_sid.size()) return ERROR_INVALID_SID;
    return NativeNetworkPolicy::OwnEndpoint(package, request.endpoint, request.stream != 0, request.acquired != 0);
  }
  if (!process || *process || request.info_only > 1 || request.label_chars > request.label.size() ||
      (request.kind != media::Kind::kCamera && request.kind != media::Kind::kCapture && request.kind != media::Kind::kRender &&
       request.kind != media::Kind::kFilesystem && request.kind != media::Kind::kNfc) ||
      !request.data_handle || !request.policy_handle)
    return ERROR_INVALID_PARAMETER;
  std::wstring label;
  if (request.kind == media::Kind::kNfc) {
    // The NFC host serves only the user's marked readers; the broker names
    // none, and no volume controls apply. info_only is the system server's
    // reader count, answered with a number only. A session's owner is the
    // process binderd authenticated, whose window must be in the foreground.
    if ((request.info_only ? request.owner != 0 : request.owner == 0) ||
        request.label_chars || request.controls_handle)
      return ERROR_INVALID_PARAMETER;
    label = NfcReaderMarkings(desktop_resources_ ? desktop_resources_->directory() : std::wstring());
  }
  for (size_t i = 0; i < request.label_chars; ++i) {
    const auto ch = request.label[i];
    if (ch < 32 || ch == 127) return ERROR_INVALID_PARAMETER;
    label.push_back(static_cast<wchar_t>(ch));
  }
  std::array<Handle, 3> channels;
  const uint64_t values[] = {request.data_handle, request.policy_handle, request.controls_handle};
  for (size_t i = 0; i < channels.size(); ++i) {
    HANDLE raw = nullptr;
    if (!values[i] && i == 2) {
      raw = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
      if (raw == INVALID_HANDLE_VALUE) return GetLastError();
    } else if (!values[i] || !DuplicateHandle(broker, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(values[i])),
        GetCurrentProcess(), &raw, i == 2 ? SECTION_MAP_READ : 0, FALSE, i == 2 ? 0 : DUPLICATE_SAME_ACCESS)) return GetLastError();
    channels[i].reset(raw);
    if (i < 2 && GetFileType(raw) != FILE_TYPE_PIPE) return ERROR_INVALID_HANDLE;
    if (i == 2 && values[i]) {
      void* mapped = MapViewOfFile(raw, FILE_MAP_READ, 0, 0, 1);
      if (!mapped) return ERROR_INVALID_HANDLE;
      UnmapViewOfFile(mapped);
    }
  }
  for (auto it = media_processes_.begin(); it != media_processes_.end();) {
    if (WaitForSingleObject((*it)->process(), 0) == WAIT_OBJECT_0) {
      filesystem_helpers_.erase(it->get()); it = media_processes_.erase(it);
    }
    else ++it;
  }
  if (media_processes_.size() >= 128) return ERROR_NOT_ENOUGH_QUOTA;
  PSID desktop_sid = nullptr;
  if (!ConvertStringSidToSidW(desktop_sid_.c_str(), &desktop_sid)) return GetLastError();
  LocalMemory own_sid(desktop_sid);
  wchar_t windows[MAX_PATH]{};
  if (!GetWindowsDirectoryW(windows, MAX_PATH)) return GetLastError();
  // A closed native helper receives no private runtime environment or guest
  // process handles. Its only authority consists of these media channels.
  std::wstring environment = L"PATH=" + runtime_ + L";" + windows + L"\\System32";
  environment.push_back(L'\0'); environment += L"SystemRoot=" + std::wstring(windows);
  environment.push_back(L'\0'); environment.push_back(L'\0');
  const auto image = runtime_ + (request.kind == media::Kind::kFilesystem ? L"\\gesher-filesystem-host.exe" : L"\\gesher-media-host.exe");
  const auto arguments = request.kind == media::Kind::kFilesystem ? std::wstring() :
      std::to_wstring(static_cast<uint32_t>(request.kind)) + L" " +
      std::to_wstring(request.info_only) + L" " + std::to_wstring(request.owner) + L" " + Quote(label);
  AuthorityLaunchSpec spec{image.c_str(), runtime_.c_str(), arguments, environment, {}, desktop_sid,
      options_.desktop_session, &cleanup_.profile_error, system_job_.get()};
  for (size_t i = 0; i < channels.size(); ++i) spec.standard_handles[i] = channels[i].get();
  std::unique_ptr<AuthorityLaunch> child;
  // These closed native Windows helpers run as the ordinary desktop user.
  // Their own runtime-created objects need that user's normal DACL, as for
  // the other desktop helpers; no private process/token authority is granted.
  DWORD status = AuthorityLaunch::CreateDesktop(desktop_token_.get(), spec, &child, nullptr, true);
  if (status != ERROR_SUCCESS) return status;
  status = child->Resume();
  if (status != ERROR_SUCCESS) return status;
  // The broker can observe only the helper's lifetime, never duplicate from it.
  if (!DuplicateHandle(GetCurrentProcess(), child->process(), broker, process, SYNCHRONIZE, FALSE, 0)) return GetLastError();
  if (request.kind == media::Kind::kFilesystem) filesystem_helpers_.insert(child.get());
  media_processes_.push_back(std::move(child));
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

DWORD Session::ExecuteOperator(const PrivateDeviceRequest& request, HANDLE caller_token,
    HANDLE caller_process, PrivateDeviceReply* reply, const char** operation_stage) try {
  const auto phase = [operation_stage](const char* name) { if (operation_stage) *operation_stage = name; };
  phase("operator.arguments");
  if (!reply || !caller_token || !caller_process || !options_.persistent_device ||
      !desktop_booted_.load() || !private_device_wire::Valid(request.operation, request.arguments.size()))
    return ERROR_INVALID_PARAMETER;
  if (WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT) return ERROR_OPERATION_ABORTED;
  if (request.operation == PrivateDeviceOperation::kEnsureDevice || request.operation == PrivateDeviceOperation::kStatus) {
    reply->output = "ready\n"; return ERROR_SUCCESS;
  }
  if (request.operation == PrivateDeviceOperation::kShutdown) { SetEvent(stop_); return ERROR_SUCCESS; }
  std::vector<std::wstring> arguments;
  for (const auto& value : request.arguments) arguments.emplace_back(value.begin(), value.end());
  std::array<BYTE, 16> nonce{};
  if (BCryptGenRandom(nullptr, nonce.data(), static_cast<ULONG>(nonce.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
    return ERROR_GEN_FAILURE;
  constexpr wchar_t digits[] = L"0123456789abcdef";
  std::wstring operation_id;
  for (BYTE byte : nonce) { operation_id.push_back(digits[byte >> 4]); operation_id.push_back(digits[byte & 15]); }
  const std::wstring work = stage_ + L"\\operator-" + operation_id;
  phase("operator.work-directory");
  DWORD status = PrivateDirectory(work, identity_->sid());
  if (status != ERROR_SUCCESS) return status;
  // Delete only the bounded inventory this operation creates. Ancestor pins
  // deny renaming/replacement while file paths are used; DeleteFile and
  // RemoveDirectory remove links themselves and never traverse unknown trees.
  // Durable installer/maintenance recovery journals live outside this stage.
  struct StageCleanup {
    std::vector<std::pair<std::wstring, Handle>> directories;
    std::vector<std::wstring> files;
    DWORD Pin(const std::wstring& path) {
      Handle pin(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
          nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
      if (pin.get() == INVALID_HANDLE_VALUE) return GetLastError();
      BY_HANDLE_FILE_INFORMATION info{};
      if (!GetFileInformationByHandle(pin.get(), &info)) return GetLastError();
      if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return ERROR_ACCESS_DENIED;
      directories.emplace_back(path, std::move(pin)); return ERROR_SUCCESS;
    }
    ~StageCleanup() {
      const ULONGLONG deadline = GetTickCount64() + 2000;
      const auto retire = [deadline](const std::wstring& path, bool directory) {
        const auto native_path = L"\\\\?\\" + path;
        for (;;) {
          if (directory ? RemoveDirectoryW(native_path.c_str()) : DeleteFileW(native_path.c_str())) return;
          const DWORD error = GetLastError();
          if ((error != ERROR_SHARING_VIOLATION && error != ERROR_DIR_NOT_EMPTY && error != ERROR_ACCESS_DENIED) ||
              GetTickCount64() >= deadline) return;
          // The process reaper may still own the exited operator's stdout.
          Sleep(20);
        }
      };
      for (auto it = files.rbegin(); it != files.rend(); ++it) retire(*it, false);
      for (auto it = directories.rbegin(); it != directories.rend(); ++it) {
        it->second.reset(); retire(it->first, true);
      }
    }
  } stage_cleanup;
  phase("operator.pin-work-directory");
  status = stage_cleanup.Pin(work);
  if (status != ERROR_SUCCESS) return status;
  // PrivateDirectory validates its trustees but does not grant runtime_user.
  // A lowbox needs both its underlying private account and package SID to
  // access newly created files; a package-only grant fails the user check.
  phase("operator.grant-work-account");
  status = container::Grant(work, identity_->sid(), FILE_ALL_ACCESS, true);
  if (status != ERROR_SUCCESS) return status;
  phase("operator.grant-work-directory");
  status = container::Grant(work, service_profile_->sid.value, FILE_ALL_ACCESS, true);
  if (status != ERROR_SUCCESS) return status;
  std::vector<Handle> inputs;
  const bool launch_archive = request.operation == PrivateDeviceOperation::kLaunch &&
      !arguments.empty() && LocalPath(arguments.front());
  if (request.operation == PrivateDeviceOperation::kInstall || launch_archive) {
    bool confirmed = false, shortcut = false;
    size_t files = 0, staged_files = 0;
    for (size_t i = 0; i < (launch_archive ? size_t{1} : arguments.size()); ++i) {
      if (arguments[i] == L"--confirmed") {
        if (confirmed || i + 3 >= arguments.size() || !PackageName(arguments[i + 1]) ||
            arguments[i + 2].empty() || !HexDigest(arguments[i + 3])) return ERROR_INVALID_PARAMETER;
        for (wchar_t digit : arguments[i + 2]) if (digit < L'0' || digit > L'9') return ERROR_INVALID_PARAMETER;
        confirmed = true; i += 3; continue;
      }
      if (arguments[i] == L"--desktop-shortcut") {
        if (shortcut) return ERROR_INVALID_PARAMETER;
        shortcut = true; continue;
      }
      if (++files > 128) return ERROR_INVALID_PARAMETER;
      if (!LocalPath(arguments[i])) return ERROR_INVALID_NAME;
      std::vector<std::wstring> sources{arguments[i]};
      const bool confirmed_inputs = std::find(arguments.begin(), arguments.end(), L"--confirmed") != arguments.end();
      if (confirmed_inputs) {
        phase("operator.enumerate-confirmed-inputs");
        if (!ImpersonateLoggedOnUser(caller_token)) return GetLastError();
        std::vector<std::wstring> companions;
        const DWORD listed = ConfirmedInstallCompanions(arguments[i], &companions);
        if (!RevertToSelf()) std::abort();
        if (listed != ERROR_SUCCESS) return listed;
        sources.insert(sources.end(), companions.begin(), companions.end());
      }
      const std::wstring slot = work + L"\\" + std::to_wstring(i);
      phase("operator.input-slot");
      status = PrivateDirectory(slot, identity_->sid());
      if (status == ERROR_SUCCESS) status = stage_cleanup.Pin(slot);
      if (status == ERROR_SUCCESS) status = container::Grant(slot, identity_->sid(), FILE_ALL_ACCESS, true);
      if (status == ERROR_SUCCESS) status = container::Grant(slot, service_profile_->sid.value, FILE_ALL_ACCESS, true);
      if (status != ERROR_SUCCESS) return status;
      const auto stage_input = [&](const std::wstring& source_path) -> DWORD {
        // The caller's token opens the chosen input. No service privilege is used
        // to read an arbitrary path, and the retained source excludes changes.
        phase("operator.input-impersonation");
        if (!ImpersonateLoggedOnUser(caller_token)) return GetLastError();
        phase("operator.open-input");
        const auto source_name = L"\\\\?\\" + source_path;
        HANDLE source = CreateFileW(source_name.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        DWORD error = source == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
        if (!RevertToSelf()) std::abort();
        Handle input(source);
        if (error != ERROR_SUCCESS) return error;
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(source, &info) || (info.dwFileAttributes &
            (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || info.nFileSizeHigh != 0)
          return ERROR_ACCESS_DENIED;
        const auto leaf = source_path.substr(source_path.find_last_of(L'\\') + 1);
        const std::wstring staged = slot + L"\\" + leaf;
        const std::wstring staged_native = L"\\\\?\\" + staged;
        stage_cleanup.files.push_back(staged);
        phase("operator.stage-input");
        Handle output(CreateFileW(staged_native.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL, nullptr));
        if (output.get() == INVALID_HANDLE_VALUE) return GetLastError();
        std::array<BYTE, 65536> bytes{};
        for (;;) {
          DWORD count = 0, written = 0;
          if (!ReadFile(source, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr)) return GetLastError();
          if (!count) break;
          if (!WriteFile(output.get(), bytes.data(), count, &written, nullptr)) return GetLastError();
          if (written != count) return ERROR_WRITE_FAULT;
        }
        if (!FlushFileBuffers(output.get())) return GetLastError();
        output.reset();
        Handle pin(CreateFileW(staged_native.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (pin.get() == INVALID_HANDLE_VALUE) return GetLastError();
        inputs.push_back(std::move(pin));
        return ERROR_SUCCESS;
      };
      for (const auto& source_path : sources) {
        if (++staged_files > 256) return ERROR_TOO_MANY_NAMES;
        status = stage_input(source_path);
        if (status != ERROR_SUCCESS) return status;
      }
      const auto leaf = arguments[i].substr(arguments[i].find_last_of(L'\\') + 1);
      arguments[i] = GuestPath(slot + L"\\" + leaf);
    }
    if (!files) return ERROR_INVALID_PARAMETER;
  }
  Handle output;
  const bool backup = request.operation == PrivateDeviceOperation::kBackup;
  if (backup) {
    if (!LocalPath(arguments[1])) return ERROR_INVALID_NAME;
    if (!ImpersonateLoggedOnUser(caller_token)) return GetLastError();
    output.reset(CreateFileW(arguments[1].c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    const DWORD error = output.get() == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    if (!RevertToSelf()) std::abort();
    if (error != ERROR_SUCCESS) return error;
    // The private operator receives only this already-open destination through
    // stdout. It never receives permission to traverse the user's directories.
    arguments.resize(1);
  } else {
    stage_cleanup.files.push_back(work + L"\\result.txt");
    phase("operator.output-file");
    output.reset(CreateFileW((work + L"\\result.txt").c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (output.get() == INVALID_HANDLE_VALUE) return GetLastError();
  }
  struct BackupRollback {
    HANDLE file; bool active; bool committed = false;
    ~BackupRollback() {
      if (active && !committed) {
        FILE_DISPOSITION_INFO erase{TRUE};
        SetFileInformationByHandle(file, FileDispositionInfo, &erase, sizeof(erase));
      }
    }
  } backup_transaction{output.get(), backup};
  HANDLE stdout_copy = nullptr;
  phase("operator.stdout-handoff");
  if (!DuplicateHandle(GetCurrentProcess(), output.get(), GetCurrentProcess(), &stdout_copy,
      FILE_WRITE_DATA | SYNCHRONIZE, FALSE, 0)) return GetLastError();
  Handle delivered_stdout(stdout_copy);
  Entry* operator_entry = nullptr;
  uint64_t operator_registration = 0;
  Handle process;
  {
    std::lock_guard lock(mutex_);
    auto entry = std::make_unique<Entry>();
    entry->uid = 2000; entry->operator_process = true;
    entry->registration = next_id_++;
    entry->package = L"operator"; entry->installation = std::to_wstring(entry->registration);
    entry->profile = service_profile_;
    phase("operator.logs");
    status = MakeLogs(*entry);
    if (status != ERROR_SUCCESS) return status;
    entry->standard[1] = std::move(delivered_stdout);
    std::wstring command = VmOptions() + L" -Xusejit:false com.gesher.server.PrivateDeviceOperator " +
        std::to_wstring(static_cast<uint32_t>(request.operation));
    for (const auto& argument : arguments) command += L" " + Quote(argument);
    if (command.size() >= 30000) return ERROR_BUFFER_OVERFLOW;
    phase("operator.create-process");
    status = StartEntry(std::move(entry), runtime_ + L"\\dalvikvm.exe", command, {}, &operator_entry, operation_stage);
    if (status != ERROR_SUCCESS) return status;
    operator_registration = operator_entry->registration;
    HANDLE raw = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), operator_entry->launch->process(), GetCurrentProcess(), &raw,
        SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, 0)) return GetLastError();
    process.reset(raw);
  }
  const HANDLE waits[] = {stop_, options_.service_stop, caller_process, process.get()};
  // An explicit launch --wait is owned by the retained operator/client handles;
  // application lifetime has no arbitrary wall-clock deadline.
  phase("operator.wait-process");
  const DWORD wait = WaitForMultipleObjects(4, waits, FALSE, INFINITE);
  if (wait != WAIT_OBJECT_0 + 3) {
    const DWORD wait_error = wait == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
    phase(wait == WAIT_OBJECT_0 ? "operator.session-stopped" :
        wait == WAIT_OBJECT_0 + 1 ? "operator.service-stopped" :
        wait == WAIT_OBJECT_0 + 2 ? "operator.caller-exited" : "operator.wait-failed");
    if (wait == WAIT_FAILED) {
      constexpr const char* failed[] = {"operator.wait-session-handle", "operator.wait-service-handle",
          "operator.wait-caller-handle", "operator.wait-process-handle"};
      for (size_t i = 0; i < std::size(waits); ++i) {
        if (WaitForSingleObject(waits[i], 0) == WAIT_FAILED) { phase(failed[i]); break; }
      }
    }
    const DWORD stopped = StopRetainedProcess(process.get(), ERROR_CANCELLED, 5000);
    if (stopped != ERROR_SUCCESS) { SetEvent(stop_); return stopped; }
    return wait == WAIT_FAILED ? wait_error : wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_CANCELLED;
  }
  phase("operator.process-result");
  DWORD code = ERROR_PROCESS_ABORTED;
  if (!GetExitCodeProcess(process.get(), &code)) return GetLastError();
  {
    std::lock_guard lock(mutex_);
    const auto found = processes_.find(operator_registration);
    // The completed operator's retained authority-side stdout duplicate must
    // close before the output and its private transaction directory can retire.
    if (found != processes_.end()) found->second->standard[1].reset();
  }
  if (!FlushFileBuffers(output.get())) return GetLastError();
  if (!backup) {
    LARGE_INTEGER size{}, zero{};
    if (!GetFileSizeEx(output.get(), &size)) return GetLastError();
    if (size.QuadPart < 0 || size.QuadPart > static_cast<LONGLONG>(kPrivateDeviceMaximumOutputBytes))
      return ERROR_BUFFER_OVERFLOW;
    if (!SetFilePointerEx(output.get(), zero, nullptr, FILE_BEGIN)) return GetLastError();
    reply->output.resize(static_cast<size_t>(size.QuadPart));
    DWORD count = 0;
    if (size.QuadPart && (!ReadFile(output.get(), reply->output.data(), static_cast<DWORD>(reply->output.size()),
        &count, nullptr) || count != reply->output.size())) return ERROR_READ_FAULT;
  }
  backup_transaction.committed = code == ERROR_SUCCESS;
  return code;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

// Child-command handling and elevated selection are below. All command requests
// are evaluated under the same session mutex as application registration.

bool NullObject(HANDLE handle) {
  using Query = NTSTATUS (NTAPI*)(HANDLE, OBJECT_INFORMATION_CLASS, PVOID, ULONG, PULONG);
  auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  if (!query) return false;
  alignas(UNICODE_STRING) BYTE buffer[1024]{};
  ULONG length = 0;
  if (query(handle, static_cast<OBJECT_INFORMATION_CLASS>(1), buffer, sizeof(buffer), &length) < 0) return false;
  const auto* name = reinterpret_cast<const UNICODE_STRING*>(buffer);
  const auto first = reinterpret_cast<uintptr_t>(name->Buffer);
  const auto begin = reinterpret_cast<uintptr_t>(buffer);
  if (!first || first < begin || first > begin + sizeof(buffer) || name->Length > sizeof(buffer) ||
      name->Length > begin + sizeof(buffer) - first || name->Length % sizeof(wchar_t)) return false;
  return Same(std::wstring_view(name->Buffer, name->Length / sizeof(wchar_t)), L"\\Device\\Null");
}

DWORD CaptureStandard(HANDLE parent, uint64_t value, size_t index, DWORD broker_pid, Handle* output) {
  if (!value || value == UINT64_MAX || value > UINTPTR_MAX) return ERROR_INVALID_HANDLE;
  HANDLE raw = nullptr;
  if (!DuplicateHandle(parent, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value)),
      GetCurrentProcess(), &raw, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  const Handle captured(raw);
  const DWORD type = GetFileType(raw);
  if (type == FILE_TYPE_DISK) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(raw, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_REPARSE_POINT))) return ERROR_ACCESS_DENIED;
  } else if (type == FILE_TYPE_PIPE) {
    ULONG server = 0;
    DWORD mode = 0;
    if (!GetNamedPipeServerProcessId(raw, &server) || !GetNamedPipeInfo(raw, &mode, nullptr, nullptr, nullptr) ||
        server == GetCurrentProcessId() || server == broker_pid || (mode & PIPE_TYPE_MESSAGE)) return ERROR_ACCESS_DENIED;
  } else if (type != FILE_TYPE_CHAR || !NullObject(raw)) {
    return ERROR_ACCESS_DENIED;
  }
  using Query = NTSTATUS (NTAPI*)(HANDLE, OBJECT_INFORMATION_CLASS, PVOID, ULONG, PULONG);
  auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  PUBLIC_OBJECT_BASIC_INFORMATION information{};
  ULONG received = 0;
  if (!query || query(raw, ObjectBasicInformation, &information, sizeof(information), &received) < 0 ||
      received < sizeof(ULONG) + sizeof(ACCESS_MASK)) return ERROR_ACCESS_DENIED;
  const DWORD data_rights = index == 0 ? FILE_READ_DATA : FILE_WRITE_DATA | FILE_APPEND_DATA;
  const DWORD rights = information.GrantedAccess & (SYNCHRONIZE | FILE_READ_ATTRIBUTES | data_rights);
  if (!(rights & data_rights)) return ERROR_ACCESS_DENIED;
  // Never ask the privileged service to widen the source handle's rights.
  // Append-only stdout logs remain append-only through every shell descendant.
  HANDLE limited = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), raw, GetCurrentProcess(), &limited, rights, FALSE, 0)) return GetLastError();
  output->reset(limited);
  return ERROR_SUCCESS;
}

DWORD Session::SpawnCommand(Entry& requester, const wire::Request& request,
    const std::vector<std::byte>& payload, wire::Reply* reply) {
  if (requester.system_server || !requester.root_app || request.flags > 1 || request.pid || request.uid ||
      request.target_sdk || request.start_time || request.start_sequence || request.lifetime_milliseconds) return ERROR_ACCESS_DENIED;
  Entry* root = Root(requester);
  if (!root || WaitForSingleObject(root->launch->process(), 0) != WAIT_TIMEOUT) return ERROR_PROCESS_ABORTED;
  if ((request.flags || requester.uid == 0) && (!root->block || root->block->Validate() != ERROR_SUCCESS)) return ERROR_ACCESS_DENIED;
  size_t depth = 0;
  for (const Entry* ancestor = &requester; ancestor && ancestor->parent;) {
    if (++depth >= 32) return ERROR_NOT_ENOUGH_QUOTA;
    const auto parent = processes_.find(ancestor->parent);
    ancestor = parent == processes_.end() ? nullptr : parent->second.get();
  }
  wire::Reader reader(payload);
  std::u16string working, count_text;
  if (!reader.Read(&working) || !reader.Read(&count_text) || count_text.size() != 1 ||
      count_text[0] == 0 || count_text[0] > 128) return ERROR_INVALID_DATA;
  std::vector<std::wstring> arguments;
  for (uint32_t i = 0; i < count_text[0]; ++i) {
    std::u16string item;
    if (!reader.Read(&item)) return ERROR_INVALID_DATA;
    arguments.push_back(Wide(item));
  }
  if (arguments.empty() || (request.flags && arguments.front() != L"--su")) return ERROR_ACCESS_DENIED;
  if (arguments.front() != L"--sh" && arguments.front() != L"--su" &&
      arguments.front() != L"--tool" && arguments.front() != L"--elf" && arguments.front() != L"--spawn") {
    return ERROR_ACCESS_DENIED;
  }
  // The encoded spawn protocol can resolve another program after file actions.
  // Elevated launches must expose their target directly for authority review.
  if ((request.flags || requester.uid == 0) && arguments.front() == L"--spawn") return ERROR_ACCESS_DENIED;
  if (arguments.front() == L"--elf" && (request.flags || requester.uid == 0)) {
    if (arguments.size() < 3 || !LocalPath(arguments[1]) ||
        !IsProtectedFilesystemTool(arguments[1], runtime_)) return ERROR_ACCESS_DENIED;
  }
  std::vector<std::wstring> environment = root->app_environment;
  std::map<std::wstring, size_t> keys;
  for (size_t i = 0; i < environment.size(); ++i) keys[environment[i].substr(0, environment[i].find(L'='))] = i;
  size_t received = 0;
  while (!reader.empty()) {
    std::u16string value;
    if (!reader.Read(&value) || ++received > 32) return ERROR_INVALID_DATA;
    const std::wstring setting = Wide(value);
    if (!AllowedEnvironment(setting, true)) return ERROR_ACCESS_DENIED;
    const std::wstring key = setting.substr(0, setting.find(L'='));
    if (key == L"GESHER_INET" || key == L"GESHER_LAN" || key == L"GESHER_HOST_LOOPBACK") {
      if (setting != key + L"=0" && setting != key + L"=1") return ERROR_ACCESS_DENIED;
      if (setting == key + L"=1" && std::find(root->app_environment.begin(),
          root->app_environment.end(), setting) == root->app_environment.end()) return ERROR_ACCESS_DENIED;
    }
    const auto found = keys.find(key);
    if (found == keys.end()) { keys.emplace(key, environment.size()); environment.push_back(setting); }
    else environment[found->second] = setting;
  }
  auto child = std::make_unique<Entry>();
  child->registration = next_id_++;
  child->parent = requester.registration;
  child->root_app = requester.root_app;
  child->uid = request.flags || requester.uid == 0 ? 0 : root->uid;
  child->profile = root->profile;
  child->log_mutex = root->log_mutex;
  child->internet = root->internet;
  child->unisolated = root->unisolated;
  child->block = root->block;
  child->package = root->package;
  child->digest = root->digest;
  child->signer = root->signer;
  child->installation = root->installation;
  child->apk = root->apk;
  child->working_directory = Wide(working);
  if (!child->working_directory.empty()) {
    if (!LocalPath(child->working_directory)) return ERROR_INVALID_PARAMETER;
    // An Android executable may run beside its installed native libraries.
    // This code generation was already pinned at app admission and is read-only
    // to the package; chdir grants no access beyond its existing lowbox rights.
    const std::array<std::wstring, 5> permitted = {runtime_, data_ + L"\\data\\" + root->package,
        data_ + L"\\user_de\\0\\" + root->package, Temporary(*root), root->apk.substr(0, root->apk.find_last_of(L'\\'))};
    bool allowed = false;
    for (const auto& path : permitted) {
      if (Same(child->working_directory, path) || (child->working_directory.size() > path.size() &&
          child->working_directory[path.size()] == L'\\' && Same(std::wstring_view(child->working_directory).substr(0, path.size()), path))) allowed = true;
    }
    if (!allowed) return ERROR_ACCESS_DENIED;
  }
  DWORD status = ERROR_SUCCESS;
  for (size_t i = 0; i < 3 && status == ERROR_SUCCESS; ++i) {
    status = CaptureStandard(requester.launch->process(), request.standard_handles[i], i, broker_->pid(), &child->standard[i]);
  }
  if (status != ERROR_SUCCESS) return status;
  std::wstring command;
  for (const auto& argument : arguments) { if (!command.empty()) command.push_back(L' '); command += Quote(argument); }
  Entry* launched = nullptr;
  status = StartEntry(std::move(child), runtime_ + L"\\gesher-exec.exe", command, std::move(environment), &launched);
  if (status != ERROR_SUCCESS) return status;
  HANDLE wait = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), launched->launch->process(), requester.launch->process(),
      &wait, PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0)) {
    status = GetLastError();
    registration_->Revoke(launched->registration);
    TerminateProcess(launched->launch->process(), status);
    return status;
  }
  reply->pid = launched->launch->pid();
  reply->start_time = launched->start_time;
  reply->running = 1;
  reply->wait_handle = reinterpret_cast<uintptr_t>(wait);
  return ERROR_SUCCESS;
}

DWORD ImportSelection(const std::wstring& executable, const ProtectedSessionOptions& options,
                      std::unique_ptr<HostDisk>* selected) {
  if (!options.chooser_pid || !options.chooser_start_time ||
      options.selected_handle > UINTPTR_MAX || !options.desktop_session ||
      options.selected_volume_handles.size() > 128 ||
      options.selected_volume_handles.size() != options.selected_identity.volume_count) return ERROR_INVALID_PARAMETER;
  const Handle chooser(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE | SYNCHRONIZE,
                                    FALSE, options.chooser_pid));
  if (!chooser) return GetLastError();
  if (CreationTime(chooser.get()) != options.chooser_start_time ||
      WaitForSingleObject(chooser.get(), 0) != WAIT_TIMEOUT) return ERROR_PROCESS_ABORTED;
  std::wstring image(32768, L'\0');
  DWORD size = static_cast<DWORD>(image.size());
  if (!QueryFullProcessImageNameW(chooser.get(), 0, image.data(), &size)) return GetLastError();
  image.resize(size);
  if (!Same(image, executable)) return ERROR_ACCESS_DENIED;
  HANDLE raw = nullptr;
  if (!OpenProcessToken(chooser.get(), TOKEN_QUERY, &raw)) return GetLastError();
  const Handle token(raw);
  TOKEN_ELEVATION elevation{};
  DWORD session = 0;
  alignas(TOKEN_MANDATORY_LABEL) BYTE integrity[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE]{};
  if (!GetTokenInformation(raw, TokenElevation, &elevation, sizeof(elevation), &size) ||
      !GetTokenInformation(raw, TokenSessionId, &session, sizeof(session), &size) ||
      !GetTokenInformation(raw, TokenIntegrityLevel, integrity, sizeof(integrity), &size)) return GetLastError();
  const PSID label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(integrity)->Label.Sid;
  if (!elevation.TokenIsElevated || session != options.desktop_session || !IsValidSid(label) ||
      !IsWellKnownSid(label, WinHighLabelSid)) return ERROR_ACCESS_DENIED;
  if (!options.selected_handle) {
    const auto& identity = options.selected_identity;
    return !options.allow_write && options.selected_interface.empty() && !identity.bytes &&
        !identity.sector_bytes && !identity.media_generation && !identity.flags && !identity.volume_count
        ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
  }
  std::vector<Handle> owned_volumes;
  std::vector<HANDLE> volumes;
  owned_volumes.reserve(options.selected_volume_handles.size());
  volumes.reserve(options.selected_volume_handles.size());
  for (const uint64_t source : options.selected_volume_handles) {
    if (!source || source > UINTPTR_MAX) return ERROR_INVALID_HANDLE;
    HANDLE volume = nullptr;
    if (!DuplicateHandle(chooser.get(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(source)),
        GetCurrentProcess(), &volume, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
    owned_volumes.emplace_back(volume);
  }
  HANDLE disk = nullptr;
  if (!DuplicateHandle(chooser.get(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(options.selected_handle)),
      GetCurrentProcess(), &disk, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  for (auto& volume : owned_volumes) volumes.push_back(volume.release());
  return HostDisk::Adopt(disk, options.allow_write ? Access::kOfflineReadWrite : Access::kReadOnly,
                         options.selected_identity, selected, std::move(volumes));
}

std::wstring Utf8(std::string_view text) {
  if (text.empty()) return {};
  const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
  if (size <= 0) return L"(unavailable)";
  std::wstring result(static_cast<size_t>(size), L'\0');
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), size)) return L"(unavailable)";
  return result;
}

DWORD SelectDisk(std::wstring_view application, std::wstring* selected_path, bool* allow_write,
                 std::unique_ptr<HostDisk>* selected) {
  std::vector<std::wstring> paths;
  DWORD status = ListDisks(&paths);
  if (status != ERROR_SUCCESS) return status;
  if (paths.size() > 64) return ERROR_BUFFER_OVERFLOW;
  std::vector<std::unique_ptr<HostDisk>> disks;
  std::vector<std::wstring> available, labels;
  for (const auto& path : paths) {
    std::unique_ptr<HostDisk> disk;
    if (HostDisk::Open(path, Access::kReadOnly, &disk) != ERROR_SUCCESS) continue;
    const DiskInfo& info = disk->info();
    labels.push_back(Utf8(info.model) + L"\nSerial: " + (info.serial.empty() ? L"unavailable" : Utf8(info.serial)) +
                     L"; " + std::to_wstring(info.bytes / (1024 * 1024)) + L" MiB");
    available.push_back(path);
    disks.push_back(std::move(disk));
  }
  std::vector<TASKDIALOG_BUTTON> buttons;
  for (size_t i = 0; i < labels.size(); ++i) buttons.push_back({1000 + static_cast<int>(i), labels[i].c_str()});
  buttons.push_back({900, L"Start without card access\nThe application can run; raw card operations remain denied."});
  TASKDIALOGCONFIG dialog{};
  dialog.cbSize = sizeof(dialog);
  dialog.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
  dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
  dialog.pszWindowTitle = L"Gesher USB card access";
  dialog.pszMainInstruction = L"Select the real USB reader and card for this application";
  const std::wstring description = L"Application: " + std::wstring(application) +
      L"\n\nOnly the selected card will be available to this application. Disconnecting it ends this grant.";
  dialog.pszContent = description.c_str();
  dialog.cButtons = static_cast<UINT>(buttons.size());
  dialog.pButtons = buttons.data();
  dialog.nDefaultButton = IDCANCEL;
  int choice = IDCANCEL;
  HRESULT shown = TaskDialogIndirect(&dialog, &choice, nullptr, nullptr);
  if (FAILED(shown)) return static_cast<DWORD>(shown);
  if (choice == 900) { selected_path->clear(); *allow_write = false; selected->reset(); return ERROR_SUCCESS; }
  if (choice < 1000 || static_cast<size_t>(choice - 1000) >= disks.size()) return ERROR_CANCELLED;
  const size_t index = static_cast<size_t>(choice - 1000);
  const TASKDIALOG_BUTTON access[] = {
      {100, L"Read only\nAllow this application to read the selected card."},
      {101, L"Read and write\nAllow this application to modify files and partitions on the selected card."}};
  dialog.pszMainInstruction = L"Choose the access you grant to the selected card";
  const std::wstring confirmation = labels[index] + L"\n\nApplication: " + std::wstring(application);
  dialog.pszContent = confirmation.c_str();
  dialog.cButtons = 2; dialog.pButtons = access; dialog.nDefaultButton = 100;
  choice = IDCANCEL;
  shown = TaskDialogIndirect(&dialog, &choice, nullptr, nullptr);
  if (FAILED(shown)) return static_cast<DWORD>(shown);
  if (choice != 100 && choice != 101) return ERROR_CANCELLED;
  status = disks[index]->Validate();
  if (status != ERROR_SUCCESS) return status;
  if (choice == 101) {
    std::unique_ptr<HostDisk> writable;
    status = disks[index]->OpenSelectedForWrite(&writable);
    if (status != ERROR_SUCCESS) return status;
    disks[index] = std::move(writable);
  }
  *selected_path = available[index];
  *allow_write = choice == 101;
  *selected = std::move(disks[index]);
  return ERROR_SUCCESS;
}

}  // namespace

DWORD RunProtectedAndroid(const std::wstring& directory, const std::wstring& executable,
    const ProtectedSessionOptions& options, HANDLE stop) {
  RecordStartup(directory, "runtime.begin", ERROR_SUCCESS);
  if (!stop || !LocalPath(options.source_apk) || !HexDigest(options.apk_sha256)) {
    RecordStartup(directory, "runtime.arguments", ERROR_INVALID_PARAMETER);
    return ERROR_INVALID_PARAMETER;
  }
  ProtectedIdentityCleanup cleanup;
  const char* stage = "runtime.import-selection";
  const char* launch_stage = "none";
  StartupExits exits;
  std::string runtime_acl_detail;
  const char* runtime_acl_phase = nullptr;
  const char* private_directory_reason = nullptr;
  DWORD status = ERROR_SUCCESS;
  try {
    std::unique_ptr<HostDisk> selected;
    status = ImportSelection(executable, options, &selected);
    if (status == ERROR_SUCCESS) {
      Session session(directory, options, stop, cleanup);
      status = session.Run(executable, std::move(selected));
      stage = session.startup_stage();
      launch_stage = session.launch_stage();
      exits = session.startup_exits();
      session.TakeRuntimeAclDetail(&runtime_acl_detail);
      runtime_acl_phase = session.runtime_acl_phase();
      private_directory_reason = session.private_directory_reason();
    }  // Guest teardown and profile unload finish before reporting the status.
  } catch (const std::bad_alloc&) {
    stage = "runtime.allocation-failure";
    status = ERROR_NOT_ENOUGH_MEMORY;
  } catch (const std::system_error&) {
    stage = "runtime.worker-failure";
    status = ERROR_NOT_READY;
  }
  if (status != ERROR_SUCCESS || cleanup.profile_error.load() != ERROR_SUCCESS ||
      cleanup.privilege_restore_error != ERROR_SUCCESS) {
    RecordStartup(directory, stage, status, cleanup, launch_stage, exits, runtime_acl_detail, runtime_acl_phase,
                  LifecycleLog::kStartup, private_directory_reason);
  }
  if (status != ERROR_SUCCESS) return status;
  const DWORD profile_error = cleanup.profile_error.load();
  return profile_error != ERROR_SUCCESS ? profile_error : cleanup.privilege_restore_error;
}


namespace {
class DesktopRealm final : public PrivateDesktopRealm {
 public:
  DesktopRealm(const std::wstring& directory, const std::wstring& executable, DWORD session, HANDLE service_stop,
      std::wstring_view profile, bool elevated_consent, wchar_t source_drive, wchar_t legacy_drive,
      const PrivateDevicePresentation& presentation, const std::shared_ptr<PortableUnlockSecret>& unlock)
      : stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
        finished_(CreateEventW(nullptr, TRUE, FALSE, nullptr)), directory_(directory), executable_(executable) {
    ProtectedSessionOptions options; options.persistent_device = true; options.desktop_session = session; options.service_stop = service_stop;
    options.desktop_profile = profile; options.elevated_migration_consent = elevated_consent;
    options.desktop_launcher_drive = source_drive;
    options.legacy_documents_drive = legacy_drive;
    options.presentation = presentation;
    options.portable_unlock = unlock;
    session_ = std::make_unique<Session>(directory, options, stop_.get(), cleanup_);
  }
  ~DesktopRealm() override { Stop(); }
  DWORD Start(HANDLE caller_process, HANDLE service_stop) {
    if (!stop_ || !finished_ || !session_->ready_event()) return ERROR_NOT_ENOUGH_MEMORY;
    worker_ = std::thread([this] {
      RecordStartup(directory_, "desktop.begin", ERROR_SUCCESS);
      DWORD result = ERROR_GEN_FAILURE;
      try { result = session_->Run(executable_, nullptr); }
      catch (const std::bad_alloc&) { result = ERROR_NOT_ENOUGH_MEMORY; }
      catch (const std::system_error&) { result = ERROR_NOT_READY; }
      if (result != ERROR_SUCCESS) {
        // Static phase and Windows status only, as for one-APK startup. Never
        // log caller arguments, profile names, paths or private account values.
        RecordStartup(directory_, session_->startup_stage(), result, cleanup_,
            session_->launch_stage(), session_->startup_exits(), {}, nullptr, LifecycleLog::kStartup,
            session_->private_directory_reason());
      }
      SetEvent(stop_.get());
      status_.store(result);
      SetEvent(finished_.get());
    });
    // Real data import can take longer than boot. Caller/service lifetimes,
    // not a wall-clock deadline, govern this recovery-journaled operation.
    const HANDLE waits[] = {session_->ready_event(), finished_.get(), caller_process, service_stop};
    const DWORD wait = WaitForMultipleObjects(4, waits, FALSE, INFINITE);
    if (wait == WAIT_OBJECT_0 && session_->desktop_ready()) return ERROR_SUCCESS;
    if (wait == WAIT_OBJECT_0 + 2 || wait == WAIT_OBJECT_0 + 3) { SetEvent(stop_.get()); return ERROR_CANCELLED; }
    return wait == WAIT_OBJECT_0 + 1 ? status_.load() : GetLastError();
  }
  bool alive() const override {
    std::shared_lock guard(lifetime_);
    return session_ && session_->desktop_ready() && WaitForSingleObject(finished_.get(), 0) == WAIT_TIMEOUT &&
        WaitForSingleObject(stop_.get(), 0) == WAIT_TIMEOUT;
  }
  PortableUnlockPrompt portable_prompt() const { return session_ ? session_->portable_prompt() : PortableUnlockPrompt::kNone; }
  bool recoverable_stop_error(DWORD status) const override {
    return status_.load() == ERROR_SUCCESS && status != ERROR_SUCCESS &&
        status == cleanup_.portable_commit_error.load() && cleanup_.profile_error.load() == ERROR_SUCCESS &&
        cleanup_.privilege_restore_error == ERROR_SUCCESS;
  }
  DWORD Execute(const PrivateDeviceRequest& request, HANDLE token, HANDLE caller,
                PrivateDeviceReply* reply) override {
    std::shared_lock guard(lifetime_);
    if (!session_ || WaitForSingleObject(stop_.get(), 0) != WAIT_TIMEOUT ||
        WaitForSingleObject(finished_.get(), 0) != WAIT_TIMEOUT) return ERROR_SERVICE_NOT_ACTIVE;
    const char* phase = "operator.begin";
    const DWORD status = session_->ExecuteOperator(request, token, caller, reply, &phase);
    if (status != ERROR_SUCCESS) RecordStartup(directory_, phase, status);
    return status;
  }
  DWORD Stop() override {
    SetEvent(stop_.get());
    std::unique_lock guard(lifetime_);
    if (!session_) return ERROR_SUCCESS;
    if (worker_.joinable()) worker_.join();
    const char* failed_stage = session_->startup_stage();
    const char* failed_launch = session_->launch_stage();
    const auto exits = session_->startup_exits();
    const char* failed_reason = session_->private_directory_reason();  // Static literal.
    session_.reset(); // Stops and joins the complete private process tree before unloading its profile.
    const DWORD status = status_.load();
    if (status != ERROR_SUCCESS) RecordStartup(directory_, failed_stage, status, cleanup_, failed_launch, exits,
                                               {}, nullptr, LifecycleLog::kStartup, failed_reason);
    else if (cleanup_.profile_error.load() == ERROR_SUCCESS && cleanup_.privilege_restore_error != ERROR_SUCCESS)
      RecordStartup(directory_, "desktop.stop-privilege-restore", cleanup_.privilege_restore_error, cleanup_);
    return status != ERROR_SUCCESS ? status : cleanup_.portable_commit_error.load() != ERROR_SUCCESS ? cleanup_.portable_commit_error.load() : cleanup_.profile_error.load() != ERROR_SUCCESS ?
        cleanup_.profile_error.load() : cleanup_.privilege_restore_error;
  }
 private:
  Handle stop_, finished_;
  std::wstring directory_, executable_;
  ProtectedIdentityCleanup cleanup_;
  std::unique_ptr<Session> session_;
  std::thread worker_;
  std::atomic<DWORD> status_{ERROR_NOT_READY};
  mutable std::shared_mutex lifetime_;
};
} // namespace

DWORD CheckPrivateDesktopPortableCommit(const std::wstring& directory,
    const std::wstring& desktop_sid, std::wstring_view profile) {
  if (!protected_profile_name_detail::DesktopSid(desktop_sid)) return ERROR_INVALID_SID;
  std::wstring hash; const DWORD status = HashText(profile, &hash);
  if (status != ERROR_SUCCESS) return status;
  return PortableProfile::CheckCommitted(directory + L"\\installation-state\\" + desktop_sid + L"\\desktop-" + hash);
}

DWORD CreatePrivateDesktopRealm(const std::wstring& directory, const std::wstring& executable,
    DWORD session, HANDLE caller_token, HANDLE service_stop, std::wstring_view profile, bool elevated_consent,
    wchar_t source_drive, wchar_t legacy_drive, const PrivateDevicePresentation& presentation, HANDLE caller_process,
    const std::shared_ptr<PortableUnlockSecret>& unlock, PortableUnlockPrompt* prompt,
    std::unique_ptr<PrivateDesktopRealm>* result) try {
  if (!session || !caller_token || !service_stop || !caller_process || !result || *result || !prompt) return ERROR_INVALID_PARAMETER;
  DWORD token_session = 0, bytes = 0;
  if (!GetTokenInformation(caller_token, TokenSessionId, &token_session, sizeof(token_session), &bytes) ||
      token_session != session) return ERROR_ACCESS_DENIED;
  auto realm = std::make_unique<DesktopRealm>(directory, executable, session, service_stop, profile, elevated_consent,
      source_drive, legacy_drive, presentation, unlock);
  const DWORD status = realm->Start(caller_process, service_stop);
  *prompt = realm->portable_prompt();
  if (status != ERROR_SUCCESS) return status;
  *result = std::move(realm);
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
  catch (const std::system_error&) { return ERROR_NOT_READY; }

DWORD LaunchProtectedApk(const std::wstring& executable, const wchar_t* apk_path, bool select_storage,
    const char** startup_stage) try {
  const auto stage = [startup_stage](const char* value) { if (startup_stage) *startup_stage = value; };
  stage("launch.arguments");
  if (!apk_path || !LocalPath(apk_path)) return ERROR_INVALID_PARAMETER;
  // Check before selecting, locking or dismounting media. An existing realm
  // keeps its processes and grants; a second launch cannot replace it.
  stage("launch.open-scm");
  const Service state_manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!state_manager) return GetLastError();
  stage("launch.open-authority");
  const Service state_service(OpenServiceW(state_manager.get(), L"GesherUsbAuthority", SERVICE_QUERY_STATUS));
  if (!state_service) return GetLastError();
  SERVICE_STATUS_PROCESS initial{};
  DWORD initial_bytes = 0;
  stage("launch.query-idle-authority");
  if (!QueryServiceStatusEx(state_service.get(), SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&initial),
      sizeof(initial), &initial_bytes)) return GetLastError();
  if (initial.dwCurrentState != SERVICE_STOPPED) return ERROR_BUSY;
  stage("launch.open-apk");
  const Handle source(CreateFileW(apk_path, GENERIC_READ, FILE_SHARE_READ, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (source.get() == INVALID_HANDLE_VALUE) return GetLastError();
  std::wstring digest;
  stage("launch.hash-apk");
  DWORD status = Hash(source.get(), &digest);
  if (status != ERROR_SUCCESS) return status;
  std::wstring selected_path;
  bool allow_write = false;
  std::unique_ptr<HostDisk> disk;
  stage("launch.storage-consent");
  status = select_storage ? SelectDisk(apk_path, &selected_path, &allow_write, &disk) : ERROR_SUCCESS;
  if (status != ERROR_SUCCESS) return status;
  HANDLE selected_raw = nullptr;
  HostDiskIdentity identity{};
  std::vector<HANDLE> volume_handles;
  stage("launch.selected-storage-handoff");
  status = disk ? disk->DuplicateForAuthority(&selected_raw, &identity, &volume_handles) : ERROR_SUCCESS;
  if (status != ERROR_SUCCESS) return status;
  const Handle selected(selected_raw);
  struct CloseVolumes {
    std::vector<HANDLE>& handles;
    ~CloseVolumes() { for (HANDLE handle : handles) CloseHandle(handle); }
  } close_volumes{volume_handles};
  DWORD desktop_session = 0;
  stage("launch.desktop-session");
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &desktop_session) || !desktop_session) return ERROR_ACCESS_DENIED;
  const uint64_t created = CreationTime(GetCurrentProcess());
  if (!created) return ERROR_INVALID_DATA;
  std::wstring nonce;
  stage("launch.readiness-event");
  status = BinderAuthorityControl::CreateLocator(&nonce);
  if (status != ERROR_SUCCESS) return status;
  const std::wstring event_name = L"Global\\GesherProtectedReady." + nonce.substr(nonce.size() - 32);
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAG:SYD:P(A;;GA;;;SY)(A;;GA;;;BA)",
      SDDL_REVISION_1, &descriptor, nullptr)) return GetLastError();
  const LocalMemory own_descriptor(descriptor);
  SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
  const Handle ready(CreateEventW(&security, TRUE, FALSE, event_name.c_str()));
  if (!ready || GetLastError() == ERROR_ALREADY_EXISTS) return ERROR_ALREADY_EXISTS;
  stage("launch.open-startable-authority");
  const Service manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!manager) return GetLastError();
  const Service service(OpenServiceW(manager.get(), L"GesherUsbAuthority",
      SERVICE_START | SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG | SERVICE_STOP));
  if (!service) return GetLastError();
  // The elevated entry point already validated its own fixed installed image.
  // Verify SCM still launches that exact authority, not another registration.
  DWORD bytes = 0;
  stage("launch.validate-authority-image");
  QueryServiceConfigW(service.get(), nullptr, 0, &bytes);
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || !bytes || bytes > 16384) return ERROR_INVALID_DATA;
  std::vector<BYTE> config_bytes(bytes);
  auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(config_bytes.data());
  if (!QueryServiceConfigW(service.get(), config, bytes, &bytes)) return GetLastError();
  if (!Same(config->lpBinaryPathName, Quote(executable) + L" service") ||
      !Same(config->lpServiceStartName, L"LocalSystem") || config->dwServiceType != SERVICE_WIN32_OWN_PROCESS) return ERROR_ACCESS_DENIED;
  SERVICE_STATUS_PROCESS service_state{};
  if (!QueryServiceStatusEx(service.get(), SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&service_state),
      sizeof(service_state), &bytes)) return GetLastError();
  if (service_state.dwCurrentState == SERVICE_RUNNING) {
    // A reservation atomically refuses every new desktop realm before STOP.
    // It never silently terminates an ordinary running Android device.
    PrivateDeviceRequest reservation; reservation.operation = PrivateDeviceOperation::kReserveUsbSession;
    PrivateDeviceReply response;
    status = CallPrivateDevice(reservation, &response);
    if (status != ERROR_SUCCESS) return status;
    if (response.status != ERROR_SUCCESS) return response.status;
    SERVICE_STATUS stopping{};
    if (!ControlService(service.get(), SERVICE_CONTROL_STOP, &stopping)) return GetLastError();
    const ULONGLONG stopped_by = GetTickCount64() + 30000;
    do {
      if (!QueryServiceStatusEx(service.get(), SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&service_state),
          sizeof(service_state), &bytes)) return GetLastError();
      if (service_state.dwCurrentState == SERVICE_STOPPED) break;
      if (GetTickCount64() >= stopped_by) return ERROR_TIMEOUT;
      Sleep(50);
    } while (true);
  } else if (service_state.dwCurrentState != SERVICE_STOPPED) return ERROR_BUSY;
  std::vector<std::wstring> arguments = {L"android-session", std::to_wstring(desktop_session), apk_path,
      digest, selected_path, std::to_wstring(GetCurrentProcessId()), std::to_wstring(created),
      std::to_wstring(reinterpret_cast<uintptr_t>(selected.get())), std::to_wstring(identity.bytes),
      std::to_wstring(identity.sector_bytes), std::to_wstring(identity.media_generation),
      std::to_wstring(identity.flags), event_name, std::to_wstring(identity.volume_count)};
  for (HANDLE volume : volume_handles) arguments.push_back(std::to_wstring(reinterpret_cast<uintptr_t>(volume)));
  std::vector<const wchar_t*> argv;
  for (const auto& value : arguments) argv.push_back(value.c_str());
  stage("launch.start-protected-session");
  if (!StartServiceW(service.get(), static_cast<DWORD>(argv.size()), argv.data())) {
    const DWORD error = GetLastError();
    return error == ERROR_SERVICE_ALREADY_RUNNING ? ERROR_BUSY : error;
  }
  stage("launch.await-native-readiness");
  const ULONGLONG deadline = GetTickCount64() + 90000;
  while (GetTickCount64() < deadline) {
    if (WaitForSingleObject(ready.get(), 100) == WAIT_OBJECT_0) {
      if (disk) disk->ReleaseAfterAuthorityHandoff();
      return ERROR_SUCCESS;
    }
    SERVICE_STATUS_PROCESS state{};
    if (!QueryServiceStatusEx(service.get(), SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&state),
        sizeof(state), &bytes)) return GetLastError();
    if (state.dwCurrentState == SERVICE_STOPPED) return state.dwWin32ExitCode ? state.dwWin32ExitCode : ERROR_PROCESS_ABORTED;
    status = disk ? disk->Validate() : ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) break;
  }
  SERVICE_STATUS stopped{};
  ControlService(service.get(), SERVICE_CONTROL_STOP, &stopped);
  return status != ERROR_SUCCESS ? status : ERROR_TIMEOUT;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}  // namespace gesher::usb_storage
