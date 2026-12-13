// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Explicit shared-state/native-socket boundary for the Binder output fixture.
// Binder import, translation, staging, rollback and cleanup stay production
// code. This adapter maps actual section/file storage and duplicates actual
// gate handles; it does not stand in for the separately tested shared module.
#pragma once

#include "socket_shared_wire.h"
#ifndef _WIN32
#include <sys/mman.h>
#include <sys/stat.h>
constexpr DWORD ERROR_SUCCESS = 0, ERROR_INVALID_HANDLE = 6, ERROR_INVALID_DATA = 13;
constexpr DWORD ERROR_NOT_ENOUGH_MEMORY = 8, ERROR_NOT_SUPPORTED = 50;
inline HANDLE GetCurrentProcess() { return HostProcess(); }
#endif

namespace gesher::socket_shared {

inline uint64_t Read(const volatile uint64_t* value) {
#ifdef _WIN32
  return static_cast<uint64_t>(InterlockedCompareExchange64(
      reinterpret_cast<volatile LONG64*>(const_cast<volatile uint64_t*>(value)), 0, 0));
#else
  return __atomic_load_n(value, __ATOMIC_ACQUIRE);
#endif
}

inline DWORD SameObject(HANDLE first, HANDLE second, bool* same) {
  *same = false;
#ifdef _WIN32
  using Compare = BOOL(WINAPI*)(HANDLE, HANDLE);
  static const auto compare = reinterpret_cast<Compare>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles")));
  if (!compare) return ERROR_NOT_SUPPORTED;
  *same = compare(first, second) != FALSE;
#else
  struct stat a{}, b{};
  if (fstat(HostFd(first), &a) != 0 || fstat(HostFd(second), &b) != 0) return ERROR_INVALID_HANDLE;
  *same = a.st_dev == b.st_dev && a.st_ino == b.st_ino && (a.st_mode & S_IFMT) == (b.st_mode & S_IFMT);
#endif
  return ERROR_SUCCESS;
}

class View {
 public:
  View(State* state, HANDLE gate) : state_(state), gate_(gate) {}
  ~View() {
    CloseHandle(gate_);
#ifdef _WIN32
    UnmapViewOfFile(state_);
#else
    munmap(state_, sizeof(State));
#endif
  }
  State* Data() const { return state_; }
  HANDLE GateHandle() const { return gate_; }
  Identity Id() const { return state_->endpoint; }
  static DWORD Map(HANDLE section, HANDLE gate, std::shared_ptr<View>* output) {
#ifdef _WIN32
    auto* state = static_cast<State*>(MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(State)));
    if (!state) return GetLastError();
#else
    void* mapped = mmap(nullptr, sizeof(State), PROT_READ | PROT_WRITE, MAP_SHARED, HostFd(section), 0);
    if (mapped == MAP_FAILED) return ERROR_INVALID_HANDLE;
    auto* state = static_cast<State*>(mapped);
#endif
    HANDLE own_gate = nullptr;
    const bool valid = state->magic == kMagic && state->version == kVersion && state->size == sizeof(State) &&
        !state->endpoint.Empty() && DuplicateHandle(GetCurrentProcess(), gate, GetCurrentProcess(), &own_gate,
                                                   0, FALSE, DUPLICATE_SAME_ACCESS);
    if (!valid) {
#ifdef _WIN32
      UnmapViewOfFile(state);
#else
      munmap(state, sizeof(State));
#endif
      return ERROR_INVALID_DATA;
    }
    *output = std::make_shared<View>(state, own_gate);
    return ERROR_SUCCESS;
  }

 private:
  State* state_;
  HANDLE gate_;
};
}

namespace socket_boundary {
inline unsigned native_closes = 0;

inline int Close(uintptr_t native) {
  ++native_closes;
#ifdef _WIN32
  return closesocket(static_cast<SOCKET>(native));
#else
  return close(static_cast<int>(native));
#endif
}

// Actual storage and gate handles; the storage is initialized before any
// native socket is published. Metadata views own no extra section handle.
inline bool CreateState(HANDLE* section, std::shared_ptr<gesher::socket_shared::View>* view) {
  namespace shared = gesher::socket_shared;
  HANDLE gate = nullptr;
#ifdef _WIN32
  *section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(shared::State), nullptr);
  if (!*section) return false;
  gate = CreateMutexW(nullptr, FALSE, nullptr);
  auto* data = static_cast<shared::State*>(MapViewOfFile(*section, FILE_MAP_READ | FILE_MAP_WRITE,
                                                       0, 0, sizeof(shared::State)));
  if (!gate || !data) {
    if (gate) CloseHandle(gate);
    if (data) UnmapViewOfFile(data);
    CloseHandle(*section);
    *section = nullptr;
    return false;
  }
#else
  FILE* temporary = tmpfile();
  if (!temporary) return false;
  const int owned = dup(fileno(temporary));
  fclose(temporary);
  if (owned < 0) return false;
  *section = HostHandle(owned);
  int gate_pipe[2];
  if (ftruncate(owned, sizeof(shared::State)) != 0 || pipe(gate_pipe) != 0) {
    CloseHandle(*section);
    *section = nullptr;
    return false;
  }
  gate = HostHandle(gate_pipe[0]);
  close(gate_pipe[1]);
  void* mapped = mmap(nullptr, sizeof(shared::State), PROT_READ | PROT_WRITE, MAP_SHARED, owned, 0);
  if (mapped == MAP_FAILED) {
    CloseHandle(gate);
    CloseHandle(*section);
    *section = nullptr;
    return false;
  }
  auto* data = static_cast<shared::State*>(mapped);
#endif
  static std::atomic<uint64_t> identity{100};
  std::memset(data, 0, sizeof(*data));
  data->magic = shared::kMagic;
  data->version = shared::kVersion;
  data->size = sizeof(*data);
  data->endpoint = {{++identity, 0}};
  data->native_family = 2;
  data->native_type = 1;
  data->flags = shared::kUnixStreamPair | shared::kVirtualLinger;
#ifdef _WIN32
  UnmapViewOfFile(data);
#else
  munmap(data, sizeof(*data));
#endif
  const DWORD result = shared::View::Map(*section, gate, view);
  CloseHandle(gate);
  if (result == ERROR_SUCCESS) return true;
  CloseHandle(*section);
  *section = nullptr;
  return false;
}
}

namespace {
// Only the native close member is used by the extracted production helper.
struct BrokerWinsock { int (*close)(uintptr_t) = &socket_boundary::Close; };
inline const BrokerWinsock& Winsock() { static const BrokerWinsock value; return value; }
}
