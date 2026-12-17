#include "record_lock_descriptors.h"
#include "record_lock_duplicate.h"
#include "record_lock_diagnostics.h"
#include "internal.h"
#include <gesher/binder_endpoint.h>
#include <bcrypt.h>
#include <sddl.h>
#include <cstdlib>
#include <cwchar>
#include <new>
// The fork set (gesher/fork.h); absent where a host test compiles this file alone.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif

namespace gesher::record_locks {
namespace {
constexpr uint32_t kPrivateAnchor = 1;
SRWLOCK descriptor_lock = SRWLOCK_INIT;
thread_local unsigned descriptor_depth = 0;

struct Anchor {
  bool used = false, close_after_commit = false;
  HANDLE handle = nullptr;
  Owner description{};
  File file{};
};
struct Probe {
  HANDLE process = nullptr, object = nullptr;
  ProcessIdentity identity{};
};
struct LocalState {
  Registry registry;
  ProcessIdentity process{};
  std::array<Anchor, kRecordCapacity> anchors{};
  std::array<Probe, kReferenceCapacity> probes{};
  PTP_TIMER broker_sweep = nullptr;
  bool sweep_pending = false;
};
// Checked, process-owned allocation: no static destructor races other fd
// users or runs registry/anchor cleanup during CRT/VM destruction.
LocalState* local = nullptr;
bool guest_record_locks = false;  // Protected by DescriptorGuard.
int WinError() { return gesher::ErrnoFromWin32(GetLastError()); }
uint64_t Birth(const FILETIME& value) {
  return (static_cast<uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
}
bool SameProcess(const ProcessIdentity& left, const ProcessIdentity& right) {
  return left.pid == right.pid && left.created == right.created;
}
bool Alive(HANDLE process, const ProcessIdentity& expected) {
  FILETIME created{}, exited{}, kernel{}, user{};
  return GetProcessTimes(process, &created, &exited, &kernel, &user) &&
         Birth(created) == expected.created && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
}
int Initialize() {
  if (local) return 0;
  void* storage = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(LocalState));
  if (!storage) return ENOMEM;
  auto* candidate = new (storage) LocalState{};
  int error = CurrentProcessIdentity(&candidate->process);
  if (!error) error = candidate->registry.Open();
  if (error) {
    candidate->~LocalState();
    HeapFree(GetProcessHeap(), 0, storage);
    return error;
  }
  local = candidate;
  return 0;
}
void CloseProbes(size_t count) {
  for (size_t index = 0; index < count; ++index) {
    Probe& probe = local->probes[index];
    if (probe.object) CloseHandle(probe.object);
    if (probe.process && probe.process != GetCurrentProcess()) CloseHandle(probe.process);
    probe = {};
  }
}
void CancelPending() {
  for (Anchor& anchor : local->anchors) anchor.close_after_commit = false;
}
int ClosePrivate(Anchor* anchor) {
  if (!SetHandleInformation(anchor->handle, HANDLE_FLAG_PROTECT_FROM_CLOSE, 0)) return WinError();
  if (!CloseHandle(anchor->handle)) return WinError();
  *anchor = {};
  return 0;
}
int CloseCommitted() {
  int first_error = 0;
  for (Anchor& anchor : local->anchors) if (anchor.used && anchor.close_after_commit) {
    int error = ClosePrivate(&anchor);
    if (error && !first_error) first_error = error;
  }
  return first_error;
}
void RemoveAnchorReference(RegistryState* state, const Anchor& anchor) {
  size_t retained = 0;
  for (size_t index = 0; index < state->reference_count; ++index) {
    const Reference& reference = state->references[index];
    if (SameProcess(reference.process, local->process) && reference.description == anchor.description &&
        reference.file == anchor.file && reference.native_handle == reinterpret_cast<uintptr_t>(anchor.handle) &&
        reference.flags == kPrivateAnchor) continue;
    state->references[retained++] = reference;
  }
  state->reference_count = static_cast<uint32_t>(retained);
}

// Count actual protected kernel-object anchors and our exact temporary
// probes. File IDs are insufficient: all probes must compare as the SAME
// FILE_OBJECT. Recheck every owner AFTER the HandleCount snapshot; a process
// dying between an earlier probe and the count must not become a phantom
// subtracted anchor that hides a different live user alias.
bool NoUserAliases(const RegistryState& state, const Owner& owner, const File& file) {
  size_t count = 0;
  bool trustworthy = true;
  for (size_t index = 0; index < state.reference_count && trustworthy; ++index) {
    const Reference& reference = state.references[index];
    if (!(reference.description == owner) || !(reference.file == file)) continue;
    if (reference.flags != kPrivateAnchor || reference.descriptor != -1) { trustworthy = false; break; }
    bool duplicate = false;
    for (size_t earlier = 0; earlier < index; ++earlier) {
      const Reference& previous = state.references[earlier];
      if (previous.description == owner && previous.file == file && SameProcess(previous.process, reference.process) &&
          previous.native_handle == reference.native_handle) { duplicate = true; break; }
    }
    if (duplicate) continue;
    Probe& probe = local->probes[count++];
    probe.identity = reference.process;
    probe.process = SameProcess(reference.process, local->process) ? GetCurrentProcess() :
      OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, reference.process.pid);
    if (!probe.process || !Alive(probe.process, reference.process) ||
        !DuplicateHandle(probe.process, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(reference.native_handle)),
                         GetCurrentProcess(), &probe.object, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
      trustworthy = false; break;
    }
    File actual{};
    bool same = true;
    if (FileIdentity(probe.object, &actual) || !(actual == file) ||
        (count > 1 && (SameDescription(local->probes[0].object, probe.object, &same) || !same))) trustworthy = false;
  }
  uint32_t access = 0, handles = 0;
  if (!count || !trustworthy || HandleAccess(local->probes[0].object, &access, &handles)) trustworthy = false;
  if (trustworthy) {
    for (size_t index = 0; index < count; ++index) {
      if (!Alive(local->probes[index].process, local->probes[index].identity)) trustworthy = false;
    }
  }
  // Any unknown/error/race/negative accounting retains ownership. A larger
  // count includes real aliases or an uncontrolled transfer, never permission
  // to discard the owner based on registered descriptor count alone.
  bool zero = trustworthy && handles == count * 2;
  CloseProbes(count);
  return zero;
}
bool Collect(RegistryState* state, const File& file) {
  bool changed = false;
  for (size_t index = 0; index < state->reference_count; ++index) {
    Reference reference = state->references[index];
    if (!(reference.file == file) || reference.flags != kPrivateAnchor) continue;
    bool earlier = false;
    for (size_t previous = 0; previous < index; ++previous) {
      if (state->references[previous].description == reference.description && state->references[previous].file == file) {
        earlier = true; break;
      }
    }
    if (earlier || !NoUserAliases(*state, reference.description, file)) continue;
    const size_t old_count = state->locks.count;
    RemoveOwner(&state->locks, reference.description, &file);
    changed |= old_count != state->locks.count;
    for (Anchor& anchor : local->anchors) {
      if (anchor.used && anchor.description == reference.description && anchor.file == file) {
        anchor.close_after_commit = true;
      }
    }
  }
  // Remove only anchors this process will actually close after publication.
  // Foreign protected handles remain referenced until their owner cleans up
  // or confirmed process death removes them; no remote close is invented.
  for (const Anchor& anchor : local->anchors) if (anchor.used && anchor.close_after_commit) {
    RemoveAnchorReference(state, anchor);
    changed = true;
  }
  return changed;
}

bool MarkIdleBrokerAnchors() {
  bool removable = false;
  for (Anchor& anchor : local->anchors) {
    uint32_t access = 0, handles = 0;
    if (!anchor.used || anchor.close_after_commit ||
        HandleAccess(anchor.handle, &access, &handles) || handles != 1) continue;
    // This inaccessible private anchor is the FILE_OBJECT's sole handle.
    // Even an inherited or transferred descriptor would raise this count.
    anchor.close_after_commit = true;
    removable = true;
  }
  return removable;
}

void RemoveMarkedAnchors(RegistryState* state) {
  for (const Anchor& anchor : local->anchors) if (anchor.used && anchor.close_after_commit) {
    RemoveOwner(&state->locks, anchor.description, &anchor.file);
    RemoveAnchorReference(state, anchor);
  }
}

int PublishSweep(RegistryState* state) {
  RemoveMarkedAnchors(state);
  const int error = local->registry.Commit();
  if (error) CancelPending();
  return error ? error : CloseCommitted();
}

void ScheduleBrokerSweep();
void CALLBACK SweepBrokerAnchors(PTP_CALLBACK_INSTANCE, void*, PTP_TIMER) {
  DescriptorGuard guard;
  local->sweep_pending = false;
  RegistryState* state = nullptr;
  if (!CloseCommitted() && MarkIdleBrokerAnchors()) {
    if (!local->registry.Begin(&state, 100)) {
      PublishSweep(state);
      local->registry.Unlock();
    } else {
      CancelPending();
    }
  }
  ScheduleBrokerSweep();
}

void ScheduleBrokerSweep() {
  if (local->sweep_pending) return;
  bool has_anchors = false;
  for (const Anchor& anchor : local->anchors) has_anchors |= anchor.used;
  if (!has_anchors) return;
  if (!local->broker_sweep) {
    local->broker_sweep = CreateThreadpoolTimer(SweepBrokerAnchors, nullptr, nullptr);
    if (!local->broker_sweep) return;
  }
  // Run only while the broker owns OFD anchors. Guest termination can bypass
  // close notifications, including a descendant holding the last alias.
  constexpr LONGLONG kOneSecond = -10'000'000;
  const auto ticks = static_cast<ULONGLONG>(kOneSecond);
  FILETIME due{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
  SetThreadpoolTimer(local->broker_sweep, &due, 0, 100);
  local->sweep_pending = true;
}

int FreshOwner(const RegistryState& state, Owner* owner) {
  owner->kind = Ownership::kDescription;
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    uint64_t token[2]{};
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(token), sizeof(token),
                                      BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return EIO;
    if (!(token[0] || token[1])) continue;
    owner->low = token[0]; owner->high = token[1];
    bool exists = false;
    for (size_t index = 0; index < state.reference_count; ++index) {
      if (state.references[index].description == *owner) exists = true;
    }
    if (!exists) return 0;
  }
  return ENOLCK;
}
int Description(RegistryState* state, HANDLE file, const File& identity, bool create,
                Owner* owner, Anchor** allocated) {
  *allocated = nullptr;
  for (Anchor& anchor : local->anchors) if (anchor.used) {
    bool same = false;
    int error = SameDescription(anchor.handle, file, &same);
    if (error) return error;
    if (same) { *owner = anchor.description; return 0; }
  }
  // Atomic spawn registration/adoption is a separate mandatory integration
  // step. Do not infer inherited ownership from a matching disk FileId.
  int error = FreshOwner(*state, owner);
  if (error || !create) return error;
  if (state->reference_count == kReferenceCapacity) return ENOLCK;
  Anchor* slot = nullptr;
  for (Anchor& candidate : local->anchors) if (!candidate.used) { slot = &candidate; break; }
  if (!slot) return ENOLCK;
  HANDLE handle = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return WinError();
  if (!SetHandleInformation(handle, HANDLE_FLAG_INHERIT | HANDLE_FLAG_PROTECT_FROM_CLOSE, HANDLE_FLAG_PROTECT_FROM_CLOSE)) {
    error = WinError(); CloseHandle(handle); return error;
  }
  *slot = {true, false, handle, *owner, identity};
  state->references[state->reference_count++] = {*owner, identity, local->process,
    reinterpret_cast<uintptr_t>(handle), -1, kPrivateAnchor};
  *allocated = slot;
  return 0;
}

int RunOperation(HANDLE file, const ProcessIdentity& caller, const PreparedOperation& prepared,
                 LinuxFlock* broker_output, void* user_flock) {
  int error = CloseCommitted();
  RegistryState* state = nullptr;
  if (!error) error = local->registry.Begin(&state);
  if (error) return error;
  Pruned pruned{};
  PruneDeadOwners(state, &pruned);
  bool changed = pruned.references || pruned.process_locks || pruned.description_locks || pruned.waits;
  changed |= Collect(state, prepared.file);
  Owner owner{Ownership::kProcess, caller.pid, caller.created};
  Anchor* allocated = nullptr;
  if (prepared.ofd) {
    const bool create = !prepared.query && prepared.input.type != 2;
    if (broker_output && create && MarkIdleBrokerAnchors()) {
      error = PublishSweep(state);
      if (error) {
        local->registry.Unlock();
        ScheduleBrokerSweep();
        return error;
      }
      changed = false;  // Pruning and collection were published together.
    }
    if (!error) error = Description(state, file, prepared.file, create, &owner, &allocated);
  }
  LinuxFlock output{};
  bool mutated = false;
  if (!error) error = ApplyOperation(state, owner, prepared, &output, &mutated);
  if (!error && prepared.query && user_flock) error = CopyQueryResult(output, user_flock);
  if (!error && (changed || mutated || allocated)) error = local->registry.Commit();
  if (error) {
    CancelPending();
    if (allocated) {
      allocated->close_after_commit = true;
      int cleanup = ClosePrivate(allocated);
      if (cleanup) error = cleanup;
    }
  } else {
    error = CloseCommitted();
  }
  local->registry.Unlock();
  if (!error && broker_output && allocated) ScheduleBrokerSweep();
  if (!error && prepared.query && broker_output) *broker_output = output;
  return error;
}

int CloseFileLocks(RegistryState* state, const File& file, const ProcessIdentity& caller) {
  Pruned pruned{};
  PruneDeadOwners(state, &pruned);
  Owner process{Ownership::kProcess, caller.pid, caller.created};
  RemoveOwner(&state->locks, process, &file);
  Collect(state, file);
  int error = local->registry.Commit();
  if (error) CancelPending();
  else error = CloseCommitted();
  local->registry.Unlock();
  return error;
}
}  // namespace

