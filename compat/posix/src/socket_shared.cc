#include "socket_shared.h"

#include <bcrypt.h>
#include <array>
#include <cstring>
#include <cwchar>
#include <new>
#include <utility>

namespace gesher::socket_shared {

namespace {
thread_local unsigned gate_depth = 0;
thread_local void (*after_gates)() = nullptr;
using QueryObject = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
QueryObject ObjectQuery() {
  static const auto query = reinterpret_cast<QueryObject>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject")));
  return query;
}

DWORD StatusError(LONG status) {
  using Convert = ULONG(NTAPI*)(LONG);
  static const auto convert = reinterpret_cast<Convert>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError")));
  return convert ? convert(status) : ERROR_GEN_FAILURE;
}

struct BasicInformation {
  ULONG attributes;
  ACCESS_MASK granted_access;
  ULONG handle_count, pointer_count;
  ULONG reserved[10];
};

DWORD CheckGate(HANDLE gate) {
  const auto query = ObjectQuery();
  if (!query) return ERROR_NOT_SUPPORTED;
  BasicInformation basic{};
  LONG status = query(gate, 0, &basic, sizeof(basic), nullptr);
  if (status < 0) return StatusError(status);
  constexpr ACCESS_MASK needed = SYNCHRONIZE | MUTEX_MODIFY_STATE;
  if ((basic.granted_access & needed) != needed) return ERROR_ACCESS_DENIED;
  // ObjectTypeInformation begins with UNICODE_STRING. The NT mutex type is
  // Mutant. Reject an event/semaphore/other waitable object before admission.
  struct UnicodeString { USHORT length, capacity; wchar_t* data; };
  alignas(UnicodeString) std::array<unsigned char, 1024> bytes{};
  status = query(gate, 2, bytes.data(), static_cast<ULONG>(bytes.size()), nullptr);
  if (status < 0) return StatusError(status);
  const auto* name = reinterpret_cast<const UnicodeString*>(bytes.data());
  constexpr wchar_t type[] = L"Mutant";
  constexpr size_t length = sizeof(type) - sizeof(wchar_t);
  const uintptr_t begin = reinterpret_cast<uintptr_t>(bytes.data());
  const uintptr_t text = reinterpret_cast<uintptr_t>(name->data);
  if (name->length != length || text < begin || text - begin > bytes.size() - length ||
      std::wmemcmp(name->data, type, length / sizeof(wchar_t)) != 0) return ERROR_INVALID_HANDLE;
  return ERROR_SUCCESS;
}
}  // namespace

DWORD View::Attach(State* state, HANDLE gate, std::shared_ptr<View>* view) {
  View* value = new (std::nothrow) View(state, gate);
  if (!value) {
    CloseHandle(gate);
    UnmapViewOfFile(state);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  try {
    // shared_ptr deletes value if allocating its control block fails.
    *view = std::shared_ptr<View>(value);
  } catch (const std::bad_alloc&) {
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  return ERROR_SUCCESS;
}

DWORD View::Create(uint32_t native_family, uint32_t native_type, uint64_t flags,
                   HANDLE* capability, std::shared_ptr<View>* view) {
  if (!capability || !view || native_family == 0 || native_type == 0 || (flags & ~kKnownFlags) != 0)
    return ERROR_INVALID_PARAMETER;
  *capability = nullptr;
  view->reset();
  Identity identity{};
  if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&identity),
                                    sizeof(identity), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) || identity.Empty())
    return ERROR_GEN_FAILURE;
  HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                      0, sizeof(State), nullptr);
  if (!section) return GetLastError();
  auto* state = static_cast<State*>(MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE,
                                                 0, 0, sizeof(State)));
  if (!state) {
    const DWORD error = GetLastError();
    CloseHandle(section);
    return error;
  }
  std::memset(state, 0, sizeof(*state));
  state->magic = kMagic;
  state->version = kVersion;
  state->size = sizeof(State);
  state->endpoint = identity;
  state->native_family = native_family;
  state->native_type = native_type;
  Write(&state->flags, flags);
  // Explicit duplication preserves this gate across AppContainer namespaces.
  HANDLE gate = CreateMutexExW(nullptr, nullptr, 0, SYNCHRONIZE | MUTEX_MODIFY_STATE);
  if (!gate) {
    const DWORD error = GetLastError();
    UnmapViewOfFile(state);
    CloseHandle(section);
    return error;
  }
  const DWORD error = Attach(state, gate, view);
  if (error != ERROR_SUCCESS) {
    CloseHandle(section);
    return error;
  }
  *capability = section;
  return ERROR_SUCCESS;
}

