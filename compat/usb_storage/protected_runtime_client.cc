// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include "protected_runtime_client.h"
#include "protected_runtime_wire.h"
#include "protected_usb_observation.h"
#include "../binder/protected_data_client.h"
#include "../binder/protected_data_pipe.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif

namespace gesher::usb_storage {
namespace {
namespace wire = runtime_wire;
struct State {
  std::mutex mutex;
  DWORD owner_pid = GetCurrentProcessId();
  std::wstring locator;
  DWORD authority = 0;
  DWORD session = 0;
  HANDLE pipe = nullptr;
  bool configured = false;
  bool failed = false;
  bool initialized = false;
  uint32_t uid = 0;
  uint32_t gid = 0;
  bool system_server = false;
  HANDLE property_mutex = nullptr;
  HANDLE log_mutex = nullptr;
  std::map<uint32_t, uint64_t> children;
  ~State() {
    if (property_mutex) CloseHandle(property_mutex);
    if (log_mutex) CloseHandle(log_mutex);
    if (pipe) CloseHandle(pipe);
  }
};
State& Local() { static State value; return value; }

bool Number(std::string_view text, DWORD* value) {
  if (text.empty() || text.size() > 10) return false;
  uint64_t parsed = 0;
  for (char c : text) {
    if (c < '0' || c > '9') return false;
    parsed = parsed * 10 + static_cast<unsigned>(c - '0');
    if (parsed > MAXDWORD) return false;
  }
  *value = static_cast<DWORD>(parsed);
  return parsed != 0;
}

DWORD Transfer(HANDLE pipe, void* value, DWORD bytes, bool writing) {
  auto* data = static_cast<std::byte*>(value);
  while (bytes) {
    DWORD done = 0;
    const BOOL ok = writing ? WriteFile(pipe, data, bytes, &done, nullptr)
                            : ReadFile(pipe, data, bytes, &done, nullptr);
    if (!ok) return GetLastError();
    if (done == 0 || done > bytes) return ERROR_BROKEN_PIPE;
    data += done;
    bytes -= done;
  }
  return ERROR_SUCCESS;
}

std::wstring Quote(std::wstring_view argument) {
  std::wstring output(1, L'"');
  size_t slashes = 0;
  for (wchar_t c : argument) {
    if (c == L'\\') { ++slashes; continue; }
    output.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
    slashes = 0;
    output.push_back(c);
  }
  output.append(slashes * 2, L'\\');
  output.push_back(L'"');
  return output;
}

uint32_t Exchange(State& state, const wire::Request& request, const void* payload, wire::Reply* reply) {
  DWORD status = ERROR_SUCCESS;
  if (!state.pipe) {
    const binder::ProtectedDataEndpoint endpoint{state.locator, state.authority, 0, state.session};
    status = binder::OpenProtectedDataPipe(endpoint, &state.pipe);
  }
  if (status == ERROR_SUCCESS) status = Transfer(state.pipe,
      const_cast<wire::Request*>(&request), sizeof(request), true);
  if (status == ERROR_SUCCESS && request.payload_bytes) {
    status = Transfer(state.pipe, const_cast<void*>(payload), request.payload_bytes, true);
  }
  if (status == ERROR_SUCCESS) status = Transfer(state.pipe, reply, sizeof(*reply), false);
  if (status == ERROR_SUCCESS && (reply->magic != wire::kMagic || reply->version != wire::kVersion ||
      reply->reserved || reply->reserved2 || reply->running > 1 || reply->role > 1 ||
      reply->reserved3 || reply->reserved4)) {
    status = ERROR_INVALID_DATA;
  }
  const bool spawn = request.operation == wire::Operation::kSpawn || request.operation == wire::Operation::kSpawnCommand ||
      request.operation == wire::Operation::kSpawnCompiler || request.operation == wire::Operation::kEnrollFork;
  if (status == ERROR_SUCCESS && reply->status == ERROR_SUCCESS &&
      (spawn ? (!reply->pid || !reply->start_time) :
               (reply->pid != request.pid || reply->start_time != request.start_time))) status = ERROR_INVALID_DATA;
  if (status == ERROR_SUCCESS && reply->status == ERROR_SUCCESS &&
      request.operation == wire::Operation::kInitialize && !reply->log_mutex) status = ERROR_INVALID_DATA;
  const bool observation = (request.operation == wire::Operation::kUsbObservation ||
      request.operation == wire::Operation::kResolveDesktopProxy) && reply->status == ERROR_SUCCESS;
  if (status == ERROR_SUCCESS && (observation ?
      (!reply->observation_section || !reply->observation_bytes || reply->observation_bytes > kUsbObservationLimit) :
      (reply->observation_section || reply->observation_bytes))) status = ERROR_INVALID_DATA;
  if (status != ERROR_SUCCESS) {
    if (state.pipe) CloseHandle(state.pipe);
    state.pipe = nullptr;
    state.failed = true;
  }
  return status == ERROR_SUCCESS ? reply->status : status;
}
}  // namespace

extern "C" __declspec(dllexport) void gesher_protected_runtime_anchor() {}
extern "C" __declspec(dllexport) uint32_t gesher_protected_resolve_proxy(
    const char16_t* url, uint32_t length, char16_t* output, uint32_t capacity, uint32_t* written) try {
  if (!url || !length || length > 8192 || !output || !written || capacity > 32768) return ERROR_INVALID_PARAMETER;
  auto& state = Local();
  std::lock_guard lock(state.mutex);
  if (!state.configured || !state.initialized || state.failed) return ERROR_ACCESS_DENIED;
  std::vector<std::byte> payload;
  if (!wire::Append(&payload, std::u16string_view(url, length))) return ERROR_INVALID_PARAMETER;
  wire::Request request{}; request.operation = wire::Operation::kResolveDesktopProxy;
  request.payload_bytes = static_cast<uint32_t>(payload.size());
  wire::Reply reply{};
  const DWORD status = Exchange(state, request, payload.data(), &reply);
  if (status != ERROR_SUCCESS) return status;
  struct Close { HANDLE value; ~Close() { if (value) CloseHandle(value); } } section{
      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(reply.observation_section))};
  if (!section.value || reply.observation_bytes < sizeof(char16_t) ||
      reply.observation_bytes > 65536 || reply.observation_bytes % sizeof(char16_t)) return ERROR_INVALID_DATA;
  const auto count = reply.observation_bytes / sizeof(char16_t);
  if (count > capacity) return ERROR_INSUFFICIENT_BUFFER;
  const auto* view = static_cast<const char16_t*>(MapViewOfFile(section.value, FILE_MAP_READ, 0, 0, reply.observation_bytes));
  if (!view) return GetLastError();
  struct Unmap { const void* value; ~Unmap() { UnmapViewOfFile(value); } } mapped{view};
  if (std::u16string_view(view, count).find(u'\0') != std::u16string_view::npos) return ERROR_INVALID_DATA;
  // Keep the shared RPC lock until copying the bounded reusable service
  // section. Concurrent SDK requests cannot mix one URL's proxy with another.
  std::memcpy(output, view, reply.observation_bytes); *written = static_cast<uint32_t>(count);
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
extern "C" __declspec(dllexport) bool gesher_protected_runtime_enabled() {
  auto& state = Local();
  std::lock_guard lock(state.mutex);
  return state.configured;
}
extern "C" __declspec(dllexport) bool gesher_protected_runtime_credentials(uint32_t* uid, uint32_t* gid) {
  if (!uid || !gid) return false;
  auto& state = Local();
  std::lock_guard lock(state.mutex);
  if (!state.initialized) return false;
  *uid = state.uid;
  *gid = state.gid;
  return true;
}
extern "C" __declspec(dllexport) bool gesher_protected_runtime_system_server() {
  auto& state = Local();
  std::lock_guard lock(state.mutex);
  return state.initialized && state.system_server;
}
extern "C" __declspec(dllexport) uint32_t gesher_protected_runtime_after_fork() {
  auto& state = Local();
  std::lock_guard lock(state.mutex);
  if (!state.configured || state.owner_pid == GetCurrentProcessId() || state.system_server)
    return ERROR_ACCESS_DENIED;
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return GetLastError();
  const uint64_t birth = (uint64_t{created.dwHighDateTime} << 32) | created.dwLowDateTime;
  if (state.pipe) CloseHandle(state.pipe);
  if (state.property_mutex) CloseHandle(state.property_mutex);
  if (state.log_mutex) CloseHandle(state.log_mutex);
  state.pipe = state.property_mutex = state.log_mutex = nullptr;
  state.locator = wire::ForkLocator(GetCurrentProcessId(), birth);
  state.owner_pid = GetCurrentProcessId(); state.initialized = state.failed = false;
  state.uid = state.gid = 0; state.system_server = false; state.children.clear();
  return ERROR_SUCCESS;
}

extern "C" __declspec(dllexport) uint32_t gesher_protected_property_mutex(uint64_t* result) {
  if (!result || *result) return ERROR_INVALID_PARAMETER;
  auto& state = Local();
  std::lock_guard lock(state.mutex);
  if (!state.initialized || !state.system_server) return ERROR_ACCESS_DENIED;
  if (!state.property_mutex) {
    state.property_mutex = CreateMutexW(nullptr, FALSE, nullptr);
    if (!state.property_mutex) return GetLastError();
  }
  HANDLE duplicate = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), state.property_mutex, GetCurrentProcess(), &duplicate,
      SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, 0)) return GetLastError();
  *result = reinterpret_cast<uintptr_t>(duplicate);
  return ERROR_SUCCESS;
}