extern "C" void gesher_descriptor_transaction_anchor_v1() {}
extern "C" __declspec(dllexport) void gesher_descriptor_enter_v1() {
  if (descriptor_depth++ == 0) AcquireSRWLockExclusive(&descriptor_lock);
}
extern "C" __declspec(dllexport) void gesher_descriptor_leave_v1() {
  if (--descriptor_depth == 0) ReleaseSRWLockExclusive(&descriptor_lock);
}

DescriptorGuard::DescriptorGuard() {
  using Enter = void (*)();
  static auto enter = reinterpret_cast<Enter>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(nullptr), "gesher_descriptor_enter_v1")));
  // The private link anchor makes this an executable-owned transaction even
  // when callers reside in different AOSP DLLs. A private fallback would split
  // descriptor publication and allow capture to race close/dup2.
  if (!enter) std::abort();
  enter();
}
DescriptorGuard::~DescriptorGuard() {
  using Leave = void (*)();
  static auto leave = reinterpret_cast<Leave>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(nullptr), "gesher_descriptor_leave_v1")));
  if (!leave) std::abort();
  leave();
}

int DescriptorFcntl(int descriptor, int command, void* user_flock) {
  const int saved_errno = errno;
  DescriptorGuard guard;
  int private_error = DrainPrivateReservations();
  if (private_error) return errno = private_error, -1;
  HANDLE file = gesher::HandleFromFd(descriptor);
  if (file == INVALID_HANDLE_VALUE) return errno = EBADF, -1;
  PreparedOperation prepared{};
  int error = PrepareOperation(file, command, user_flock, &prepared);
  if (error) {
    diagnostics::Report(diagnostics::Phase::kClientPrepare, error);
    return errno = error, -1;
  }
  if (binder_endpoint::UsesProtectedRecordLocks()) {
    LinuxFlock output;
    std::memcpy(&output, &prepared.input, sizeof(output));
    error = binder_endpoint::FileRecordLock(file, command, &output);
    // EAGAIN is the conflict answer to F_SETLK, which callers such as SQLite
    // retry; keep the bounded receipts for actual failures.
    if (error && error != EAGAIN) diagnostics::Report(diagnostics::Phase::kClientBroker, error);
    if (!error && prepared.query) error = CopyQueryResult(output, user_flock);
    if (!error && !prepared.query && prepared.input.type != 2) guest_record_locks = true;
  } else {
    error = Initialize();
    if (!error) error = RunOperation(file, local->process, prepared, nullptr, user_flock);
    if (error && error != EAGAIN) diagnostics::Report(diagnostics::Phase::kClientLocal, error);
  }
  if (error) return errno = error, -1;
  errno = saved_errno;
  return 0;
}

