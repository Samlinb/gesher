// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "private_device_control.h"
#include "private_device_wire.h"
#include <winsvc.h>
#include <algorithm>
#include <new>

namespace gesher::usb_storage {
namespace {
struct Handle {
  HANDLE value = nullptr;
  ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct Service {
  SC_HANDLE value = nullptr;
  ~Service() { if (value) CloseServiceHandle(value); }
};
DWORD Running(SC_HANDLE service, DWORD* pid) {
  SERVICE_STATUS_PROCESS state{};
  DWORD bytes = 0;
  if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
      reinterpret_cast<BYTE*>(&state), sizeof(state), &bytes)) return GetLastError();
  if (bytes != sizeof(state) || state.dwServiceType != SERVICE_WIN32_OWN_PROCESS ||
      state.dwCurrentState != SERVICE_RUNNING || !state.dwProcessId)
    return ERROR_SERVICE_NOT_ACTIVE;
  *pid = state.dwProcessId;
  return ERROR_SUCCESS;
}
DWORD Transfer(HANDLE pipe, HANDLE server, void* memory, DWORD size, bool writing,
               ULONGLONG deadline) {
  auto* bytes = static_cast<BYTE*>(memory);
  Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  if (!event.value) return GetLastError();
  while (size) {
    OVERLAPPED pending{};
    pending.hEvent = event.value;
    if (!ResetEvent(event.value)) return GetLastError();
    DWORD count = 0;
    const BOOL ok = writing ? WriteFile(pipe, bytes, size, &count, &pending)
                            : ReadFile(pipe, bytes, size, &count, &pending);
    if (!ok) {
      const DWORD status = GetLastError();
      if (status != ERROR_IO_PENDING) return status;
      const HANDLE waits[] = {server, event.value};
      const ULONGLONG now = GetTickCount64();
      const DWORD remaining = deadline == 0 ? INFINITE : deadline > now ?
          static_cast<DWORD>((std::min)(deadline - now, static_cast<ULONGLONG>(MAXDWORD - 1))) : 0;
      const DWORD waited = WaitForMultipleObjects(2, waits, FALSE, remaining);
      if (waited != WAIT_OBJECT_0 + 1) {
        const DWORD failure = waited == WAIT_TIMEOUT ? ERROR_TIMEOUT :
            waited == WAIT_OBJECT_0 ? ERROR_PROCESS_ABORTED : GetLastError();
        CancelIoEx(pipe, &pending);
        // The OVERLAPPED storage must remain live until the cancellation completes.
        GetOverlappedResult(pipe, &pending, &count, TRUE);
        return failure;
      }
      if (!GetOverlappedResult(pipe, &pending, &count, FALSE)) return GetLastError();
    }
    if (!count || count > size) return ERROR_BROKEN_PIPE;
    bytes += count;
    size -= count;
  }
  return ERROR_SUCCESS;
}
}  // namespace