extern "C" __declspec(dllexport) uint32_t gesher_protected_log_mutex(uint64_t* result) {
  if (!result || *result) return ERROR_INVALID_PARAMETER;
  auto& state = Local();
  std::lock_guard lock(state.mutex);
  if (!state.initialized || !state.log_mutex) return ERROR_ACCESS_DENIED;
  HANDLE duplicate = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), state.log_mutex, GetCurrentProcess(), &duplicate,
      SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, 0)) return GetLastError();
  *result = reinterpret_cast<uintptr_t>(duplicate);
  return ERROR_SUCCESS;
}

extern "C" __declspec(dllexport) uint32_t gesher_protected_runtime_rpc(
    const runtime_wire::Request* request, const void* payload, runtime_wire::Reply* reply) try {
  if (!request || !reply || request->magic != wire::kMagic || request->version != wire::kVersion ||
      request->payload_bytes > wire::kMaximumPayload || (!payload && request->payload_bytes)) {
    return ERROR_INVALID_PARAMETER;
  }
  auto& state = Local();
  std::lock_guard lock(state.mutex);
  if (!state.configured || state.failed) return ERROR_ACCESS_DENIED;
  if ((!state.initialized) != (request->operation == wire::Operation::kInitialize)) {
    return ERROR_ACCESS_DENIED;
  }
  const bool spawn = request->operation == wire::Operation::kSpawn || request->operation == wire::Operation::kSpawnCommand ||
      request->operation == wire::Operation::kEnrollFork;
  if (spawn && state.children.size() >= 128) {
    for (auto child = state.children.begin(); child != state.children.end();) {
      wire::Request query{};
      query.operation = wire::Operation::kStatus;
      query.pid = child->first; query.start_time = child->second;
      wire::Reply result{};
      const DWORD status = Exchange(state, query, nullptr, &result);
      if (state.failed) return status;
      if ((status == ERROR_SUCCESS && !result.running) || status == ERROR_NOT_FOUND ||
          status == ERROR_PROCESS_ABORTED) child = state.children.erase(child);
      else if (status != ERROR_SUCCESS) return status;
      else ++child;
    }
    if (state.children.size() >= 128) return ERROR_NOT_ENOUGH_QUOTA;
  }
  const DWORD status = Exchange(state, *request, payload, reply);
  if (status == ERROR_SUCCESS &&
      request->operation == wire::Operation::kInitialize) {
    state.uid = reply->uid;
    state.gid = reply->gid;
    state.system_server = reply->role == 1;
    state.log_mutex = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(reply->log_mutex));
    state.initialized = true;
  }
  if (status == ERROR_SUCCESS && spawn) {
    state.children[reply->pid] = reply->start_time;
  }
  if (request->operation == wire::Operation::kStatus &&
      ((status == ERROR_SUCCESS && !reply->running) || status == ERROR_NOT_FOUND || status == ERROR_PROCESS_ABORTED)) {
    const auto found = state.children.find(request->pid);
    if (found != state.children.end() && found->second == request->start_time) state.children.erase(found);
  }
  return status;
} catch (const std::bad_alloc&) {
  auto& state = Local();
  std::lock_guard lock(state.mutex);
  if (state.pipe) CloseHandle(state.pipe);
  state.pipe = nullptr;
  state.failed = true;
  return ERROR_NOT_ENOUGH_MEMORY;
}