int BrokerDescriptorFcntl(HANDLE file, const ProcessIdentity& caller, int command,
                          const LinuxFlock& input, LinuxFlock* output) {
  DescriptorGuard guard;
  PreparedOperation prepared{};
  int error = PrepareOperation(file, command, &input, &prepared);
  if (!error) error = Initialize();
  return error ? error : RunOperation(file, caller, prepared, output, nullptr);
}

int BrokerDescriptorClosed(const File& file, const ProcessIdentity& caller) {
  DescriptorGuard guard;
  int error = Initialize();
  if (!error) error = CloseCommitted();
  RegistryState* state = nullptr;
  if (!error) error = local->registry.Begin(&state);
  return error ? error : CloseFileLocks(state, file, caller);
}

ClosingDescriptor::ClosingDescriptor(int descriptor) : descriptor_(descriptor) {
  error_ = DrainPrivateReservations();
  if (error_) return;
  // With no lock taken through either route there is nothing to release, and
  // both branches below return at once. Do not query the Binder route then: a
  // close made by a CRT/bionic probe before wmain would seal it unconfigured,
  // and the protected startup option would then be rejected.
  if (!guest_record_locks && !local) return;
  brokered_ = binder_endpoint::UsesProtectedRecordLocks();
  if (brokered_ ? !guest_record_locks : !local) return;
  if (!brokered_) error_ = CloseCommitted();
  if (error_) return;
  HANDLE file = gesher::HandleFromFd(descriptor);
  if (file == INVALID_HANDLE_VALUE || GetFileType(file) != FILE_TYPE_DISK) return;
  if (!brokered_) error_ = FileIdentity(file, &file_);
  if (!error_ && !DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &probe_, 0, FALSE, DUPLICATE_SAME_ACCESS)) error_ = WinError();
  if (brokered_) return;
  if (!error_) error_ = local->registry.Begin(&staged_);
  if (!error_) {
    begun_ = true;
    if (local->registry.Generation() == UINT64_MAX) error_ = EOVERFLOW;
  }
}
ClosingDescriptor::~ClosingDescriptor() {
  if (probe_) CloseHandle(probe_);
  if (begun_) { CancelPending(); local->registry.Unlock(); }
}
int ClosingDescriptor::Finish(bool closed_or_replaced) {
  if (completed_) return EINVAL;
  completed_ = true;
  if (error_) return error_;
  if (!probe_) return 0;
  bool same = false;
  int error = 0;
  if (!closed_or_replaced) {
    HANDLE current = gesher::HandleFromFd(descriptor_);
    error = current == INVALID_HANDLE_VALUE ? 0 : SameDescription(probe_, current, &same);
  }
  if (brokered_ && !error && (closed_or_replaced || !same)) {
    return binder_endpoint::FileRecordClosed(&probe_);
  }
  if (!CloseHandle(probe_)) return WinError();
  probe_ = nullptr;  // Not a user alias; exclude it from the subsequent count.
  if (error || (same && !closed_or_replaced)) return error;
  begun_ = false;
  return CloseFileLocks(staged_, file_, local->process);
}

