// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include "binder_transport.h"

#include "../../binder/protected_client_startup.h"
#include "../../binder/protected_data_pipe.h"
#ifdef GESHER
#include <gesher/fork.h>
#endif

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <iterator>
#include <mutex>

namespace gesher {
namespace {

constexpr size_t kLocatorCapacity = std::size(binder::data_pipe::kLocatorPrefix) +
    binder::data_pipe::kLocatorHexDigits;
struct RoutingState {
  std::mutex mutex;
  bool sealed = false;
  bool protected_mode = false;
  wchar_t locator[kLocatorCapacity]{};
  binder::ProtectedDataEndpoint endpoint{};
  // Where the route was first queried, kept to name an early caller when the
  // native startup option later finds the route already sealed.
  void* sealed_by[8]{};
  USHORT sealed_frames = 0;
};

void ReportEarlySeal(const RoutingState& state) {
  std::fprintf(stderr, "binder: route was sealed before protected startup configuration by:\n");
  for (USHORT i = 0; i < state.sealed_frames; ++i) {
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(state.sealed_by[i]), &module) && module) {
      DWORD length = GetModuleFileNameW(module, name, MAX_PATH);
      if (length == 0 || length >= MAX_PATH) name[0] = L'?', name[1] = 0;
    }
    const wchar_t* leaf = name;
    for (const wchar_t* at = name; *at; ++at) if (*at == L'\\' || *at == L'/') leaf = at + 1;
    std::fprintf(stderr, "  #%u %ls+0x%llx\n", static_cast<unsigned>(i), leaf,
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(state.sealed_by[i]) -
                                        reinterpret_cast<uintptr_t>(module)));
  }
}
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
                                     std::string_view desktop_session) {
  constexpr size_t name_length = kLocatorCapacity - 1;
  DWORD authority = 0, desktop = 0;
  if (name.size() != name_length || !ParseId(authority_pid, &authority) ||
      !ParseId(desktop_session, &desktop)) { SetLastError(ERROR_INVALID_PARAMETER); return false; }
  wchar_t wide[name_length];
  std::copy(name.begin(), name.end(), wide);
  const DWORD status = ConfigureProtectedBinder({std::wstring_view(wide, name_length), authority, 0, desktop});
  SetLastError(status);
  return status == ERROR_SUCCESS;
}

DWORD ConfigureProtectedBinder(const binder::ProtectedDataEndpoint& routing) {
  auto* state = Owner();
  if (!state) return ERROR_PROC_NOT_FOUND;
  std::lock_guard lock(state->mutex);
  if (state->sealed) { ReportEarlySeal(*state); return ERROR_ALREADY_INITIALIZED; }
  state->sealed = state->protected_mode = true;
  if (!binder::data_pipe::ValidLocator(routing.locator) ||
      routing.authority_pid == 0 || routing.authority_session != 0) return ERROR_INVALID_PARAMETER;
  std::copy(routing.locator.begin(), routing.locator.end(), state->locator);
  state->endpoint = routing;
  state->endpoint.locator = std::wstring_view(state->locator, routing.locator.size());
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
  if (!state->sealed)
    state->sealed_frames = RtlCaptureStackBackTrace(0, static_cast<DWORD>(std::size(state->sealed_by)),
                                                    state->sealed_by, nullptr);
  state->sealed = true;
  return state->protected_mode ? &state->endpoint : nullptr;
}

HANDLE OpenProtectedBinder(const binder::ProtectedDataEndpoint& routing) {
  HANDLE pipe = nullptr;
  for (int attempt = 0; attempt < 50; ++attempt) {
    const DWORD status = binder::OpenProtectedDataPipe(routing, &pipe);
    if (status == ERROR_SUCCESS) return pipe;
    if (status != ERROR_PIPE_BUSY) break;
    // The sealed name is NUL terminated. Wait only for a busy instance of
    // this same endpoint, and authenticate the handle after each open.
    if (!WaitNamedPipeW(routing.locator.data(), 100) && GetLastError() != ERROR_SEM_TIMEOUT) {
      break;
    }
  }
  return INVALID_HANDLE_VALUE;
}

}  // namespace gesher

#ifdef GESHER_FORK_LOCK
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::g_routing.mutex);
#endif