namespace {
uint32_t Call(wire::Request request, const std::vector<std::byte>& payload, wire::Reply* reply) {
  using Rpc = uint32_t (*)(const wire::Request*, const void*, wire::Reply*);
  auto function = reinterpret_cast<Rpc>(GetProcAddress(GetModuleHandleW(nullptr),
                                                       "gesher_protected_runtime_rpc"));
  if (!function) return ERROR_ACCESS_DENIED;
  request.payload_bytes = static_cast<uint32_t>(payload.size());
  return function(&request, payload.data(), reply);
}
}

bool ConfigureProtectedRuntimeStartup(std::string_view locator, std::string_view authority_pid,
                                      std::string_view desktop_session) {
  DWORD authority = 0, session = 0;
  SetLastError(ERROR_INVALID_PARAMETER);
  if (!Number(authority_pid, &authority) || !Number(desktop_session, &session)) return false;
  std::wstring wide;
  for (unsigned char c : locator) {
    if (c > 0x7f || c == 0) return false;
    wide.push_back(static_cast<wchar_t>(c));
  }
  if (!binder::data_pipe::ValidLocator(wide)) return false;
  auto& state = Local();
  std::lock_guard lock(state.mutex);
  if (state.configured) { SetLastError(ERROR_ALREADY_INITIALIZED); return false; }
  state.locator = std::move(wide);
  state.authority = authority;
  state.session = session;
  state.configured = true;
  return true;
}