namespace {
// The waiter's event name: record_lock_wait.cc's, so that every registry
// commit (NotifyRecordWaiters) and every waiter's pruning treat it alike.
void WaitEventName(const WaitingRequest& request, wchar_t (&name)[128]) {
  std::swprintf(name, 128, L"Global\\Gesher.RecordWait.v1.%016llx.%016llx",
    static_cast<unsigned long long>(request.token_low), static_cast<unsigned long long>(request.token_high));
}
bool SameWait(const WaitingRequest& a, const WaitingRequest& b) {
  return a.token_low == b.token_low && a.token_high == b.token_high;
}
// Index of this waiter in the queue, or wait_count when absent.
size_t FindWait(const RegistryState& state, const WaitingRequest& request) {
  for (size_t i = 0; i < state.wait_count; ++i) if (SameWait(state.waits[i], request)) return i;
  return state.wait_count;
}
bool RemoveWait(RegistryState* state, const WaitingRequest& request) {
  size_t kept = 0;
  for (size_t i = 0; i < state->wait_count; ++i)
    if (!SameWait(state->waits[i], request)) state->waits[kept++] = state->waits[i];
  const bool removed = kept != state->wait_count;
  state->wait_count = static_cast<uint32_t>(kept);
  return removed;
}
// Arrival order: an earlier waiter whose request conflicts with this one and
// that no held lock blocks now takes the range first. Waiters still blocked
// by a held lock do not hold back requests that do not conflict with it. The
// deferral is bounded (kArrivalGraceMs): an earlier waiter that cannot run (a
// stopped or suspended process) does not hold a free range from the others;
// then, as on Linux, whichever waiter runs first takes it.
constexpr ULONGLONG kArrivalGraceMs = 250;
bool EarlierWaiterFirst(const RegistryState& state, const Record& requested, size_t before) {
  for (size_t i = 0; i < before && i < state.wait_count; ++i) {
    const Record& earlier = state.waits[i].requested;
    if (earlier.owner == requested.owner || earlier.kind == Kind::kUnlock) continue;
    if (Conflicts(earlier, requested) && !FindConflict(state.locks, earlier)) return true;
  }
  return false;
}
// Would this process-owned request wait on a chain of process owners that is
// itself waiting on the requester? As Linux's posix_locks_deadlock: classic
// locks only, a bounded walk of the wait-for graph.
bool Deadlock(const RegistryState& state, const Record& requested) {
  std::array<Owner, 64> pending{};
  size_t count = 0, visited = 0;
  auto push = [&](const Owner& owner) {
    for (size_t i = 0; i < count; ++i) if (pending[i] == owner) return;
    if (count < pending.size()) pending[count++] = owner;
  };
  for (const Record& held : state.locks)
    if (held.owner.kind == Ownership::kProcess && Conflicts(held, requested)) push(held.owner);
  while (visited < count) {
    const Owner blocker = pending[visited++];
    for (size_t w = 0; w < state.wait_count; ++w) {
      const Record& waiting = state.waits[w].requested;
      if (!(waiting.owner == blocker)) continue;
      for (const Record& held : state.locks) {
        if (held.owner.kind != Ownership::kProcess || !Conflicts(held, waiting)) continue;
        if (held.owner == requested.owner) return true;
        push(held.owner);
      }
    }
  }
  return false;
}
struct WaitEvent {
  HANDLE value = nullptr;
  ~WaitEvent() { if (value) CloseHandle(value); }
};
// Where a restarted wait re-enters the queue: before the waiter that followed
// it, else after the one that preceded it, else at its old index (clamped):
// its arrival place, whichever neighbours have left meanwhile.
size_t ReentryIndex(const RegistryState& state, bool have_successor, const WaitingRequest& successor,
                    bool have_predecessor, const WaitingRequest& predecessor, size_t index) {
  if (have_successor) {
    const size_t at = FindWait(state, successor);
    if (at < state.wait_count) return at;
  }
  if (have_predecessor) {
    const size_t at = FindWait(state, predecessor);
    if (at < state.wait_count) return at + 1;
  }
  return index < state.wait_count ? index : state.wait_count;
}
// The waiter's named event (any authenticated user may signal it, as every
// process's commit does): 0, or a Linux error.
int CreateWaitEvent(const WaitingRequest& request, HANDLE* event) {
  PSECURITY_DESCRIPTOR security = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;AU)", SDDL_REVISION_1, &security, nullptr)) {
    return WinError();
  }
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), security, FALSE};
  wchar_t name[128];
  WaitEventName(request, name);
  *event = CreateEventW(&attributes, TRUE, FALSE, name);
  const DWORD create_error = GetLastError();
  LocalFree(security);
  if (!*event) return gesher::ErrnoFromWin32(create_error);
  if (create_error == ERROR_ALREADY_EXISTS) {
    CloseHandle(*event);
    *event = nullptr;
    return EEXIST;
  }
  return 0;
}