DWORD CallPrivateDevice(const PrivateDeviceRequest& request, PrivateDeviceReply* reply) try {
  if (!reply || !private_device_wire::Valid(request.operation, request.arguments.size()))
    return ERROR_INVALID_PARAMETER;
  std::vector<std::byte> payload;
  struct Erase { std::vector<std::byte>& bytes; ~Erase() { if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size()); } } erase{payload};
  // Prevent vector growth from leaving a freed allocation containing a secret.
  payload.reserve(runtime_wire::kMaximumPayload);
  if (request.profile.size() > 256 || !runtime_wire::Append(&payload, request.profile))
    return ERROR_INVALID_PARAMETER;
  if (request.legacy_documents_drive && (request.legacy_documents_drive < u'A' || request.legacy_documents_drive > u'Z'))
    return ERROR_INVALID_PARAMETER;
  if (!runtime_wire::Append(&payload, request.legacy_documents_drive ? std::u16string(1, request.legacy_documents_drive) : u""))
    return ERROR_INVALID_PARAMETER;
  if (!private_device_wire::ValidDisplay(request.presentation.display) ||
      !runtime_wire::Append(&payload, request.presentation.display) ||
      !runtime_wire::Append(&payload, request.presentation.surface_trace ? u"1" : u"0") ||
      !runtime_wire::Append(&payload, request.presentation.window_debug ? u"1" : u"0")) return ERROR_INVALID_PARAMETER;
  const std::u16string_view secret = request.portable_unlock ? std::u16string_view(request.portable_unlock->value) : std::u16string_view{};
  if (secret.size() > 2048 || !runtime_wire::Append(&payload, secret)) return ERROR_INVALID_PARAMETER;
  for (const auto& value : request.arguments) {
    if (!runtime_wire::Append(&payload, value)) return ERROR_INVALID_PARAMETER;
  }
  if (payload.size() > kPrivateDeviceMaximumBytes) return ERROR_BUFFER_OVERFLOW;
  Service manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
  if (!manager.value) return GetLastError();
  Service service{OpenServiceW(manager.value, L"GesherUsbAuthority", SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG)};
  if (!service.value) return GetLastError();
  DWORD expected = 0;
  DWORD status = Running(service.value, &expected);
  if (status != ERROR_SUCCESS) return status;
  Handle server{OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, expected)};
  if (!server.value) return GetLastError();
  // The protected SCM registration is the identity anchor. Querying a public
  // service does not require access to its primary token object.
  DWORD bytes = 0;
  QueryServiceConfigW(service.value, nullptr, 0, &bytes);
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes < sizeof(QUERY_SERVICE_CONFIGW) ||
      bytes > 65536) return ERROR_INVALID_DATA;
  std::vector<BYTE> configuration(bytes);
  auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(configuration.data());
  if (!QueryServiceConfigW(service.value, config, bytes, &bytes)) return GetLastError();
  if (config->dwServiceType != SERVICE_WIN32_OWN_PROCESS || !config->lpServiceStartName ||
      _wcsicmp(config->lpServiceStartName, L"LocalSystem") != 0) return ERROR_ACCESS_DENIED;
  Handle pipe;
  const ULONGLONG deadline = GetTickCount64() + 10 * 60 * 1000;
  for (;;) {
    // GENERIC_WRITE includes FILE_APPEND_DATA, which NPFS interprets as
    // FILE_CREATE_PIPE_INSTANCE. The authority grants only client data access.
    pipe.value = CreateFileW(kPrivateDevicePipe,
        FILE_GENERIC_READ | FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe.value != INVALID_HANDLE_VALUE) break;
    status = GetLastError();
    if ((status != ERROR_PIPE_BUSY && status != ERROR_FILE_NOT_FOUND) ||
        GetTickCount64() >= deadline) return status;
    if (!WaitNamedPipeW(kPrivateDevicePipe, 1000)) {
      const DWORD error = GetLastError();
      if (error != ERROR_SEM_TIMEOUT && error != ERROR_FILE_NOT_FOUND) return error;
      if (error == ERROR_FILE_NOT_FOUND) Sleep(25);
    }
    if (WaitForSingleObject(server.value, 0) != WAIT_TIMEOUT) return ERROR_PROCESS_ABORTED;
  }
  auto authenticate = [&]() -> DWORD {
    ULONG actual = 0;
    DWORD current = 0;
    if (WaitForSingleObject(server.value, 0) != WAIT_TIMEOUT) return ERROR_PROCESS_ABORTED;
    if (!GetNamedPipeServerProcessId(pipe.value, &actual)) return GetLastError();
    const DWORD checked = Running(service.value, &current);
    if (checked != ERROR_SUCCESS) return checked;
    return current == expected && actual == expected ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
  };
  if ((status = authenticate()) != ERROR_SUCCESS) return status;
  private_device_wire::Request header;
  header.operation = request.operation;
  header.count = static_cast<uint32_t>(request.arguments.size());
  header.payload_bytes = static_cast<uint32_t>(payload.size());
  status = Transfer(pipe.value, server.value, &header, sizeof(header), true, deadline);
  if (status == ERROR_SUCCESS && !payload.empty()) status = Transfer(pipe.value, server.value,
      payload.data(), static_cast<DWORD>(payload.size()), true, deadline);
  if (!payload.empty()) SecureZeroMemory(payload.data(), payload.size());
  payload.clear();
  if (request.portable_unlock) request.portable_unlock->Clear();
  private_device_wire::Reply result;
  // User operations (including a large installation or backup) have no
  // arbitrary wall-clock expiration after their bounded request transfer.
  // The retained service process still cancels this wait on authority exit.
  const ULONGLONG reply_deadline = 0;
  if (status == ERROR_SUCCESS) status = Transfer(pipe.value, server.value,
      &result, sizeof(result), false, reply_deadline);
  if (status != ERROR_SUCCESS) return status;
  if (result.magic != private_device_wire::kMagic || result.version != private_device_wire::kVersion || result.reserved ||
      static_cast<uint32_t>(result.portable_prompt) > static_cast<uint32_t>(PortableUnlockPrompt::kUnlock) ||
      result.output_bytes > kPrivateDeviceMaximumOutputBytes) return ERROR_INVALID_DATA;
  std::string output(result.output_bytes, '\0');
  if (!output.empty()) status = Transfer(pipe.value, server.value, output.data(),
      static_cast<DWORD>(output.size()), false, reply_deadline);
  if (status == ERROR_SUCCESS) status = authenticate();
  if (status != ERROR_SUCCESS) return status;
  reply->status = result.status;
  reply->portable_prompt = result.portable_prompt;
  reply->output = std::move(output);
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}  // namespace gesher::usb_storage