bool ProtectedRuntimeEnabled() {
  using Query = bool (*)();
  auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(nullptr),
                                                     "gesher_protected_runtime_enabled"));
  return query && query();
}

bool ProtectedRuntimeCredentials(uint32_t* uid, uint32_t* gid) {
  using Query = bool (*)(uint32_t*, uint32_t*);
  auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(nullptr),
                                                     "gesher_protected_runtime_credentials"));
  return query && query(uid, gid);
}
bool ProtectedRuntimeIsSystemServer() {
  using Query = bool (*)();
  auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(nullptr),
                                                     "gesher_protected_runtime_system_server"));
  return query && query();
}

uint32_t ProtectedPropertyMutex(uint64_t* handle) {
  using Query = uint32_t (*)(uint64_t*);
  auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(nullptr),
      "gesher_protected_property_mutex"));
  return query ? query(handle) : ERROR_ACCESS_DENIED;
}

uint32_t ProtectedLogMutex(uint64_t* handle) {
  using Query = uint32_t (*)(uint64_t*);
  auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(nullptr),
      "gesher_protected_log_mutex"));
  return query ? query(handle) : ERROR_ACCESS_DENIED;
}

uint32_t ArchiveProtectedLegacyKeys(const std::u16string& data_directory,
    const std::u16string& archive_root, const std::u16string& binding) try {
  if (!ProtectedRuntimeIsSystemServer()) return ERROR_ACCESS_DENIED;
  std::vector<std::byte> payload;
  if (!wire::Append(&payload, data_directory) || !wire::Append(&payload, archive_root) ||
      !wire::Append(&payload, binding)) return ERROR_INVALID_PARAMETER;
  wire::Request request{};
  request.operation = wire::Operation::kArchiveLegacyKeys;
  request.pid = GetCurrentProcessId();
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return GetLastError();
  request.start_time = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
  wire::Reply reply{};
  return Call(request, payload, &reply);
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

uint32_t ProtectedUsbObservation(UsbObservationKind kind, std::wstring_view path,
    std::vector<std::byte>* output) try {
  if (!output || !output->empty()) return ERROR_INVALID_PARAMETER;
  if (!ProtectedRuntimeIsSystemServer()) return ERROR_ACCESS_DENIED;
  const bool needs_path = kind == UsbObservationKind::Inspect || kind == UsbObservationKind::Version;
  if ((kind != UsbObservationKind::Paths && kind != UsbObservationKind::Inspect &&
       kind != UsbObservationKind::Version && kind != UsbObservationKind::Available) ||
      (needs_path ? path.empty() : !path.empty()) || path.find(L'\0') != std::wstring_view::npos) return ERROR_INVALID_PARAMETER;
  std::vector<std::byte> payload;
  if (needs_path && !wire::Append(&payload, std::u16string(path.begin(), path.end()))) {
    return ERROR_FILENAME_EXCED_RANGE;
  }
  wire::Request request{};
  request.operation = wire::Operation::kUsbObservation;
  request.flags = static_cast<uint32_t>(kind);
  request.pid = GetCurrentProcessId();
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return GetLastError();
  request.start_time = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
  wire::Reply reply{};
  const DWORD status = Call(request, payload, &reply);
  if (status != ERROR_SUCCESS) return status;
  struct Close { void operator()(void* value) const { if (value) CloseHandle(value); } };
  const std::unique_ptr<void, Close> section(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(reply.observation_section)));
  void* view = MapViewOfFile(section.get(), FILE_MAP_READ, 0, 0, reply.observation_bytes);
  if (!view) return GetLastError();
  struct Unmap { void operator()(void* value) const { if (value) UnmapViewOfFile(value); } };
  const std::unique_ptr<void, Unmap> mapped(view);
  const auto* begin = static_cast<const std::byte*>(view);
  output->assign(begin, begin + reply.observation_bytes);
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

uint32_t ProtectedResolveDesktopProxy(const std::u16string& url, std::u16string* result) try {
  if (!result || url.empty() || url.size() > 8192 || url.find(u'\0') != url.npos) return ERROR_INVALID_PARAMETER;
  using Resolve = uint32_t (*)(const char16_t*, uint32_t, char16_t*, uint32_t, uint32_t*);
  const auto resolve = reinterpret_cast<Resolve>(GetProcAddress(GetModuleHandleW(nullptr), "gesher_protected_resolve_proxy"));
  if (!resolve) return ERROR_ACCESS_DENIED;
  std::u16string buffer(32768, u'\0'); uint32_t written = 0;
  const DWORD status = resolve(url.data(), static_cast<uint32_t>(url.size()), buffer.data(), static_cast<uint32_t>(buffer.size()), &written);
  if (status == ERROR_SUCCESS) { if (written > buffer.size()) return ERROR_INVALID_DATA; buffer.resize(written); *result = std::move(buffer); }
  return status;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

bool ProtectedDesktopProcessAlive(uint32_t pid, uint64_t birth) {
  if (!pid || !birth) return false;
  wire::Request request{}; request.operation = wire::Operation::kDesktopProcessAlive;
  request.pid = pid; request.start_time = birth;
  wire::Reply reply{}; return Call(request, {}, &reply) == ERROR_SUCCESS && reply.running == 1;
}

uint32_t ProtectedRefreshDesktopResources() {
  wire::Request request{}; request.operation = wire::Operation::kRefreshDesktopResources;
  wire::Reply reply{}; return Call(request, {}, &reply);
}

uint32_t ProtectedOpenControlPanel() {
  wire::Request request{}; request.operation = wire::Operation::kOpenControlPanel;
  wire::Reply reply{}; return Call(request, {}, &reply);
}

uint32_t ProtectedInitializeResources(ProtectedStartupResources* resources) {
  if (!resources) return ERROR_INVALID_PARAMETER;
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return GetLastError();
  wire::Request request{};
  request.operation = wire::Operation::kInitialize;
  request.pid = GetCurrentProcessId();
  request.start_time = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
  wire::Reply reply{};
  const DWORD result = Call(request, {}, &reply);
  if (result == ERROR_SUCCESS) {
    for (size_t i = 0; i < 3; ++i) resources->standard_handles[i] = reply.standard_handles[i];
    resources->block_pipe = reply.block_pipe;
    resources->block_gate = reply.block_gate;
    resources->block_revoked = reply.block_revoked;
    resources->signal_section = reply.signal_section;
    resources->signal_event = reply.signal_event;
  }
  return result;
}
uint32_t ProtectedEnrollFork(void* process) {
  if (!process || process == INVALID_HANDLE_VALUE) return ERROR_INVALID_PARAMETER;
  FILETIME created{}, exited{}, kernel{}, user{};
  const DWORD pid = GetProcessId(process);
  if (!pid || !GetProcessTimes(process, &created, &exited, &kernel, &user)) return GetLastError();
  const uint64_t birth = (uint64_t{created.dwHighDateTime} << 32) | created.dwLowDateTime;
  wire::Request request{}; request.operation = wire::Operation::kEnrollFork;
  request.standard_handles[0] = reinterpret_cast<uintptr_t>(process);
  wire::Reply reply{};
  const DWORD status = Call(request, {}, &reply);
  if (status != ERROR_SUCCESS) return status;
  return reply.pid == pid && reply.start_time == birth ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}
uint32_t ProtectedRuntimeAfterFork(ProtectedStartupResources* resources) {
  using Reset = uint32_t (*)();
  const auto reset = reinterpret_cast<Reset>(GetProcAddress(GetModuleHandleW(nullptr),
      "gesher_protected_runtime_after_fork"));
  if (!reset) return ERROR_ACCESS_DENIED;
  const DWORD status = reset();
  return status == ERROR_SUCCESS ? ProtectedInitializeResources(resources) : status;
}

uint32_t StartProtectedRuntime(const std::u16string& apk_path) {
  if (apk_path.empty() || apk_path.size() >= 30000 || apk_path.find(u'\0') != std::u16string::npos) {
    return ERROR_INVALID_PARAMETER;
  }
  PWSTR folder = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFilesX64, KF_FLAG_DONT_VERIFY, nullptr, &folder))) {
    return ERROR_PATH_NOT_FOUND;
  }
  std::wstring executable = std::wstring(folder) + L"\\Gesher Raw USB Broker\\gesher-usb-authority.exe";
  CoTaskMemFree(folder);
  const std::wstring path(reinterpret_cast<const wchar_t*>(apk_path.data()), apk_path.size());
  const std::wstring arguments = L"launch-apk " + Quote(path);
  SHELLEXECUTEINFOW launch{};
  launch.cbSize = sizeof(launch);
  launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
  launch.lpVerb = L"runas";
  launch.lpFile = executable.c_str();
  launch.lpParameters = arguments.c_str();
  launch.nShow = SW_HIDE;
  if (!ShellExecuteExW(&launch)) return GetLastError();
  if (!launch.hProcess) return ERROR_INVALID_HANDLE;
  // Reader/access selection is an explicit user interaction. Its duration is
  // the user's choice; the elevated helper separately bounds service startup
  // after consent and exits only with the actual launch result.
  const DWORD waited = WaitForSingleObject(launch.hProcess, INFINITE);
  DWORD code = ERROR_TIMEOUT;
  if (waited == WAIT_OBJECT_0 && !GetExitCodeProcess(launch.hProcess, &code)) code = GetLastError();
  if (waited == WAIT_FAILED) code = GetLastError();
  CloseHandle(launch.hProcess);
  return code;
}