// Called under DescriptorGuard on each attempt, including after signal handlers
// that may have closed the descriptor and reused its number for another file.
int WaitingFile(int descriptor, const File& expected, HANDLE* file) {
  int error = DrainPrivateReservations();
  if (error) return error;
  *file = gesher::HandleFromFd(descriptor);
  File current{};
  if (*file == INVALID_HANDLE_VALUE || FileIdentity(*file, &current) || !(current == expected)) return EBADF;
  return 0;
}

// The protected endpoint accepts nonblocking operations. Keep the wait in the
// client so a contended request never occupies the broker lane needed to unlock.
// Only the broker may open the registry or publish a lock for this caller.
int WaitProtected(int descriptor, int nonblocking, const PreparedOperation& prepared,
                  volatile long* interrupt, int (*restart)(void*), void* context) {
  LinuxFlock request = prepared.input;
  request.whence = 0;  // SEEK_SET: never re-evaluate SEEK_CUR/SEEK_END on retry.
  request.start = static_cast<int64_t>(prepared.range.start);
  request.length = prepared.range.end == kThroughEof ? 0 :
                   static_cast<int64_t>(prepared.range.end - prepared.range.start);
  for (;;) {
    {
      DescriptorGuard guard;
      HANDLE file;
      int error = WaitingFile(descriptor, prepared.file, &file);
      if (error) return error;
      error = binder_endpoint::FileRecordLock(file, nonblocking, &request);
      if (!error) guest_record_locks = true;
      if (error != EAGAIN) return error;
    }
    // Try once before consuming a pending signal, as in the local wait.
    // Do not hold the descriptor guard during sleep or signal delivery.
    Sleep(10);
    if (interrupt && InterlockedExchange(interrupt, 0) && (!restart || !restart(context))) return EINTR;
  }
}
}  // namespace