DWORD View::Map(HANDLE capability, HANDLE gate, std::shared_ptr<View>* view) {
  if (!view || !capability || capability == INVALID_HANDLE_VALUE || !gate || gate == INVALID_HANDLE_VALUE)
    return ERROR_INVALID_PARAMETER;
  view->reset();
  if (const DWORD error = CheckGate(gate); error != ERROR_SUCCESS) return error;
  auto* state = static_cast<State*>(MapViewOfFile(capability, FILE_MAP_READ | FILE_MAP_WRITE,
                                                 0, 0, sizeof(State)));
  if (!state) return GetLastError();
  if (state->magic != kMagic || state->version != kVersion || state->size != sizeof(State) ||
      state->endpoint.Empty() || state->native_family == 0 || state->native_type == 0 ||
      (Read(&state->flags) & ~kKnownFlags) != 0) {
    UnmapViewOfFile(state);
    return ERROR_INVALID_DATA;
  }
  HANDLE own_gate = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), gate, GetCurrentProcess(), &own_gate,
                       SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, 0)) {
    const DWORD error = GetLastError();
    UnmapViewOfFile(state);
    return error;
  }
  return Attach(state, own_gate, view);
}

View::~View() {
  const DWORD saved = GetLastError();
  CloseHandle(gate_);
  UnmapViewOfFile(state_);
  SetLastError(saved);
}

void View::ChangeFlags(uint64_t clear, uint64_t set) {
  ChangeBits(&state_->flags, clear, set);
}

Linger View::GetLinger() const {
  const uint64_t value = Read(&state_->linger);
  return {(value & (1ull << 32)) != 0, static_cast<int32_t>(static_cast<uint32_t>(value))};
}

void View::SetLinger(bool enabled, int32_t seconds) {
  uint64_t previous = Read(&state_->linger);
  for (;;) {
    const uint64_t changed = enabled ? (1ull << 32) | static_cast<uint32_t>(seconds)
                                    : previous & UINT32_MAX;
    if (CompareExchange(&state_->linger, &previous, changed)) return;
  }
}

Gate::Gate(std::shared_ptr<View> view, DWORD timeout) : view_(std::move(view)) {
  if (!view_) return;
  const DWORD wait = WaitForSingleObject(view_->gate_, timeout);
  if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
    error_ = ERROR_SUCCESS;
    abandoned_ = wait == WAIT_ABANDONED;
    ++gate_depth;
  } else {
    error_ = wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
  }
}

Gate::~Gate() {
  if (error_ != ERROR_SUCCESS) return;
  const DWORD saved = GetLastError();
  ReleaseMutex(view_->gate_);
  --gate_depth;
  if (gate_depth == 0 && after_gates != nullptr) {
    auto callback = after_gates;
    after_gates = nullptr;
    callback();
  }
  SetLastError(saved);
}

void RunAfterGates(void (*callback)()) {
  if (gate_depth == 0) callback();
  else after_gates = callback;
}

DWORD DuplicateCapability(HANDLE source, HANDLE target_process, HANDLE* result, bool inherit) {
  if (!result || !source || source == INVALID_HANDLE_VALUE || !target_process)
    return ERROR_INVALID_PARAMETER;
  *result = nullptr;
  return DuplicateHandle(GetCurrentProcess(), source, target_process, result, 0,
                         inherit ? TRUE : FALSE, DUPLICATE_SAME_ACCESS)
             ? ERROR_SUCCESS : GetLastError();
}

DWORD CapabilityHandleCount(HANDLE capability, uint32_t* count) {
  if (!count || !capability || capability == INVALID_HANDLE_VALUE) return ERROR_INVALID_PARAMETER;
  *count = 0;
  BasicInformation information{};
  const auto query = ObjectQuery();
  if (!query) return ERROR_NOT_SUPPORTED;
  ULONG length = 0;
  const LONG status = query(capability, 0, &information, sizeof(information), &length);
  if (status < 0) return StatusError(status);
  *count = information.handle_count;
  return ERROR_SUCCESS;
}

DWORD SameObject(HANDLE first, HANDLE second, bool* same) {
  if (!same || !first || !second || first == INVALID_HANDLE_VALUE || second == INVALID_HANDLE_VALUE)
    return ERROR_INVALID_PARAMETER;
  *same = false;
  using Compare = BOOL(WINAPI*)(HANDLE, HANDLE);
  static const auto compare = reinterpret_cast<Compare>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles")));
  if (!compare) return ERROR_NOT_SUPPORTED;
  SetLastError(ERROR_SUCCESS);
  if (compare(first, second)) { *same = true; return ERROR_SUCCESS; }
  const DWORD error = GetLastError();
  if (error == ERROR_NOT_SAME_OBJECT) return ERROR_SUCCESS;
  return error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error;
}

}  // namespace gesher::socket_shared