uint32_t ProtectedSpawn(const ProtectedSpawnSpec& spec, ProtectedChild* child) try {
  if (!child || child->pid || child->start_time || spec.environment.size() > 32 ||
      !wire::ValidInstallationOwner(std::u16string_view(spec.installation_owner))) {
    return ERROR_INVALID_PARAMETER;
  }
  std::vector<std::byte> payload;
  for (const auto* value : {&spec.package_name, &spec.process_name, &spec.apk_path,
                            &spec.apk_sha256, &spec.signer_sha256, &spec.installation_owner}) {
    if (!wire::Append(&payload, *value)) return ERROR_INVALID_PARAMETER;
  }
  std::vector<wire::CodeArchive> archives;
  for (const auto& [file, digest] : spec.archives) archives.push_back({file, digest});
  if (!wire::AppendArchiveSet(&payload, archives)) return ERROR_INVALID_PARAMETER;
  for (const auto& entry : spec.environment) {
    if (!wire::Append(&payload, entry)) return ERROR_INVALID_PARAMETER;
  }
  wire::Request request{};
  request.operation = wire::Operation::kSpawn;
  request.uid = spec.uid;
  request.target_sdk = spec.target_sdk;
  request.start_sequence = spec.start_sequence;
  wire::Reply reply{};
  const DWORD status = Call(request, payload, &reply);
  if (status == ERROR_SUCCESS) *child = {reply.pid, reply.start_time};
  return status;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

uint32_t ProtectedSpawnCompiler(const ProtectedCompilerSpec& spec, ProtectedCompilerChild* child) try {
  if (!ProtectedRuntimeIsSystemServer() || !child || child->pid || child->wait_handle ||
      child->start_time || spec.arguments.empty() || spec.arguments.size() > 128 ||
      !wire::ValidInstallationOwner(std::u16string_view(spec.identity.installation_owner)) ||
      (spec.tool != u"dex2oat" && spec.tool != u"profman")) return ERROR_INVALID_PARAMETER;
  std::vector<std::byte> payload;
  for (const auto* value : {&spec.identity.package_name, &spec.identity.process_name, &spec.identity.apk_path,
      &spec.identity.apk_sha256, &spec.identity.signer_sha256, &spec.identity.installation_owner})
    if (!wire::Append(&payload, *value)) return ERROR_INVALID_PARAMETER;
  std::vector<wire::CodeArchive> archives;
  for (const auto& [file, digest] : spec.identity.archives) archives.push_back({file, digest});
  if (!wire::AppendArchiveSet(&payload, archives) || !wire::Append(&payload, spec.tool)) return ERROR_INVALID_PARAMETER;
  const auto append_number = [&](uint32_t number) {
    const auto wide = std::to_wstring(number);
    return wire::Append(&payload, std::u16string(wide.begin(), wide.end()));
  };
  if (!append_number(spec.memory_mib) || !append_number(spec.cpu_rate) ||
      !append_number(static_cast<uint32_t>(spec.arguments.size()))) return ERROR_INVALID_PARAMETER;
  for (const auto& argument : spec.arguments)
    if (!wire::Append(&payload, argument)) return ERROR_INVALID_PARAMETER;
  wire::Request request{}; request.operation = wire::Operation::kSpawnCompiler;
  wire::Reply reply{};
  const DWORD status = Call(request, payload, &reply);
  if (status != ERROR_SUCCESS) return status;
  if (!reply.wait_handle || reply.wait_handle > UINTPTR_MAX || !reply.pid || !reply.start_time)
    return ERROR_INVALID_DATA;
  *child = {reply.pid, reply.start_time, reply.wait_handle};
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

namespace {
uint32_t InstallationRequest(wire::Operation operation, const std::u16string& package,
    const std::u16string& owner, uint64_t stop_through, uint32_t flags = 0) {
  if (!ProtectedRuntimeIsSystemServer() || !wire::ValidInstallationOwner(std::u16string_view(owner)))
    return ERROR_ACCESS_DENIED;
  std::vector<std::byte> payload;
  if (!wire::Append(&payload, package) || !wire::Append(&payload, owner)) return ERROR_INVALID_PARAMETER;
  wire::Request request{};
  request.operation = operation;
  request.start_sequence = stop_through; request.flags = flags;
  wire::Reply reply{};
  return Call(request, payload, &reply);
}
}
uint32_t ProtectedPrepareIsolation(const std::u16string& package, const std::u16string& owner, bool desktop) {
  return InstallationRequest(wire::Operation::kPrepareIsolation, package, owner, 0, desktop ? 1u : 0u);
}
uint32_t ProtectedCommitIsolation(const std::u16string& package, const std::u16string& owner, bool desktop) {
  return InstallationRequest(wire::Operation::kCommitIsolation, package, owner, 0, desktop ? 1u : 0u);
}
uint32_t ProtectedRetireInstallation(const std::u16string& package, const std::u16string& owner) {
  return InstallationRequest(wire::Operation::kRetireInstallation, package, owner, 0);
}
uint32_t ProtectedChangeInstallation(const std::u16string& package, const std::u16string& owner, bool revoke) {
  return InstallationRequest(revoke ? wire::Operation::kRevokeInstallation : wire::Operation::kRestoreInstallation,
      package, owner, 0);
}
uint32_t ProtectedStopInstallation(const std::u16string& package, const std::u16string& owner, uint64_t stop_through) {
  return InstallationRequest(wire::Operation::kStopInstallation, package, owner, stop_through);
}

uint32_t ProtectedChildStatus(uint32_t pid, uint64_t start_time, uint32_t* exit_code, bool* running) {
  if (!pid || !start_time || !exit_code || !running) return ERROR_INVALID_PARAMETER;
  wire::Request request{};
  request.operation = wire::Operation::kStatus;
  request.pid = pid;
  request.start_time = start_time;
  wire::Reply reply{};
  const DWORD status = Call(request, {}, &reply);
  if (status == ERROR_SUCCESS) { *exit_code = reply.exit_code; *running = reply.running != 0; }
  return status;
}

uint32_t ProtectedKill(uint32_t pid, uint64_t start_time) {
  if (!pid || !start_time) return ERROR_INVALID_PARAMETER;
  wire::Request request{};
  request.operation = wire::Operation::kKill;
  request.pid = pid;
  request.start_time = start_time;
  wire::Reply reply{};
  return Call(request, {}, &reply);
}

uint32_t ProtectedSignal(uint32_t pid, uint64_t start_time, int signal) {
  if (!pid || !start_time || signal < 0 || signal > 64) return ERROR_INVALID_PARAMETER;
  wire::Request request{};
  request.operation = wire::Operation::kSignal;
  request.pid = pid;
  request.start_time = start_time;
  request.flags = static_cast<uint32_t>(signal);
  wire::Reply reply{};
  return Call(request, {}, &reply);
}

extern "C" __declspec(dllexport) uint32_t gesher_protected_runtime_signal_child(uint32_t pid, int signal) {
  uint64_t time = 0;
  {
    auto& state = Local();
    std::lock_guard lock(state.mutex);
    const auto found = state.children.find(pid);
    if (!state.initialized || found == state.children.end()) return ERROR_ACCESS_DENIED;
    time = found->second;
  }
  return ProtectedSignal(pid, time, signal);
}

uint32_t ProtectedSignalChild(uint32_t pid, int signal) {
  using Signal = uint32_t (*)(uint32_t, int);
  auto function = reinterpret_cast<Signal>(GetProcAddress(GetModuleHandleW(nullptr),
                                                         "gesher_protected_runtime_signal_child"));
  return function ? function(pid, signal) : ERROR_ACCESS_DENIED;
}

uint32_t ProtectedGrantBlock(uint32_t pid, uint64_t start_time,
    const std::u16string& device_interface, bool allow_write, uint32_t lifetime_milliseconds) {
  if (!pid || !start_time || !lifetime_milliseconds || lifetime_milliseconds > 3600000) {
    return ERROR_INVALID_PARAMETER;
  }
  std::vector<std::byte> payload;
  if (!wire::Append(&payload, device_interface)) return ERROR_INVALID_PARAMETER;
  wire::Request request{};
  request.operation = wire::Operation::kGrantBlock;
  request.pid = pid;
  request.start_time = start_time;
  request.flags = allow_write ? 1 : 0;
  request.lifetime_milliseconds = lifetime_milliseconds;
  wire::Reply reply{};
  return Call(request, payload, &reply);
}

uint32_t ProtectedRevokeBlock(uint32_t pid, uint64_t start_time) {
  if (!pid || !start_time) return ERROR_INVALID_PARAMETER;
  wire::Request request{};
  request.operation = wire::Operation::kRevokeBlock;
  request.pid = pid;
  request.start_time = start_time;
  wire::Reply reply{};
  return Call(request, {}, &reply);
}

uint32_t ProtectedSpawnCommand(const ProtectedCommandSpec& spec, ProtectedCommandChild* child) try {
  if (!child || child->pid || child->start_time || child->wait_handle || spec.arguments.empty() ||
      spec.arguments.size() > 128 || spec.environment.size() > 32) return ERROR_INVALID_PARAMETER;
  std::vector<std::byte> payload;
  if (!wire::Append(&payload, spec.working_directory) ||
      !wire::Append(&payload, std::u16string(1, static_cast<char16_t>(spec.arguments.size())))) {
    return ERROR_INVALID_PARAMETER;
  }
  for (const auto& item : spec.arguments) if (!wire::Append(&payload, item)) return ERROR_INVALID_PARAMETER;
  for (const auto& item : spec.environment) if (!wire::Append(&payload, item)) return ERROR_INVALID_PARAMETER;
  wire::Request request{};
  request.operation = wire::Operation::kSpawnCommand;
  request.flags = spec.privileged_root ? 1 : 0;
  for (size_t i = 0; i < 3; ++i) request.standard_handles[i] = spec.standard_handles[i];
  wire::Reply reply{};
  const DWORD status = Call(request, payload, &reply);
  if (status == ERROR_SUCCESS) *child = {reply.pid, reply.start_time, reply.wait_handle};
  return status;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}  // namespace gesher::usb_storage

#ifdef GESHER_FORK_LOCK
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::usb_storage::Local().mutex);
#endif
