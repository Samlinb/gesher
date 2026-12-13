// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include "binder_transport.h"

#include "../../binder/protected_client_startup.h"
#include "../../binder/protected_data_pipe.h"
#include <sddl.h>
#ifdef GESHER
#include <gesher/fork.h>
#endif

#include <algorithm>
#include <charconv>
#include <iterator>
#include <mutex>

namespace gesher {
namespace {

constexpr size_t kLocatorCapacity = std::size(binder::data_pipe::kLocatorPrefix) +
    binder::data_pipe::kLocatorHexDigits;
constexpr size_t kMaximumSidTextLength = 184;
struct RoutingState {
  std::mutex mutex;
  bool sealed = false;
  bool protected_mode = false;
  wchar_t locator[kLocatorCapacity]{};
  DWORD desktop_user[(SECURITY_MAX_SID_SIZE + sizeof(DWORD) - 1) / sizeof(DWORD)]{};
  binder::ProtectedDataEndpoint endpoint{};
};
constinit RoutingState g_routing;

// gesher_posix is linked into the executable and into Android DLLs. Native
// startup and the framework's Binder calls must share one sealed route.
RoutingState* Owner() {
  using Factory = RoutingState* (*)();
  const auto factory = reinterpret_cast<Factory>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(nullptr), "gesher_binder_transport_owner_v1")));
  return factory ? factory() : nullptr;
}

bool ParseId(std::string_view text, DWORD* value) {
  if (text.empty()) return false;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), *value);
  return result.ec == std::errc{} && result.ptr == text.data() + text.size() && *value != 0;
}

}  // namespace

extern "C" void gesher_binder_transport_anchor_v1() {}
extern "C" __declspec(dllexport) RoutingState* gesher_binder_transport_owner_v1() {
  return &g_routing;
}

bool ConfigureProtectedBinderStartup(std::string_view name, std::string_view authority_pid,
                                     std::string_view desktop_session, std::string_view desktop_user_sid) {
  constexpr size_t name_length = kLocatorCapacity - 1;
  DWORD authority = 0, desktop = 0;
  if (name.size() != name_length || desktop_user_sid.empty() ||
      desktop_user_sid.size() > kMaximumSidTextLength || desktop_user_sid.find('\0') != std::string_view::npos ||
      !ParseId(authority_pid, &authority) ||
      !ParseId(desktop_session, &desktop)) { SetLastError(ERROR_INVALID_PARAMETER); return false; }
  char sid_text[kMaximumSidTextLength + 1]{};
  std::copy(desktop_user_sid.begin(), desktop_user_sid.end(), sid_text);
  PSID user = nullptr;
  if (!ConvertStringSidToSidA(sid_text, &user)) return false;
  wchar_t wide[name_length];
  std::copy(name.begin(), name.end(), wide);
  const DWORD status = ConfigureProtectedBinder({std::wstring_view(wide, name_length), authority, 0, desktop, user});
  LocalFree(user);
  SetLastError(status);
  return status == ERROR_SUCCESS;
}

DWORD ConfigureProtectedBinder(const binder::ProtectedDataEndpoint& routing) {
  auto* state = Owner();
  if (!state) return ERROR_PROC_NOT_FOUND;
  std::lock_guard lock(state->mutex);
  if (state->sealed) return ERROR_ALREADY_INITIALIZED;
  state->sealed = state->protected_mode = true;
  if (!binder::data_pipe::ValidLocator(routing.locator) ||
      routing.authority_pid == 0 || routing.authority_session != 0 ||
      (routing.desktop_user && (!IsValidSid(routing.desktop_user) ||
          GetLengthSid(routing.desktop_user) > sizeof(state->desktop_user) ||
          IsWellKnownSid(routing.desktop_user, WinLocalSystemSid) ||
          IsWellKnownSid(routing.desktop_user, WinWorldSid) ||
          IsWellKnownSid(routing.desktop_user, WinAuthenticatedUserSid)))) return ERROR_INVALID_PARAMETER;
  if (routing.desktop_user && !CopySid(static_cast<DWORD>(sizeof(state->desktop_user)),
                                      state->desktop_user, routing.desktop_user)) {
    return GetLastError();
  }
  std::copy(routing.locator.begin(), routing.locator.end(), state->locator);
  state->endpoint = routing;
  state->endpoint.locator = std::wstring_view(state->locator, routing.locator.size());
  state->endpoint.desktop_user = routing.desktop_user ? state->desktop_user : nullptr;
  return ERROR_SUCCESS;
}

const binder::ProtectedDataEndpoint* ProtectedBinderEndpoint() {
  auto* state = Owner();
  if (!state) {
    // A missing executable owner is a broken runtime, never permission to
    // fall back to the ordinary user-controlled discovery route.
    static const binder::ProtectedDataEndpoint unavailable{};
    return &unavailable;
  }
  std::lock_guard lock(state->mutex);
  state->sealed = true;
  return state->protected_mode ? &state->endpoint : nullptr;
}

HANDLE OpenProtectedBinder(const binder::ProtectedDataEndpoint& routing) {
  HANDLE pipe = nullptr;
  DWORD status = ERROR_PIPE_BUSY;
  for (int attempt = 0; attempt < 50; ++attempt) {
    status = binder::OpenProtectedDataPipe(routing, &pipe);
    if (status == ERROR_SUCCESS) return pipe;
    if (status != ERROR_PIPE_BUSY) break;
    // The sealed name is NUL terminated. Wait only for a busy instance of
    // this same endpoint, and authenticate the handle after each open.
    if (!WaitNamedPipeW(routing.locator.data(), 100)) {
      const DWORD wait_error = GetLastError();
      if (wait_error != ERROR_SEM_TIMEOUT) {
        status = wait_error;
        break;
      }
    }
  }
  SetLastError(status);
  return INVALID_HANDLE_VALUE;
}

}  // namespace gesher

#ifdef GESHER_FORK_LOCK
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::g_routing.mutex);
#endif