int DescriptorFcntlWait(int descriptor, int command, void* user_flock, volatile long* interrupt,
                        int (*restart)(void*), void* context) {
  if (command != 7 && command != 38) return errno = EINVAL, -1;
  const int nonblocking = command == 7 ? 6 : 37;  // F_SETLK / F_OFD_SETLK
  const int saved_errno = errno;
  // One snapshot of the caller's request for the whole wait, as Linux copies
  // struct flock once.
  LinuxFlock snapshot{};
  SIZE_T copied = 0;
  if (!user_flock || !ReadProcessMemory(GetCurrentProcess(), user_flock, &snapshot, sizeof(snapshot), &copied) ||
      copied != sizeof(snapshot)) return errno = EFAULT, -1;
  // An unlock never waits.
  if (snapshot.type == 2) return DescriptorFcntl(descriptor, nonblocking, &snapshot);

  PreparedOperation prepared{};
  {
    DescriptorGuard guard;
    HANDLE file = gesher::HandleFromFd(descriptor);
    if (file == INVALID_HANDLE_VALUE) return errno = EBADF, -1;
    // SEEK_CUR and SEEK_END are resolved once, when the call starts.
    int error = PrepareOperation(file, nonblocking, &snapshot, &prepared);
    if (error) return errno = error, -1;
  }
  if (binder_endpoint::UsesProtectedRecordLocks()) {
    int error = WaitProtected(descriptor, nonblocking, prepared, interrupt, restart, context);
    if (error) return errno = error, -1;
    errno = saved_errno;
    return 0;
  }
  WaitingRequest request{};
  int error = CurrentThreadIdentity(&request.thread);
  if (!error && !BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&request.token_low),
                                              2 * sizeof(uint64_t), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) error = EIO;
  if (!error && !(request.token_low || request.token_high)) error = EIO;
  if (error) return errno = error, -1;
  WaitEvent event;
  error = CreateWaitEvent(request, &event.value);
  if (error) return errno = error, -1;

  bool registered = false, done = false;
  // After an SA_RESTART restart the wait re-enters at its arrival place
  // (ReentryIndex), whichever of its neighbours have left meanwhile.
  bool reenter = false;
  WaitingRequest successor{}, predecessor{};
  bool have_successor = false, have_predecessor = false;
  size_t reentry_index = 0;
  ULONGLONG deferred_since = 0;  // since when an earlier waiter has held back a free range
  for (;;) {
    // The lock is tried first: a signal already pending does not fail a
    // request the caller can have now. Signals are checked only while waiting.
    {
      DescriptorGuard guard;
      HANDLE file;
      error = WaitingFile(descriptor, prepared.file, &file);
      if (!error) error = Initialize();
      if (!error) error = CloseCommitted();
      RegistryState* state = nullptr;
      if (!error) error = local->registry.Begin(&state);
      if (error) break;
      // What the authoritative registry holds if this transaction's commit fails.
      const bool was_registered = registered;
      Pruned pruned{};
      PruneDeadOwners(state, &pruned);
      bool changed = pruned.references || pruned.process_locks || pruned.description_locks || pruned.waits;
      changed |= Collect(state, prepared.file);
      Owner owner{Ownership::kProcess, local->process.pid, local->process.created};
      Anchor* allocated = nullptr;
      if (prepared.ofd) error = Description(state, file, prepared.file, true, &owner, &allocated);
      if (!error) {
        request.requested = {prepared.file, owner, prepared.range, static_cast<Kind>(prepared.input.type),
                             prepared.ofd ? -1 : static_cast<int32_t>(owner.low)};
        size_t position = FindWait(*state, request);
        // Not queued yet: the place it would take (its arrival place on re-entry).
        if (!registered && reenter) position = ReentryIndex(*state, have_successor, successor, have_predecessor,
                                                       predecessor, reentry_index);
        if (registered && position == state->wait_count) {
          // Pruned as unknown or lost: queue again at the end.
          if (state->wait_count == kWaitCapacity) error = ENOLCK;
          else { state->waits[state->wait_count++] = request; changed = true; }
          position = state->wait_count - 1;
        }
        if (!error) {
          const bool held = FindConflict(state->locks, request.requested) != nullptr;
          bool deferred = false;
          if (!held && EarlierWaiterFirst(*state, request.requested, position)) {
            const ULONGLONG now = GetTickCount64();
            if (!deferred_since) deferred_since = now;
            deferred = now - deferred_since < kArrivalGraceMs;
          } else {
            deferred_since = 0;
          }
          const bool blocked = held || deferred;
          if (!blocked) {
            bool mutated = false;
            error = ApplyOperation(state, owner, prepared, nullptr, &mutated);
            changed |= mutated;
            if (!error) { done = true; changed |= RemoveWait(state, request); }
          } else if (!prepared.ofd && Deadlock(*state, request.requested)) {
            error = EDEADLK;
            changed |= RemoveWait(state, request);
          } else if (!registered) {
            if (state->wait_count == kWaitCapacity) {
              error = ENOLCK;
            } else {
              const size_t at = position < state->wait_count ? position : state->wait_count;
              for (size_t i = state->wait_count; i > at; --i) state->waits[i] = state->waits[i - 1];
              state->waits[at] = request;
              ++state->wait_count;
              registered = changed = true;
              reenter = false;
            }
          }
        }
      }
      if (error) changed |= RemoveWait(state, request);
      int commit = 0;
      if (changed || allocated) commit = local->registry.Commit();
      if (commit) {
        CancelPending();
        if (!error) error = commit;
        done = false;
        // Nothing was published: an entry queued before stays queued (the
        // exit path retries its removal); one queued here never was.
        registered = was_registered;
        if (allocated) { allocated->close_after_commit = true; ClosePrivate(allocated); }
      } else {
        // The lock is published; a failed private-anchor close is reported.
        int cleanup = CloseCommitted();
        if (cleanup && done) error = cleanup;
      }
      // Reset under the registry mutex: no later commit's signal is lost
      // between this reset and the wait below.
      if (!error && !done) ResetEvent(event.value);
      local->registry.Unlock();
      if (error || done) { if (error && !commit) registered = false; break; }
    }
    // Wait without touching the registry: until a commit signals the event,
    // at most 250 ms (liveness: an owner that exited without unlocking, the
    // only change no commit announces; 50 ms
    // while an earlier waiter's grace runs). A signal for this thread is seen
    // within 10 ms; its handlers run in `restart`, which says whether the
    // wait goes on (SA_RESTART) with the same queue position, or fails EINTR.
    const ULONGLONG until = GetTickCount64() + (deferred_since ? 50 : 250);
    bool interrupted = false;
    for (;;) {
      const ULONGLONG now = GetTickCount64();
      const DWORD left = now >= until ? 0 : static_cast<DWORD>(until - now);
      const bool signalled = WaitForSingleObject(event.value, interrupt && left > 10 ? 10 : left) == WAIT_OBJECT_0;
      // The flag is read after every wait, signalled or not: commits wake every
      // waiter on the machine, so under steady lock traffic a wait that broke
      // on its event first would never see a signal.
      if (interrupt && InterlockedExchange(interrupt, 0) != 0) { interrupted = true; break; }
      if (signalled || GetTickCount64() >= until) break;
    }
    if (interrupted) {
      if (!restart) { error = EINTR; break; }
      // Leave the queue and close the event before any handler runs: a
      // handler may leave with siglongjmp and never come back here. The
      // waiter that followed is remembered to re-enter at the same place.
      if (registered) {
        DescriptorGuard guard;
        RegistryState* state = nullptr;
        error = local->registry.Begin(&state);
        // Without the registry the entry cannot be withdrawn: fail with that
        // error (the exit path retries the removal) rather than run handlers
        // with a stale entry queued.
        if (error) break;
        const size_t at = FindWait(*state, request);
        reenter = true;
        reentry_index = at;
        have_successor = at + 1 < state->wait_count;
        if (have_successor) successor = state->waits[at + 1];
        have_predecessor = at > 0 && at < state->wait_count;
        if (have_predecessor) predecessor = state->waits[at - 1];
        if (RemoveWait(state, request)) error = local->registry.Commit();
        local->registry.Unlock();
        if (error) break;
        registered = false;
      }
      CloseHandle(event.value);
      event.value = nullptr;
      if (!restart(context)) { error = EINTR; break; }
      error = CreateWaitEvent(request, &event.value);
      if (error) break;
      continue;  // the lock is tried again first
    }
  }
  if (registered && !done) {
    // Leave the queue (EINTR, or an error after publication).
    DescriptorGuard guard;
    RegistryState* state = nullptr;
    if (local && !local->registry.Begin(&state)) {
      if (RemoveWait(state, request)) local->registry.Commit();
      local->registry.Unlock();
    }
  }
  if (error) return errno = error, -1;
  errno = saved_errno;
  return 0;
}

}  // namespace gesher::record_locks

extern "C" int gesher_fcntl_lock_wait(int fd, int command, void* lock, volatile long* interrupt,
                                      int (*restart)(void*), void* context) {
  return gesher::record_locks::DescriptorFcntlWait(fd, command, lock, interrupt, restart, context);
}

#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): every descriptor operation's guard.
GESHER_FORK_LOCK(gesher::kForkOrderDescriptors, SRWLOCK, gesher::record_locks::descriptor_lock);
#endif
