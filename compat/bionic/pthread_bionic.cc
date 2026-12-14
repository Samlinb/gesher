// gesher bionic shim: bionic's pthread ABI over Windows.
//
// The app's .so uses bionic's pthread types (abi_types.h) and ids, whose
// layouts differ from winpthreads', so these cannot forward to winpthreads;
// they are implemented directly on Windows primitives (threads, WaitOnAddress
// futexes on 32-bit words inside the bionic-sized objects). Bionic's static
// initializers are honoured: PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER
// and PTHREAD_RWLOCK_INITIALIZER are all-zero, and the recursive / error-check
// mutex initializers put the type in bits 14-15 of the first word.
//
// A mutex keeps bionic's own layout (pthread_mutex.cpp), because code with its
// own copy of bionic's mutex functions (Appdome's loader, #683) locks the same
// objects it passes to pthread_cond_wait here: the lock state is in that first
// word with the type, and the owner's thread id in the second.
//
// All entry points are System V (BIONIC_SYSV), as the .so calls them.

#include "shim_internal.h"
#include "pthread_cleanup.h"

#include <linux/futex.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <windows.h>

#include <atomic>
#include <array>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

#include <gesher/clocks.h>
#include <gesher/elf_loader.h>
#include <gesher/fork.h>

namespace gesher::bionic {

namespace {

// --- futex helpers ---------------------------------------------------------

using Word = std::atomic<int32_t>;

Word* W(void* object, int index) { return reinterpret_cast<Word*>(object) + index; }

// Waits while *w == expected, up to `ms`. Returns false on timeout. A signal
// another thread directs at this one ends the wait after its handler ran (a
// spurious wake to the caller, who rechecks), as Linux interrupts a futex.
bool FutexWait(Word* w, int32_t expected, DWORD ms = INFINITE) {
  int32_t cmp = expected;
  return InterruptibleAddressWait(reinterpret_cast<volatile void*>(w), &cmp, sizeof(int32_t), ms);
}
// Threads in a futex system call on a word (compat/posix syscall.cc): code
// with its own copy of part of bionic's mutex functions waits there.
using FutexWakeSyscallWaitersFn = long (*)(volatile int*, int);
FutexWakeSyscallWaitersFn FutexWakeSyscallWaiters() {
  static const auto wake = reinterpret_cast<FutexWakeSyscallWaitersFn>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(nullptr), "gesher_futex_wake_syscall_waiters_v1")));
  return wake;
}
// Wakes the waits above and the threads in a futex system call on the same
// word, as one Linux futex would.
void FutexWake(Word* w, bool all) {
  if (all) {
    WakeByAddressAll(reinterpret_cast<void*>(w));
  } else {
    WakeByAddressSingle(reinterpret_cast<void*>(w));
  }
  if (FutexWakeSyscallWaitersFn wake = FutexWakeSyscallWaiters()) {
    wake(reinterpret_cast<volatile int*>(w), all ? INT_MAX : 1);
  }
}

int WakePthreadWord(Word* w, bool all, bool shared) {
  if (!shared) {
    FutexWake(w, all);
    return 0;
  }
  const int saved_errno = errno;
  const long result = ::syscall(SYS_futex, reinterpret_cast<volatile int*>(w),
                                FUTEX_WAKE, all ? INT_MAX : 1, nullptr, nullptr, 0);
  const int error = result < 0 ? errno : 0;
  errno = saved_errno;
  return error;
}

int32_t SelfTid() { return static_cast<int32_t>(gettid()); }

// --- thread-exit work: key destructors and C++ thread_local destructors ----

constexpr int kKeysMax = 128;         // bionic's PTHREAD_KEYS_MAX
constexpr int kDestructorPasses = 4;  // PTHREAD_DESTRUCTOR_ITERATIONS

std::mutex g_keys_mutex;
void (BIONIC_SYSV* g_key_dtors[kKeysMax])(void*) = {};
// Zero means unused; a live slot publishes its complete generation in one
// observation. Access to a calling thread's value needs no process-wide lock.
// Creation, deletion and destructor selection remain serialized.
static_assert(std::atomic<uint64_t>::is_always_lock_free);
std::atomic<uint64_t> g_key_live_generations[kKeysMax] = {};
// A reused key slot must not expose another generation's thread-local value.
// Retire a slot at UINT64_MAX rather than letting its generation wrap.
uint64_t g_key_generations[kKeysMax] = {};
thread_local void* t_key_values[kKeysMax] = {};
thread_local uint64_t t_key_generations[kKeysMax] = {};

struct ThreadAtExit {
  void (BIONIC_SYSV* dtor)(void*);
  void* obj;
  elf::Library* owner;
};
thread_local std::vector<ThreadAtExit>* t_thread_atexit = nullptr;
thread_local CleanupStack t_cleanups;

// C++ thread_local destructors, last registered first (as bionic).
void RunThreadAtExit() {
  if (t_thread_atexit == nullptr) return;
  while (!t_thread_atexit->empty()) {
    ThreadAtExit e = t_thread_atexit->back();
    t_thread_atexit->pop_back();
    e.dtor(e.obj);
    elf::ReleaseLifetimePin(e.owner);
  }
  delete t_thread_atexit;
  t_thread_atexit = nullptr;
}

// One round of key destructors: each key set when the round reaches it, once.
// Returns whether any destructor ran.
bool RunKeyRound() {
  bool any = false;
  for (int k = 0; k < kKeysMax; ++k) {
    void* value = t_key_values[k];
    if (value == nullptr) continue;
    void (BIONIC_SYSV* dtor)(void*) = nullptr;
    // A host thread leaving runs this under ntdll's loader lock, which a
    // fork's clone waits for: while a fork holds the whole fork set
    // (gesher/fork.h) nothing can change the keys, so read them as they are.
    const bool locked = gesher::LockUnlessForkHolds(g_keys_mutex);
    if (g_key_live_generations[k].load(std::memory_order_relaxed) != 0 &&
        t_key_generations[k] == g_key_generations[k]) dtor = g_key_dtors[k];
    if (locked) g_keys_mutex.unlock();
    t_key_values[k] = nullptr;
    t_key_generations[k] = 0;
    if (dtor != nullptr) {
      dtor(value);
      any = true;
    }
  }
  return any;
}

void RunThreadExit() {
  t_cleanups.Run();
  RunThreadAtExit();
  for (int pass = 0; pass < kDestructorPasses; ++pass) {
    if (!RunKeyRound()) break;
  }
}

// --- threads ---------------------------------------------------------------

constexpr uint32_t kAttrDetached = 1;  // bionic PTHREAD_ATTR_FLAG_DETACHED
constexpr uint64_t kDefaultStack = 1024 * 1024;

bionic_pthread_attr_t DefaultThreadAttributes() {
  bionic_pthread_attr_t attr{};
  attr.stack_size = kDefaultStack;
  attr.guard_size = 4096;
  return attr;
}

bionic_pthread_attr_t CurrentThreadAttributes() {
  // Only the system-allocated stack interval is observed here. Guard and
  // scheduling fields retain this adapter's compatibility defaults: Windows'
  // moving guard page is not a separately allocated POSIX guard region, and
  // custom stack/guard/scheduling requests are not implemented by CreateThread.
  bionic_pthread_attr_t attr = DefaultThreadAttributes();
  ULONG_PTR low = 0, high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  attr.stack_base = reinterpret_cast<void*>(low);
  attr.stack_size = high - low;
  return attr;
}

struct ThreadRecord {
  HANDLE handle = nullptr;
  void* retval = nullptr;
  int32_t tid = 0;
  bool detached = false;
  bionic_pthread_attr_t attributes{};
  bool attributes_ready = false;
  bionic_pthread_attr_t translated_attributes{};
  bool translated_attributes_ready = false;
};

std::mutex g_threads_mutex;
std::condition_variable g_thread_attributes_changed;
std::unordered_map<bionic_pthread_t, ThreadRecord*> g_threads;
// Host/ART-created threads can enter bionic without pthread_create. Keep
// their self identities authoritative too; reclaim terminated objects on
// subsequent identity/clock operations. No TID is reopened after exit.
struct ExternalThreadRecord {
  HANDLE handle = nullptr;
  bionic_pthread_attr_t attributes{};
  bionic_pthread_attr_t translated_attributes{};
  bool translated_attributes_ready = false;
};
std::unordered_map<bionic_pthread_t, ExternalThreadRecord> g_external_threads;

// Native Android crash reporters and profilers treat pthread_t as Bionic's
// pthread_internal_t* and read its leading fields or scan
// [pthread_self(), page_end). Each pthread_t points at a 64-byte record with
// those leading fields' layout (thread-list links, tid at +16, cached pid at
// +20), allocated from committed 64 KiB slabs that are never freed, so a
// published identity is never reused. As the kernel clears Bionic's tid
// (CLONE_CHILD_CLEARTID), tid becomes 0 once the thread is known to have
// exited; a Windows TID can be reused afterwards.
constexpr size_t kDescriptorSlabBytes = 64 * 1024;
struct alignas(64) ThreadDescriptor {
  void* next;  // Bionic's thread-list links; this registry never links them.
  void* prev;
  int32_t tid;  // Accessed atomically: other threads may read it.
  uint32_t cached_pid;  // Bionic: 31-bit pid; the vforked top bit is never set.
  uint64_t reserved[5];
};
static_assert(sizeof(ThreadDescriptor) == 64);
static_assert(offsetof(ThreadDescriptor, tid) == 16);
static_assert(offsetof(ThreadDescriptor, cached_pid) == 20);
static_assert(4096 % sizeof(ThreadDescriptor) == 0);
static_assert(kDescriptorSlabBytes % sizeof(ThreadDescriptor) == 0);

std::mutex g_descriptor_mutex;
uint8_t* g_descriptor_slab = nullptr;
size_t g_descriptor_offset = kDescriptorSlabBytes;
// Records whose pthread_create failed before the identity reached any caller.
std::vector<ThreadDescriptor*> g_unpublished_descriptors;

ThreadDescriptor* AllocateThreadDescriptor(int32_t tid) {
  std::lock_guard<std::mutex> lock(g_descriptor_mutex);
  ThreadDescriptor* descriptor = nullptr;
  if (!g_unpublished_descriptors.empty()) {
    descriptor = g_unpublished_descriptors.back();
    g_unpublished_descriptors.pop_back();
  } else {
    if (g_descriptor_slab == nullptr ||
        g_descriptor_offset + sizeof(ThreadDescriptor) > kDescriptorSlabBytes) {
      auto* slab = static_cast<uint8_t*>(
          VirtualAlloc(nullptr, kDescriptorSlabBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
      if (slab == nullptr) return nullptr;
      g_descriptor_slab = slab;
      g_descriptor_offset = 0;
    }
    descriptor = reinterpret_cast<ThreadDescriptor*>(g_descriptor_slab + g_descriptor_offset);
    g_descriptor_offset += sizeof(ThreadDescriptor);
  }
  __atomic_store_n(&descriptor->tid, tid, __ATOMIC_RELEASE);
  descriptor->cached_pid = static_cast<uint32_t>(GetCurrentProcessId()) & 0x7fffffffu;
  return descriptor;
}

void ReleaseUnpublishedDescriptor(ThreadDescriptor* descriptor) {
  __atomic_store_n(&descriptor->tid, 0, __ATOMIC_RELEASE);
  std::lock_guard<std::mutex> lock(g_descriptor_mutex);
  g_unpublished_descriptors.push_back(descriptor);
}

void SetDescriptorTid(bionic_pthread_t thread, int32_t tid) {
  __atomic_store_n(&reinterpret_cast<ThreadDescriptor*>(thread)->tid, tid, __ATOMIC_RELEASE);
}

thread_local bionic_pthread_t t_self = 0;
thread_local ThreadRecord* t_record = nullptr;

// Clock IDs are capabilities for one retained kernel thread object, never a
// Windows TID (which Windows can reuse). All access uses g_threads_mutex.
// Repeated acquisition shares a slot; dead slots close their handle on the
// next clock operation. Retired IDs are never assigned again.
struct CpuClock {
  bionic_pthread_t thread = 0;
  HANDLE handle = nullptr;
  int id = 0;
};
std::array<CpuClock, 256> g_cpu_clocks{};
int64_t g_next_cpu_clock = -65536;

void ReapCpuClocks() {
  for (auto it = g_external_threads.begin(); it != g_external_threads.end();) {
    if (it->second.handle != nullptr &&
        WaitForSingleObject(it->second.handle, 0) != WAIT_TIMEOUT) {
      CloseHandle(it->second.handle);
      SetDescriptorTid(it->first, 0);
      it = g_external_threads.erase(it);
    } else {
      ++it;
    }
  }
  for (auto& clock : g_cpu_clocks) {
    if (clock.handle != nullptr && WaitForSingleObject(clock.handle, 0) != WAIT_TIMEOUT) {
      CloseHandle(clock.handle);
      clock = {};
    }
  }
}

// A thread this shim did not start (ART's threads, Windows' and host
// libraries' callback threads) has no FinishThread. Its exit work runs from a
// winpthreads key instead, in the rounds winpthreads runs ART's key in: one
// round of these per round of those, as bionic runs all of a thread's keys
// together. A library's destructor that detaches the thread from the VM then
// runs before ART's key comes round again; ART's first call only warns and
// re-sets its key, its second aborts the process ("Native thread exited
// without calling DetachCurrentThread", Waze's attached threads).
pthread_key_t g_host_exit_key;
std::once_flag g_host_exit_once;
thread_local int t_host_exit_rounds = -1;  // -1: not armed on this thread

void HostExitRound(void*) {
  ++t_host_exit_rounds;
  t_cleanups.Run();
  RunThreadAtExit();
  RunKeyRound();
}

void ArmHostExit() {
  if (t_record != nullptr) return;
  if (t_host_exit_rounds < 0) {
    std::call_once(g_host_exit_once,
                   [] { pthread_key_create(&g_host_exit_key, HostExitRound); });
    t_host_exit_rounds = 0;
  } else if (t_host_exit_rounds == 0 || t_host_exit_rounds >= kDestructorPasses) {
    return;
  }
  // Armed, or set again while the thread exits: its destructor runs next round.
  pthread_setspecific(g_host_exit_key, &t_host_exit_rounds);
}

struct StartArg {
  void* (BIONIC_SYSV* start)(void*);
  void* arg;
  bionic_pthread_t id;
  ThreadRecord* record;
};

// Frees a detached thread's record when it ends. Nothing Android-visible runs
// on this thread afterwards, so its descriptor's tid is cleared before the
// Windows thread handle (which join waits on) is signalled.
void FinishThread(void* retval) {
  RunThreadExit();
  if (t_record == nullptr) return;
  {
    std::lock_guard<std::mutex> lock(g_threads_mutex);
    t_record->retval = retval;
    if (t_record->detached) {
      CloseHandle(t_record->handle);
      g_threads.erase(t_self);
      delete t_record;
    }
    t_record = nullptr;
  }
  SetDescriptorTid(t_self, 0);
}

DWORD WINAPI ThreadTrampoline(void* raw) {
  StartArg sa = *static_cast<StartArg*>(raw);
  delete static_cast<StartArg*>(raw);
  t_self = sa.id;
  t_record = sa.record;
  {
    // CreateThread can start before its creator has published the handle.
    // The same registry lock makes that publication and this snapshot ordered.
    // Publish before TLS initialization or any caller-supplied function runs.
    std::lock_guard<std::mutex> lock(g_threads_mutex);
    t_record->attributes = CurrentThreadAttributes();
    t_record->attributes_ready = true;
  }
  g_thread_attributes_changed.notify_all();
  gesher::elf::SetupThreadTls();  // the thread's TLS block for loaded code
  void* ret = sa.start(sa.arg);
  FinishThread(ret);
  gesher::ThreadLeaving();  // before its exit callbacks (gesher/fork.h)
  return 0;
}

bionic_pthread_t SelfId() {
  if (t_self == 0) {
    ThreadDescriptor* descriptor = AllocateThreadDescriptor(SelfTid());
    if (descriptor == nullptr) {
      // Bionic's pthread_self cannot fail; an unbacked identity would alias.
      std::fprintf(stderr, "gesher bionic: pthread_self: no memory for a thread descriptor\n");
      std::abort();
    }
    t_self = reinterpret_cast<bionic_pthread_t>(descriptor);
    std::lock_guard<std::mutex> lock(g_threads_mutex);
    ReapCpuClocks();
    HANDLE retained = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &retained,
                    THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0);
    // A null entry records resource exhaustion without confusing this valid
    // pthread identity with an unknown one. Acquisition then returns EAGAIN.
    g_external_threads.emplace(t_self,
                               ExternalThreadRecord{retained, CurrentThreadAttributes()});
  }
  return t_self;
}

int ThreadAttributes(bionic_pthread_t thread, bionic_pthread_attr_t* attr, bool translated) {
  if (attr == nullptr) return kEINVAL;
  std::unique_lock<std::mutex> lock(g_threads_mutex);
  ReapCpuClocks();
  for (;;) {
    auto found = g_threads.find(thread);
    if (found == g_threads.end()) break;
    ThreadRecord* record = found->second;
    if (!record->attributes_ready) {
      g_thread_attributes_changed.wait(lock);
      continue;
    }
    if (translated && !record->translated_attributes_ready) return kEAGAIN;
    *attr = translated ? record->translated_attributes : record->attributes;
    if (record->detached) attr->flags |= kAttrDetached;
    return 0;
  }
  auto external = g_external_threads.find(thread);
  if (external == g_external_threads.end()) return kESRCH;
  if (external->second.handle == nullptr && thread != t_self) return kEAGAIN;
  if (translated && !external->second.translated_attributes_ready) return kEAGAIN;
  *attr = translated ? external->second.translated_attributes : external->second.attributes;
  return 0;
}

// --- mutex -----------------------------------------------------------------
// Bionic's layout (pthread_mutex.cpp, LP64): word 0 is the state, bits 0-1 the
// lock (0 free, 1 locked, 2 locked with waiters), bits 2-12 how many more times
// the owner holds a recursive mutex, bit 13 process-shared, bits 14-15 the
// type; word 1 is the owner's tid for the recursive and error-check types.

// Types: 0 normal, 1 recursive, 2 error-check (bionic's PTHREAD_MUTEX_*).
constexpr int kMutexNormal = 0, kMutexRecursive = 1;
constexpr int32_t kMutexStateMask = 3, kMutexLocked = 1, kMutexContended = 2;
constexpr int32_t kMutexCounterOne = 1 << 2, kMutexCounterMask = 0x7ff << 2;
constexpr int32_t kMutexSharedMask = 1 << 13, kMutexTypeMask = 3 << 14;

Word* MutexState(bionic_pthread_mutex_t* m) { return W(m, 0); }
Word* MutexOwner(bionic_pthread_mutex_t* m) { return W(m, 1); }
int MutexType(bionic_pthread_mutex_t* m) { return (MutexState(m)->load() >> 14) & 3; }
constexpr int64_t kMutexAttrShared = 1 << 4;

int SetSharedAttr(int64_t* attr, int value, int64_t mask) {
  if (value != 0 && value != 1) return kEINVAL;
  *attr = (*attr & ~mask) | (value == 1 ? mask : 0);
  return 0;
}

// Android permits a null pthread deadline (an unbounded wait). Mutexes and
// rwlocks check a deadline only after their immediate acquisition fails;
// condition variables check it before releasing their mutex.
int CheckPthreadDeadline(const LinuxTimespec* abstime) {
  if (abstime == nullptr) return 0;
  if (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000) return kEINVAL;
  return abstime->tv_sec < 0 ? kETIMEDOUT : 0;
}

// A finite Windows wait is only a slice of an absolute Android deadline.
// Re-read the selected clock after a slice times out, including deadlines
// beyond DWORD milliseconds. Short realtime slices also observe wall-clock
// adjustments; a timeout from WaitOnAddress alone never ends an early wait.
bool WaitWordUntil(Word* s, int32_t expected, const LinuxTimespec* abstime, bool monotonic) {
  if (abstime == nullptr) return FutexWait(s, expected);
  for (;;) {
    uint32_t ms = MillisUntil(abstime, monotonic);
    if (ms == 0) return false;
    if (!monotonic && ms > 1000) ms = 1000;
    if (FutexWait(s, expected, ms)) return true;
  }
}

int WaitPthreadWord(Word* word, int32_t expected, const LinuxTimespec* abstime,
                    bool monotonic, bool shared) {
  if (!shared) return WaitWordUntil(word, expected, abstime, monotonic) ? 0 : kETIMEDOUT;

  timespec deadline{};
  if (abstime != nullptr) {
    deadline.tv_sec = abstime->tv_sec;
    deadline.tv_nsec = static_cast<long>(abstime->tv_nsec);
  }
  int operation = FUTEX_WAIT_BITSET;
  if (!monotonic) operation |= FUTEX_CLOCK_REALTIME;
  const int saved_errno = errno;
  auto* interrupt = AttachSignalInterrupt();
  const long result = ::syscall(SYS_futex, reinterpret_cast<volatile int*>(word), operation,
                                expected, abstime == nullptr ? nullptr : &deadline, nullptr,
                                static_cast<int>(FUTEX_BITSET_MATCH_ANY));
  const int error = result < 0 ? errno : 0;
  if (interrupt != nullptr) {
    DetachSignalInterrupt();
    DeliverAfterInterrupt();
  }
  errno = saved_errno;
  // The pthread callers recheck their state after a changed word or signal.
  // A condition variable may return successfully after a spurious wake.
  return error == kEAGAIN || error == kEINTR ? 0 : error;
}

// Nonnegative progress counts arrivals. Negative progress counts the members
// leaving a completed round. One word prevents an arrival from joining a
// round that advanced from collecting to releasing while that caller waited.
struct Barrier {
  uint32_t count;
  bool shared;
  Word progress;
};
static_assert(sizeof(Barrier) <= sizeof(bionic_pthread_barrier_t));
static_assert(alignof(Barrier) <= alignof(bionic_pthread_barrier_t));
static_assert(Word::is_always_lock_free);

Barrier& AsBarrier(bionic_pthread_barrier_t* barrier) {
  return *reinterpret_cast<Barrier*>(barrier);
}

void WaitBarrierProgress(Word* progress, int32_t observed, bool shared) {
  if (!shared) {
    FutexWait(progress, observed);
    return;
  }
  // A bounded wait also lets us observe progress if opening the Windows
  // wake queue fails. The barrier state itself is in the shared memory.
  const int64_t now = gesher::MonotonicNanos();
  constexpr int64_t kSecond = 1000000000;
  const LinuxTimespec deadline{now / kSecond + 1, now % kSecond};
  const int error = WaitPthreadWord(progress, observed, &deadline, true, true);
  if (error != 0 && error != kETIMEDOUT) Sleep(1);
}

// Takes a free mutex as bionic's NormalMutexLock and RecursiveOrErrorcheck-
// MutexWait do: the type and shared bits stay, and the counter is zero while
// it is free. Returns 0, kETIMEDOUT or a shared wait's error.
int AcquireMutexState(Word* s, const LinuxTimespec* abstime, bool monotonic) {
  int32_t old_state = s->load(std::memory_order_relaxed);
  const int32_t kind = old_state & (kMutexTypeMask | kMutexSharedMask);
  const int32_t unlocked = kind, locked = kind | kMutexLocked, contended = kind | kMutexContended;
  // A process-shared mutex waits through the shared futex transport.
  const bool shared = (kind & kMutexSharedMask) != 0;
  int32_t expected = unlocked;
  if (s->compare_exchange_strong(expected, locked, std::memory_order_acquire)) return 0;
  int result = CheckPthreadDeadline(abstime);
  if (result != 0) return result;
  if ((kind & kMutexTypeMask) == 0) {
    // A normal mutex: whoever finds it free after marking it contended owns it.
    while (s->exchange(contended, std::memory_order_acquire) != unlocked) {
      if (int error = WaitPthreadWord(s, contended, abstime, monotonic, shared)) return error;
    }
    return 0;
  }
  old_state = s->load(std::memory_order_relaxed);
  for (;;) {
    if ((old_state & kMutexStateMask) == 0) {
      // Free: take it, still marked contended since others may be waiting.
      if (s->compare_exchange_weak(old_state, contended, std::memory_order_acquire)) return 0;
      continue;
    }
    if ((old_state & kMutexStateMask) == kMutexLocked) {
      const int32_t marked = (old_state & ~kMutexStateMask) | kMutexContended;
      if (!s->compare_exchange_weak(old_state, marked, std::memory_order_relaxed)) continue;
      old_state = marked;
    }
    if (int error = WaitPthreadWord(s, old_state, abstime, monotonic, shared)) return error;
    old_state = s->load(std::memory_order_relaxed);
  }
}

// Releases the state taken above, waking one waiter if it was contended.
void ReleaseMutexState(Word* s) {
  const int32_t kind = s->load(std::memory_order_relaxed) & (kMutexTypeMask | kMutexSharedMask);
  if ((s->exchange(kind, std::memory_order_release) & kMutexStateMask) == kMutexContended) {
    // The state is released whatever the wake reports: a caller told otherwise
    // would go on as if it still held the lock. Bionic ignores the wake too.
    (void)WakePthreadWord(s, false, (kind & kMutexSharedMask) != 0);
  }
}

// The part of lock/trylock/timedlock before taking the state: recursion and
// error checks. Returns -1 to go on and take the state, else the result.
int MutexPreLock(bionic_pthread_mutex_t* m, bool trylock) {
  int type = MutexType(m);
  if (type == kMutexNormal) return -1;
  if (MutexOwner(m)->load(std::memory_order_relaxed) != SelfTid()) return -1;
  if (type != kMutexRecursive) return trylock ? kEBUSY : kEDEADLK;
  Word* s = MutexState(m);
  if ((s->load(std::memory_order_relaxed) & kMutexCounterMask) == kMutexCounterMask) return kEAGAIN;
  s->fetch_add(kMutexCounterOne, std::memory_order_relaxed);
  return 0;
}
void MutexTaken(bionic_pthread_mutex_t* m) {
  if (MutexType(m) == kMutexNormal) return;
  MutexOwner(m)->store(SelfTid(), std::memory_order_relaxed);
}

// --- priority-inheritance mutexes (PTHREAD_PRIO_INHERIT) ---------------------
// Bionic's LP64 layout (pthread_mutex.cpp): word 0 is PI_MUTEX_STATE (type 3
// in bits 14-15); then the PIMutex: the type and process-shared bytes, a
// 16-bit recursion counter, and the owner word at byte 8 that the kernel's
// PI futex operations own: the owner's TID, FUTEX_WAITERS, FUTEX_OWNER_DIED.
constexpr int32_t kPiMutexState = 3 << 14;
constexpr int64_t kMutexAttrProtocolInherit = 1 << 5;  // MUTEXATTR_PROTOCOL_MASK
struct PiMutex {
  uint8_t type;
  bool shared;
  uint16_t counter;
  Word owner;
};
static_assert(sizeof(PiMutex) == 8 && alignof(PiMutex) == 4);

bool IsPiMutex(bionic_pthread_mutex_t* m) {
  return MutexState(m)->load(std::memory_order_relaxed) == kPiMutexState;
}
PiMutex& AsPiMutex(bionic_pthread_mutex_t* m) {
  return *reinterpret_cast<PiMutex*>(reinterpret_cast<char*>(m) + 4);
}

int PiMutexTryLock(PiMutex& mutex) {
  const int32_t tid = SelfTid();
  int32_t old_owner = 0;
  if (mutex.owner.compare_exchange_strong(old_owner, tid, std::memory_order_acquire,
                                          std::memory_order_relaxed)) {
    return 0;
  }
  if (tid != (old_owner & FUTEX_TID_MASK)) return kEBUSY;
  if (mutex.type == kMutexNormal) return kEBUSY;
  if (mutex.type != kMutexRecursive) return kEDEADLK;
  if (mutex.counter == 0xffff) return kEAGAIN;
  ++mutex.counter;
  return 0;
}

// Bionic's __futex_pi_lock_ex: FUTEX_LOCK_PI2 on the monotonic clock, a
// realtime deadline converted to it once. The kernel restarts FUTEX_LOCK_PI
// after a signal handler; so does this, after the handler runs.
int PiMutexTimedLock(PiMutex& mutex, const LinuxTimespec* abstime, bool monotonic) {
  int result = PiMutexTryLock(mutex);
  if (result != kEBUSY) return result;
  timespec deadline{};
  if (abstime != nullptr) {
    if (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000) return kEINVAL;
    __int128 nanos = static_cast<__int128>(abstime->tv_sec) * 1000000000 + abstime->tv_nsec;
    if (!monotonic) {
      timespec realtime{};
      clock_gettime(CLOCK_REALTIME, &realtime);
      nanos += static_cast<__int128>(gesher::MonotonicNanos()) -
               (static_cast<__int128>(realtime.tv_sec) * 1000000000 + realtime.tv_nsec);
    }
    if (nanos < 0) return kETIMEDOUT;
    deadline.tv_sec = static_cast<time_t>(nanos / 1000000000);
    deadline.tv_nsec = static_cast<long>(nanos % 1000000000);
  }
  const int operation = FUTEX_LOCK_PI2 | (mutex.shared ? 0 : FUTEX_PRIVATE_FLAG);
  const int saved_errno = errno;
  for (;;) {
    auto* interrupt = AttachSignalInterrupt();
    const long locked = ::syscall(SYS_futex, reinterpret_cast<volatile int*>(&mutex.owner),
                                  operation, 0, abstime == nullptr ? nullptr : &deadline, nullptr, 0);
    const int error = locked < 0 ? errno : 0;
    if (interrupt != nullptr) {
      DetachSignalInterrupt();
      DeliverAfterInterrupt();
    }
    if (error == kEINTR) continue;
    errno = saved_errno;
    return error;
  }
}

int PiMutexUnlock(PiMutex& mutex) {
  const int32_t tid = SelfTid();
  int32_t old_owner = tid;
  if (mutex.type == kMutexNormal) {
    if (mutex.owner.compare_exchange_strong(old_owner, 0, std::memory_order_release,
                                            std::memory_order_relaxed)) {
      return 0;
    }
  } else {
    old_owner = mutex.owner.load(std::memory_order_relaxed);
  }
  if (tid != (old_owner & FUTEX_TID_MASK)) return kEPERM;
  if (mutex.type == kMutexRecursive && mutex.counter != 0) {
    --mutex.counter;
    return 0;
  }
  if (old_owner == tid &&
      mutex.owner.compare_exchange_strong(old_owner, 0, std::memory_order_release,
                                          std::memory_order_relaxed)) {
    return 0;
  }
  // Waiters (FUTEX_WAITERS) or FUTEX_OWNER_DIED: the kernel hands it on.
  const int saved_errno = errno;
  const long unlocked = ::syscall(SYS_futex, reinterpret_cast<volatile int*>(&mutex.owner),
                                  FUTEX_UNLOCK_PI | (mutex.shared ? 0 : FUTEX_PRIVATE_FLAG), 0,
                                  nullptr, nullptr, 0);
  const int error = unlocked < 0 ? errno : 0;
  errno = saved_errno;
  return error;
}

int MutexTimedLock(bionic_pthread_mutex_t* m, const LinuxTimespec* abstime, bool monotonic) {
  if (IsPiMutex(m)) return PiMutexTimedLock(AsPiMutex(m), abstime, monotonic);
  int result = MutexPreLock(m, false);
  if (result >= 0) return result;
  result = AcquireMutexState(MutexState(m), abstime, monotonic);
  if (result != 0) return result;
  MutexTaken(m);
  return 0;
}

}  // namespace

// --- the System V entry points --------------------------------------------

extern "C" {

// Threads.

int BIONIC_SYSV gesher_bionic_pthread_attr_init(bionic_pthread_attr_t* attr) {
  *attr = DefaultThreadAttributes();
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_attr_destroy(bionic_pthread_attr_t*) { return 0; }
int BIONIC_SYSV gesher_bionic_pthread_attr_setdetachstate(bionic_pthread_attr_t* attr, int s) {
  if (s == 1) {
    attr->flags |= kAttrDetached;
  } else if (s == 0) {
    attr->flags &= ~kAttrDetached;
  } else {
    return kEINVAL;
  }
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_attr_getdetachstate(const bionic_pthread_attr_t* attr,
                                                         int* s) {
  *s = (attr->flags & kAttrDetached) ? 1 : 0;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_attr_setstacksize(bionic_pthread_attr_t* attr,
                                                       uint64_t size) {
  if (size < 16384) return kEINVAL;
  attr->stack_size = size;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_attr_getstacksize(const bionic_pthread_attr_t* attr,
                                                       uint64_t* size) {
  *size = attr->stack_size;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_attr_setguardsize(bionic_pthread_attr_t* attr,
                                                       uint64_t size) {
  attr->guard_size = size;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_attr_getguardsize(const bionic_pthread_attr_t* attr,
                                                       uint64_t* size) {
  *size = attr->guard_size;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_attr_setschedpolicy(bionic_pthread_attr_t* attr, int p) {
  attr->sched_policy = p;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_attr_setschedparam(bionic_pthread_attr_t* attr,
                                                        const int32_t* param) {
  attr->sched_priority = *param;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_attr_getschedparam(const bionic_pthread_attr_t* attr,
                                                        int32_t* param) {
  *param = attr->sched_priority;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_attr_setscope(bionic_pthread_attr_t*, int scope) {
  if (scope == 0) return 0;  // PTHREAD_SCOPE_SYSTEM
  return scope == 1 ? kEOPNOTSUPP : kEINVAL;  // PTHREAD_SCOPE_PROCESS
}
int BIONIC_SYSV gesher_bionic_pthread_attr_getstack(const bionic_pthread_attr_t* attr,
                                                   void** base, uint64_t* size) {
  *base = attr->stack_base;
  *size = attr->stack_size;
  return 0;
}

// Snapshots belong to retained pthread identities, not the querying thread or
// a reopened Windows TID. A newly created target may not have run yet; wait for
// its publication without retaining a record pointer across the unlocked wait.
int BIONIC_SYSV gesher_bionic_pthread_getattr_np(bionic_pthread_t thread,
                                                bionic_pthread_attr_t* attr) {
  return ThreadAttributes(thread, attr, false);
}

// A translated stack has a different allocation from its native callback
// stack. Publish values by retained pthread identity, never an Env pointer or
// a reopened Windows TID, so a pooled Env cannot revive a retired pthread ID.
int BIONIC_SYSV gesher_bionic___gesher_arm64_set_thread_stack(
    void* base, uint64_t size, uint64_t guard) {
  if (base == nullptr || size == 0 || guard >= size ||
      size > UINTPTR_MAX - reinterpret_cast<uintptr_t>(base)) return kEINVAL;
  bionic_pthread_t id = SelfId();
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  bionic_pthread_attr_t* attr = nullptr;
  bool* ready = nullptr;
  if (auto found = g_threads.find(id); found != g_threads.end()) {
    attr = &found->second->translated_attributes;
    ready = &found->second->translated_attributes_ready;
  } else if (auto external = g_external_threads.find(id); external != g_external_threads.end()) {
    attr = &external->second.translated_attributes;
    ready = &external->second.translated_attributes_ready;
  } else {
    return kESRCH;
  }
  *attr = DefaultThreadAttributes();
  attr->stack_base = base;
  attr->stack_size = size;
  attr->guard_size = guard;
  *ready = true;
  return 0;
}
int BIONIC_SYSV gesher_bionic___gesher_arm64_pthread_getattr_np(
    bionic_pthread_t thread, bionic_pthread_attr_t* attr) {
  return ThreadAttributes(thread, attr, true);
}

int BIONIC_SYSV gesher_bionic_pthread_create(bionic_pthread_t* thread,
                                            const bionic_pthread_attr_t* attr,
                                            void* (BIONIC_SYSV* start)(void*), void* arg) {
  ThreadDescriptor* descriptor = AllocateThreadDescriptor(0);
  if (descriptor == nullptr) return kEAGAIN;
  auto* record = new ThreadRecord();
  record->detached = attr != nullptr && (attr->flags & kAttrDetached) != 0;
  uint64_t stack = attr != nullptr && attr->stack_size != 0 ? attr->stack_size : kDefaultStack;
  bionic_pthread_t id = reinterpret_cast<bionic_pthread_t>(descriptor);
  auto* sa = new StartArg{start, arg, id, record};
  std::lock_guard<std::mutex> lock(g_threads_mutex);  // until the record is complete
  DWORD tid = 0;
  HANDLE h = CreateThread(nullptr, static_cast<SIZE_T>(stack), ThreadTrampoline, sa,
                          STACK_SIZE_PARAM_IS_A_RESERVATION, &tid);
  if (h == nullptr) {
    delete sa;
    delete record;
    ReleaseUnpublishedDescriptor(descriptor);  // never reached a caller
    return kEAGAIN;
  }
  SetDescriptorTid(id, static_cast<int32_t>(tid));
  record->handle = h;
  record->tid = static_cast<int32_t>(tid);
  g_threads[id] = record;
  if (thread) *thread = id;
  return 0;
}

int BIONIC_SYSV gesher_bionic_pthread_join(bionic_pthread_t thread, void** retval) {
  ThreadRecord* record = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_threads_mutex);
    auto it = g_threads.find(thread);
    if (it == g_threads.end() || it->second->detached) return kESRCH;
    record = it->second;
  }
  if (thread == t_self) return kEDEADLK;
  WaitForSingleObject(record->handle, INFINITE);
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  if (retval) *retval = record->retval;
  CloseHandle(record->handle);
  g_threads.erase(thread);
  delete record;
  return 0;
}

int BIONIC_SYSV gesher_bionic_pthread_detach(bionic_pthread_t thread) {
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  auto it = g_threads.find(thread);
  if (it == g_threads.end()) return kESRCH;
  ThreadRecord* record = it->second;
  if (WaitForSingleObject(record->handle, 0) == WAIT_OBJECT_0) {
    // Already finished: nothing will free the record later.
    CloseHandle(record->handle);
    g_threads.erase(it);
    delete record;
  } else {
    record->detached = true;
  }
  return 0;
}

bionic_pthread_t BIONIC_SYSV gesher_bionic_pthread_self(void) { return SelfId(); }

int BIONIC_SYSV gesher_bionic_pthread_equal(bionic_pthread_t a, bionic_pthread_t b) {
  return a == b ? 1 : 0;
}

void BIONIC_SYSV gesher_bionic_pthread_exit(void* retval) {
  FinishThread(retval);
  gesher::ThreadLeaving();  // before its exit callbacks (gesher/fork.h)
  ExitThread(0);
}

void BIONIC_SYSV gesher_bionic___pthread_cleanup_push(
    CleanupRecord* record, CleanupRoutine routine, void* argument) {
  t_cleanups.Push(record, routine, argument);
  ArmHostExit();
}

void BIONIC_SYSV gesher_bionic___pthread_cleanup_pop(CleanupRecord* record, int execute) {
  t_cleanups.Pop(record, execute != 0);
}

int32_t BIONIC_SYSV gesher_bionic_pthread_gettid_np(bionic_pthread_t thread) {
  if (thread == SelfId()) return SelfTid();
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  auto it = g_threads.find(thread);
  return it == g_threads.end() ? -1 : it->second->tid;
}

// bionic's limits: 15 bytes and the NUL, ERANGE beyond. The name is the Windows
// thread description, which debuggers, /proc/self/task/<tid>/comm and
// pthread_getname_np/PR_GET_NAME (extra_sys_bionic.cc) read.
int BIONIC_SYSV gesher_bionic_pthread_setname_np(bionic_pthread_t thread, const char* name) {
  return PthreadSetName(thread, name);
}
int BIONIC_SYSV gesher_bionic_sched_yield(void) {
  SwitchToThread();
  return 0;
}

// Mutex attributes: bionic's pthread_mutexattr_t is a long; the type is in
// the low bits.

int BIONIC_SYSV gesher_bionic_pthread_mutexattr_init(bionic_pthread_mutexattr_t* a) {
  *a = 0;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_mutexattr_destroy(bionic_pthread_mutexattr_t*) { return 0; }
int BIONIC_SYSV gesher_bionic_pthread_mutexattr_settype(bionic_pthread_mutexattr_t* a, int t) {
  if (t < 0 || t > 2) return kEINVAL;
  *a = (*a & ~int64_t{0xf}) | t;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_mutexattr_gettype(const bionic_pthread_mutexattr_t* a,
                                                       int* t) {
  *t = static_cast<int>(*a & 0xf);
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_mutexattr_setpshared(bionic_pthread_mutexattr_t* a,
                                                            int value) {
  return SetSharedAttr(a, value, kMutexAttrShared);
}
int BIONIC_SYSV gesher_bionic_pthread_mutexattr_getpshared(const bionic_pthread_mutexattr_t* a,
                                                            int* value) {
  *value = (*a & kMutexAttrShared) != 0;
  return 0;
}
// Only PTHREAD_PRIO_NONE (0) and PTHREAD_PRIO_INHERIT (1), as bionic; an
// inheriting mutex is a PI mutex (pthread_mutex_init).
int BIONIC_SYSV gesher_bionic_pthread_mutexattr_setprotocol(bionic_pthread_mutexattr_t* a,
                                                             int protocol) {
  if (protocol != 0 && protocol != 1) return kEINVAL;
  *a = (*a & ~kMutexAttrProtocolInherit) | (protocol == 1 ? kMutexAttrProtocolInherit : 0);
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_mutexattr_getprotocol(const bionic_pthread_mutexattr_t* a,
                                                             int* protocol) {
  *protocol = (*a & kMutexAttrProtocolInherit) != 0;
  return 0;
}

// Mutexes.

int BIONIC_SYSV gesher_bionic_pthread_mutex_init(bionic_pthread_mutex_t* m,
                                                const bionic_pthread_mutexattr_t* attr) {
  std::memset(m, 0, sizeof(*m));
  // bionic's mutexattr: the type in bits 0-3, process-shared in bit 4.
  int type = attr != nullptr ? static_cast<int>(*attr & 3) : 0;
  int32_t shared = attr != nullptr && (*attr & kMutexAttrShared) != 0 ? kMutexSharedMask : 0;
  // PTHREAD_PRIO_INHERIT (the protocol in bit 5): bionic's PI mutex.
  if (attr != nullptr && (*attr & kMutexAttrProtocolInherit) != 0) {
    MutexState(m)->store(kPiMutexState);
    PiMutex& pi = AsPiMutex(m);
    pi.type = static_cast<uint8_t>(type);
    pi.shared = shared != 0;
    return 0;
  }
  MutexState(m)->store((type << 14) | shared);
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_mutex_destroy(bionic_pthread_mutex_t* m) {
  if (!IsPiMutex(m)) return 0;
  // Bionic's PIMutexDestroy: only an unlocked PI mutex, made unusable.
  int32_t unlocked = 0;
  if (!AsPiMutex(m).owner.compare_exchange_strong(unlocked, static_cast<int32_t>(0xffffffff),
                                                  std::memory_order_relaxed)) {
    return kEBUSY;
  }
  MutexState(m)->store(0xffff);
  return 0;
}

int BIONIC_SYSV gesher_bionic_pthread_mutex_lock(bionic_pthread_mutex_t* m) {
  return MutexTimedLock(m, nullptr, false);
}

int BIONIC_SYSV gesher_bionic_pthread_mutex_trylock(bionic_pthread_mutex_t* m) {
  if (IsPiMutex(m)) return PiMutexTryLock(AsPiMutex(m));
  int r = MutexPreLock(m, true);
  if (r >= 0) return r;
  Word* s = MutexState(m);
  int32_t unlocked = s->load(std::memory_order_relaxed) & (kMutexTypeMask | kMutexSharedMask);
  if (!s->compare_exchange_strong(unlocked, unlocked | kMutexLocked, std::memory_order_acquire)) {
    return kEBUSY;
  }
  MutexTaken(m);
  return 0;
}

int BIONIC_SYSV gesher_bionic_pthread_mutex_timedlock(bionic_pthread_mutex_t* m,
                                                     const LinuxTimespec* abstime) {
  return MutexTimedLock(m, abstime, false);
}
int BIONIC_SYSV gesher_bionic_pthread_mutex_timedlock_monotonic_np(
    bionic_pthread_mutex_t* m, const LinuxTimespec* abstime) {
  return MutexTimedLock(m, abstime, true);
}
int BIONIC_SYSV gesher_bionic_pthread_mutex_clocklock(
    bionic_pthread_mutex_t* m, int clock, const LinuxTimespec* abstime) {
  if (clock != 0 && clock != 1) return kEINVAL;
  return MutexTimedLock(m, abstime, clock == 1);
}

int BIONIC_SYSV gesher_bionic_pthread_mutex_unlock(bionic_pthread_mutex_t* m) {
  if (IsPiMutex(m)) return PiMutexUnlock(AsPiMutex(m));
  int type = MutexType(m);
  Word* s = MutexState(m);
  if (type != kMutexNormal) {
    if (MutexOwner(m)->load(std::memory_order_relaxed) != SelfTid()) return kEPERM;
    if ((s->load(std::memory_order_relaxed) & kMutexCounterMask) != 0) {
      s->fetch_sub(kMutexCounterOne, std::memory_order_relaxed);
      return 0;
    }
    MutexOwner(m)->store(0, std::memory_order_relaxed);
  }
  ReleaseMutexState(s);
  return 0;
}

// Condition variables: word 0 is a sequence number bumped by each signal;
// word 1 keeps the Android clock and shared attribute bits.
constexpr int kCondShared = 1, kCondMonotonic = 2;

int BIONIC_SYSV gesher_bionic_pthread_condattr_init(bionic_pthread_condattr_t* a) {
  *a = 0;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_condattr_destroy(bionic_pthread_condattr_t*) { return 0; }
int BIONIC_SYSV gesher_bionic_pthread_condattr_setclock(bionic_pthread_condattr_t* a, int clock) {
  if (clock != 0 && clock != 1) return kEINVAL;
  *a = (*a & ~int64_t{kCondMonotonic}) | (clock == 1 ? kCondMonotonic : 0);
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_condattr_getclock(const bionic_pthread_condattr_t* a,
                                                        int* clock) {
  *clock = (*a & kCondMonotonic) != 0;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_condattr_setpshared(bionic_pthread_condattr_t* a, int value) {
  return SetSharedAttr(a, value, kCondShared);
}
int BIONIC_SYSV gesher_bionic_pthread_condattr_getpshared(const bionic_pthread_condattr_t* a,
                                                           int* value) {
  *value = (*a & kCondShared) != 0;
  return 0;
}

int BIONIC_SYSV gesher_bionic_pthread_cond_init(bionic_pthread_cond_t* c,
                                               const bionic_pthread_condattr_t* attr) {
  std::memset(c, 0, sizeof(*c));
  if (attr != nullptr) W(c, 1)->store(static_cast<int>(*attr & (kCondShared | kCondMonotonic)));
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_cond_destroy(bionic_pthread_cond_t*) { return 0; }

namespace {
int CondWait(bionic_pthread_cond_t* c, bionic_pthread_mutex_t* m, const LinuxTimespec* abstime,
             bool monotonic) {
  int result = CheckPthreadDeadline(abstime);
  if (result != 0) return result;
  Word* seq = W(c, 0);
  int32_t observed = seq->load(std::memory_order_relaxed);
  if (int error = gesher_bionic_pthread_mutex_unlock(m)) return error;
  const bool shared = (W(c, 1)->load() & kCondShared) != 0;
  const int error = WaitPthreadWord(seq, observed, abstime, monotonic, shared);
  const int reacquire = gesher_bionic_pthread_mutex_lock(m);
  return reacquire != 0 ? reacquire : error;
}
}  // namespace

int BIONIC_SYSV gesher_bionic_pthread_cond_wait(bionic_pthread_cond_t* c,
                                               bionic_pthread_mutex_t* m) {
  return CondWait(c, m, nullptr, false);
}
int BIONIC_SYSV gesher_bionic_pthread_cond_timedwait(bionic_pthread_cond_t* c,
                                                    bionic_pthread_mutex_t* m,
                                                    const LinuxTimespec* abstime) {
  return CondWait(c, m, abstime, (W(c, 1)->load() & kCondMonotonic) != 0);
}
int BIONIC_SYSV gesher_bionic_pthread_cond_timedwait_monotonic_np(bionic_pthread_cond_t* c,
                                                                 bionic_pthread_mutex_t* m,
                                                                 const LinuxTimespec* abstime) {
  return CondWait(c, m, abstime, true);
}
int BIONIC_SYSV gesher_bionic_pthread_cond_clockwait(
    bionic_pthread_cond_t* c, bionic_pthread_mutex_t* m, int clock,
    const LinuxTimespec* abstime) {
  if (clock != 0 && clock != 1) return kEINVAL;
  // An explicit clock overrides the condvar attribute without mutating it.
  return CondWait(c, m, abstime, clock == 1);
}
int BIONIC_SYSV gesher_bionic_pthread_cond_signal(bionic_pthread_cond_t* c) {
  W(c, 0)->fetch_add(1, std::memory_order_release);
  return WakePthreadWord(W(c, 0), false, (W(c, 1)->load() & kCondShared) != 0);
}
int BIONIC_SYSV gesher_bionic_pthread_cond_broadcast(bionic_pthread_cond_t* c) {
  W(c, 0)->fetch_add(1, std::memory_order_release);
  return WakePthreadWord(W(c, 0), true, (W(c, 1)->load() & kCondShared) != 0);
}

// Read-write locks: word 0 is -1 (a writer), 0 (free) or the reader count;
// word 1 records the writer's thread id. Both fit the existing LP64 object.
// Android reserves 29 bits for readers; reject exhaustion before addition.
constexpr int32_t kRwlockMaxReaders = (1 << 29) - 1;

int BIONIC_SYSV gesher_bionic_pthread_rwlockattr_init(bionic_pthread_rwlockattr_t* a) {
  *a = 0;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_rwlockattr_destroy(bionic_pthread_rwlockattr_t*) { return 0; }
int BIONIC_SYSV gesher_bionic_pthread_rwlockattr_setpshared(bionic_pthread_rwlockattr_t* a,
                                                             int value) {
  return SetSharedAttr(a, value, 1);
}
int BIONIC_SYSV gesher_bionic_pthread_rwlockattr_getpshared(const bionic_pthread_rwlockattr_t* a,
                                                             int* value) {
  *value = (*a & 1) != 0;
  return 0;
}

int BIONIC_SYSV gesher_bionic_pthread_rwlock_init(bionic_pthread_rwlock_t* rw,
                                                 const bionic_pthread_rwlockattr_t* attr) {
  std::memset(rw, 0, sizeof(*rw));
  if (attr != nullptr) W(rw, 2)->store(static_cast<int>(*attr & 1));
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_destroy(bionic_pthread_rwlock_t* rw) {
  return W(rw, 0)->load(std::memory_order_relaxed) == 0 ? 0 : kEBUSY;
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_tryrdlock(bionic_pthread_rwlock_t* rw) {
  Word* s = W(rw, 0);
  int32_t v = s->load(std::memory_order_relaxed);
  while (v >= 0) {
    if (v >= kRwlockMaxReaders) return kEAGAIN;
    if (s->compare_exchange_weak(v, v + 1, std::memory_order_acquire)) return 0;
  }
  return kEBUSY;
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_trywrlock(bionic_pthread_rwlock_t* rw) {
  int32_t v = 0;
  if (!W(rw, 0)->compare_exchange_strong(v, -1, std::memory_order_acquire)) return kEBUSY;
  W(rw, 1)->store(SelfTid(), std::memory_order_relaxed);
  return 0;
}

namespace {
int RwlockTimedLock(bionic_pthread_rwlock_t* rw, const LinuxTimespec* abstime,
                    bool monotonic, bool writer) {
  if (W(rw, 1)->load(std::memory_order_relaxed) == SelfTid()) return kEDEADLK;
  Word* s = W(rw, 0);
  const bool shared = W(rw, 2)->load(std::memory_order_relaxed) != 0;
  for (;;) {
    int result = writer ? gesher_bionic_pthread_rwlock_trywrlock(rw)
                        : gesher_bionic_pthread_rwlock_tryrdlock(rw);
    if (result != kEBUSY) return result;
    result = CheckPthreadDeadline(abstime);
    if (result != 0) return result;
    int32_t observed = s->load(std::memory_order_relaxed);
    // An unlock can have raced the try call. Do not wait on a free/readable
    // state and lose the wake that happened before this snapshot.
    if (writer ? observed == 0 : observed >= 0) continue;
    if (int error = WaitPthreadWord(s, observed, abstime, monotonic, shared)) return error;
  }
}
}  // namespace

int BIONIC_SYSV gesher_bionic_pthread_rwlock_rdlock(bionic_pthread_rwlock_t* rw) {
  return RwlockTimedLock(rw, nullptr, true, false);
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_wrlock(bionic_pthread_rwlock_t* rw) {
  return RwlockTimedLock(rw, nullptr, true, true);
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_timedrdlock(
    bionic_pthread_rwlock_t* rw, const LinuxTimespec* abstime) {
  return RwlockTimedLock(rw, abstime, false, false);
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_timedwrlock(
    bionic_pthread_rwlock_t* rw, const LinuxTimespec* abstime) {
  return RwlockTimedLock(rw, abstime, false, true);
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_timedrdlock_monotonic_np(
    bionic_pthread_rwlock_t* rw, const LinuxTimespec* abstime) {
  return RwlockTimedLock(rw, abstime, true, false);
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_timedwrlock_monotonic_np(
    bionic_pthread_rwlock_t* rw, const LinuxTimespec* abstime) {
  return RwlockTimedLock(rw, abstime, true, true);
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_clockrdlock(
    bionic_pthread_rwlock_t* rw, int clock, const LinuxTimespec* abstime) {
  if (clock != 0 && clock != 1) return kEINVAL;
  return RwlockTimedLock(rw, abstime, clock == 1, false);
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_clockwrlock(
    bionic_pthread_rwlock_t* rw, int clock, const LinuxTimespec* abstime) {
  if (clock != 0 && clock != 1) return kEINVAL;
  return RwlockTimedLock(rw, abstime, clock == 1, true);
}
int BIONIC_SYSV gesher_bionic_pthread_rwlock_unlock(bionic_pthread_rwlock_t* rw) {
  Word* s = W(rw, 0);
  int32_t v = s->load(std::memory_order_relaxed);
  if (v == -1) {
    if (W(rw, 1)->load(std::memory_order_relaxed) != SelfTid()) return kEPERM;
    W(rw, 1)->store(0, std::memory_order_relaxed);
    s->store(0, std::memory_order_release);
    return WakePthreadWord(s, true, W(rw, 2)->load() != 0);
  }
  if (v <= 0) return kEPERM;
  if (s->fetch_sub(1, std::memory_order_release) == 1)
    return WakePthreadWord(s, true, W(rw, 2)->load() != 0);
  return 0;
}

int BIONIC_SYSV gesher_bionic_pthread_barrierattr_init(bionic_pthread_barrierattr_t* a) {
  *a = 0;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_barrierattr_destroy(bionic_pthread_barrierattr_t* a) {
  *a = 0;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_barrierattr_getpshared(
    const bionic_pthread_barrierattr_t* a, int* value) {
  *value = *a & 1;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_barrierattr_setpshared(
    bionic_pthread_barrierattr_t* a, int value) {
  // Android treats values other than PTHREAD_PROCESS_SHARED as private.
  *a = (*a & ~1) | (value == 1 ? 1 : 0);
  return 0;
}

int BIONIC_SYSV gesher_bionic_pthread_barrier_init(
    bionic_pthread_barrier_t* storage, const bionic_pthread_barrierattr_t* a, unsigned count) {
  if (count == 0) return kEINVAL;
  new (storage) Barrier{count, a != nullptr && (*a & 1) != 0, 0};
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_barrier_destroy(bionic_pthread_barrier_t* storage) {
  auto& barrier = AsBarrier(storage);
  if (barrier.count == 0) return kEINVAL;
  int32_t progress;
  while ((progress = barrier.progress.load(std::memory_order_acquire)) < 0) {
    WaitBarrierProgress(&barrier.progress, progress, barrier.shared);
  }
  if (progress != 0) return kEBUSY;
  barrier.count = 0;
  return 0;
}
int BIONIC_SYSV gesher_bionic_pthread_barrier_wait(bionic_pthread_barrier_t* storage) {
  auto& barrier = AsBarrier(storage);
  const uint32_t count = barrier.count;
  if (count == 0) return kEINVAL;
  if (count == 1) {
    // A single participant has no peers to synchronize with.
    return -1;  // PTHREAD_BARRIER_SERIAL_THREAD
  }
  const bool shared = barrier.shared;
  auto* progress = &barrier.progress;
  bool serial;
  int32_t current = progress->load(std::memory_order_acquire);
  for (;;) {
    if (current < 0) {
      WaitBarrierProgress(progress, current, shared);
      current = progress->load(std::memory_order_acquire);
      continue;
    }
    if (current == INT_MAX) return kEAGAIN;
    const int32_t arrived = current + 1;
    serial = static_cast<uint32_t>(arrived) == count;
    if (progress->compare_exchange_weak(current, serial ? -arrived : arrived,
          std::memory_order_acq_rel, std::memory_order_acquire)) break;
  }

  if (serial) {
    // The acquire/release arrival chain publishes each participant's writes
    // when the last arrival switches the counter to the departing phase.
    WakePthreadWord(progress, true, shared);
  } else {
    while ((current = progress->load(std::memory_order_acquire)) >= 0) {
      WaitBarrierProgress(progress, current, shared);
    }
  }
  if (progress->fetch_add(1, std::memory_order_acq_rel) == -1) {
    WakePthreadWord(progress, true, shared);
  }
  return serial ? -1 : 0;
}

// Once.

int BIONIC_SYSV gesher_bionic_pthread_once(bionic_pthread_once_t* once,
                                          void (BIONIC_SYSV* init)(void)) {
  Word* s = reinterpret_cast<Word*>(once);
  if (s->load(std::memory_order_acquire) == 2) return 0;
  int32_t expected = 0;
  if (s->compare_exchange_strong(expected, 1, std::memory_order_acquire)) {
    init();
    s->store(2, std::memory_order_release);
    FutexWake(s, true);
    return 0;
  }
  for (int32_t v; (v = s->load(std::memory_order_acquire)) != 2;) FutexWait(s, v);
  return 0;
}

// Thread-specific keys.

int BIONIC_SYSV gesher_bionic_pthread_key_create(bionic_pthread_key_t* key,
                                                void (BIONIC_SYSV* dtor)(void*)) {
  std::lock_guard<std::mutex> lock(g_keys_mutex);
  for (int i = 0; i < kKeysMax; ++i) {
    if (g_key_live_generations[i].load(std::memory_order_relaxed) == 0 &&
        g_key_generations[i] != UINT64_MAX) {
      ++g_key_generations[i];
      g_key_dtors[i] = dtor;
      g_key_live_generations[i].store(g_key_generations[i], std::memory_order_release);
      *key = i;
      return 0;
    }
  }
  return kEAGAIN;
}

int BIONIC_SYSV gesher_bionic_pthread_key_delete(bionic_pthread_key_t key) {
  if (key < 0 || key >= kKeysMax) return kEINVAL;
  std::lock_guard<std::mutex> lock(g_keys_mutex);
  if (g_key_live_generations[key].load(std::memory_order_relaxed) == 0) return kEINVAL;
  g_key_live_generations[key].store(0, std::memory_order_release);
  g_key_dtors[key] = nullptr;
  return 0;
}

void* BIONIC_SYSV gesher_bionic_pthread_getspecific(bionic_pthread_key_t key) {
  if (key < 0 || key >= kKeysMax) return nullptr;
  const uint64_t generation = g_key_live_generations[key].load(std::memory_order_acquire);
  if (generation == 0 || t_key_generations[key] != generation) {
    t_key_values[key] = nullptr;
    t_key_generations[key] = 0;
    return nullptr;
  }
  return t_key_values[key];
}

int BIONIC_SYSV gesher_bionic_pthread_setspecific(bionic_pthread_key_t key, const void* value) {
  if (key < 0 || key >= kKeysMax) return kEINVAL;
  const uint64_t generation = g_key_live_generations[key].load(std::memory_order_acquire);
  if (generation == 0) return kEINVAL;
  // Stamp the observed live generation, even if deletion/reuse overlaps this
  // assignment. A later read or exit round then rejects the obsolete value.
  t_key_values[key] = const_cast<void*>(value);
  t_key_generations[key] = generation;
  if (value != nullptr) ArmHostExit();
  return 0;
}

// C++ thread_local destructors (libc++abi calls this for every thread_local
// object with a destructor). Run when the thread ends, before its keys.
int BIONIC_SYSV gesher_bionic_cxa_thread_atexit_impl(void (BIONIC_SYSV* dtor)(void*), void* obj,
                                                    void* dso) {
  if (t_thread_atexit == nullptr) t_thread_atexit = new std::vector<ThreadAtExit>();
  auto* owner = elf::RetainForAddress(dso);
  if (owner == nullptr) owner = elf::RetainForAddress(reinterpret_cast<void*>(dtor));
  t_thread_atexit->push_back({dtor, obj, owner});
  ArmHostExit();
  return 0;
}

// pthread_atfork/__register_atfork: run by fork in translated arm64 code
// (process_bionic.cc, ADR 0092), as bionic runs them: prepare handlers last
// registered first, parent and child handlers in registration order.
// A library's handlers carry its __dso_handle (the NDK's pthread_atfork, in
// crtbegin_so, passes it): its __cxa_finalize(dso), run by its finalizer when
// dlclose unloads it, unregisters them (UnregisterAtfork), as bionic does.
// Handlers without a dso can never be unregistered: their library stays
// loaded for good.
int BIONIC_SYSV gesher_bionic_register_atfork(void* prepare, void* parent, void* child, void* dso) {
  if (dso == nullptr) {
    elf::KeepResidentForAddress(prepare);
    elf::KeepResidentForAddress(parent);
    elf::KeepResidentForAddress(child);
  }
  return gesher::bionic::RegisterAtfork(prepare, parent, child, dso);
}
// A pthread_atfork that reaches the shim itself (not the NDK's crtbegin_so
// wrapper) has no dso argument.
int BIONIC_SYSV gesher_bionic_pthread_atfork(void* prepare, void* parent, void* child) {
  return gesher_bionic_register_atfork(prepare, parent, child, nullptr);
}

}  // extern "C"

uint64_t PthreadSelfId() { return SelfId(); }

// --- fork (ADR 0092) ----------------------------------------------------------

namespace {
struct AtforkHandlers {
  void* prepare;
  void* parent;
  void* child;
  void* dso;  // the registering library's __dso_handle, or null
};
std::mutex g_atfork_mutex;
std::vector<AtforkHandlers> g_atfork;
// Forks running handlers (prepare taken, parent or child not yet done), under
// g_atfork_mutex: an unregistration waits for them, so no handler of a
// library runs after its unload (bionic holds its atfork lock from prepare to
// parent/child). A handler that unregisters on its own thread does not wait.
std::condition_variable g_atfork_cv;
int g_atfork_running = 0;
thread_local bool t_running_atfork = false;

std::vector<AtforkHandlers> AtforkSnapshot() {
  std::lock_guard<std::mutex> lock(g_atfork_mutex);
  return g_atfork;
}
void CallHandler(void* handler) {
  if (handler != nullptr) reinterpret_cast<void(BIONIC_SYSV*)()>(handler)();
}

}  // namespace

int RegisterAtfork(void* prepare, void* parent, void* child, void* dso) {
  std::lock_guard<std::mutex> lock(g_atfork_mutex);
  g_atfork.push_back({prepare, parent, child, dso});
  return 0;
}

void UnregisterAtfork(void* dso) {
  if (dso == nullptr) return;
  std::unique_lock<std::mutex> lock(g_atfork_mutex);
  if (!t_running_atfork) g_atfork_cv.wait(lock, [] { return g_atfork_running == 0; });
  std::erase_if(g_atfork, [dso](const AtforkHandlers& h) { return h.dso == dso; });
}

void RunAtforkPrepare() {
  std::vector<AtforkHandlers> handlers;
  {
    std::lock_guard<std::mutex> lock(g_atfork_mutex);
    ++g_atfork_running;
    handlers = g_atfork;
  }
  t_running_atfork = true;
  for (auto it = handlers.rbegin(); it != handlers.rend(); ++it) CallHandler(it->prepare);
}
void RunAtforkParent() {
  for (const AtforkHandlers& h : AtforkSnapshot()) CallHandler(h.parent);
  t_running_atfork = false;
  {
    std::lock_guard<std::mutex> lock(g_atfork_mutex);
    if (g_atfork_running > 0) --g_atfork_running;
  }
  g_atfork_cv.notify_all();
}
void RunAtforkChild() {
  for (const AtforkHandlers& h : AtforkSnapshot()) CallHandler(h.child);
  t_running_atfork = false;
  // Only the forking thread exists here: no other fork is running.
  std::lock_guard<std::mutex> lock(g_atfork_mutex);
  g_atfork_running = 0;
}

void PthreadForkPrepare() {
  SelfId();  // the forking thread's identity exists before the registry is held
}

// Only the forking thread exists in the child. The parent's other threads
// are no threads of the child: their records are dropped and their pthread_t
// values report ESRCH, as their descriptors' tids are cleared. The forking
// thread keeps its pthread_t, with the child's thread id and pid.
void PthreadForkChild() {
  const bionic_pthread_t self = t_self;
  HANDLE current = nullptr;
  DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &current,
                  THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_LIMITED_INFORMATION | SYNCHRONIZE,
                  FALSE, 0);
  for (auto it = g_threads.begin(); it != g_threads.end();) {
    if (it->first == self) {
      if (it->second->handle != nullptr) CloseHandle(it->second->handle);
      it->second->handle = current;
      it->second->tid = static_cast<int32_t>(gettid());
      current = nullptr;
      ++it;
      continue;
    }
    if (it->second->handle != nullptr) CloseHandle(it->second->handle);
    SetDescriptorTid(it->first, 0);
    delete it->second;
    it = g_threads.erase(it);
  }
  for (auto it = g_external_threads.begin(); it != g_external_threads.end();) {
    if (it->first == self) {
      if (it->second.handle != nullptr) CloseHandle(it->second.handle);
      it->second.handle = current;
      current = nullptr;
      ++it;
      continue;
    }
    if (it->second.handle != nullptr) CloseHandle(it->second.handle);
    SetDescriptorTid(it->first, 0);
    it = g_external_threads.erase(it);
  }
  if (current != nullptr) CloseHandle(current);
  for (CpuClock& clock : g_cpu_clocks) {
    if (clock.thread == self || clock.handle == nullptr) continue;
    CloseHandle(clock.handle);
    clock = CpuClock{};
  }
  if (self != 0) {
    auto* descriptor = reinterpret_cast<ThreadDescriptor*>(self);
    __atomic_store_n(&descriptor->tid, static_cast<int32_t>(gettid()), __ATOMIC_RELEASE);
    descriptor->cached_pid = static_cast<uint32_t>(GetCurrentProcessId()) & 0x7fffffffu;
  }
}

bool OnlyProgramThread() {
  const bionic_pthread_t self = SelfId();
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  for (const auto& [id, record] : g_threads) {
    if (id == self || record->handle == nullptr) continue;
    if (WaitForSingleObject(record->handle, 0) == WAIT_TIMEOUT) return false;
  }
  return true;
}

namespace {
// g_threads_mutex protects the retained objects through Get/SetThreadDescription.
// No thread ID is reopened and no borrowed handle escapes this critical section.
HANDLE NameTarget(uint64_t thread, uint64_t self) {
  HANDLE target = nullptr;
  if (thread == self) target = GetCurrentThread();
  else {
    auto found = g_threads.find(thread);
    if (found != g_threads.end()) target = found->second->handle;
    auto external = g_external_threads.find(thread);
    if (external != g_external_threads.end()) target = external->second.handle;
  }
  if (!target || GetProcessIdOfThread(target) != GetCurrentProcessId() ||
      WaitForSingleObject(target, 0) != WAIT_TIMEOUT) return nullptr;
  return target;
}
}
int PthreadSignalTarget(uint64_t thread, void** handle) {
  uint64_t self = SelfId();
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  ReapCpuClocks();
  HANDLE target = NameTarget(thread, self);
  if (target == nullptr) return kESRCH;
  HANDLE retained = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), target, GetCurrentProcess(), &retained,
                       THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0)) {
    return kEAGAIN;
  }
  *handle = retained;
  return 0;
}
int PthreadSignalTargetByTid(uint32_t tid, void** handle) {
  if (handle == nullptr || *handle != nullptr) return kEINVAL;
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  HANDLE target = nullptr;
  const auto matches = [tid](HANDLE candidate) {
    return candidate != nullptr && GetThreadId(candidate) == tid &&
        GetProcessIdOfThread(candidate) == GetCurrentProcessId() &&
        WaitForSingleObject(candidate, 0) == WAIT_TIMEOUT;
  };
  for (const auto& entry : g_threads) {
    if (matches(entry.second->handle)) { target = entry.second->handle; break; }
  }
  if (target == nullptr) {
    for (const auto& entry : g_external_threads) {
      if (matches(entry.second.handle)) { target = entry.second.handle; break; }
    }
  }
  if (target == nullptr) return kESRCH;
  HANDLE retained = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), target, GetCurrentProcess(), &retained,
                       THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0)) return kEAGAIN;
  *handle = retained;
  return 0;
}
int PthreadSetName(uint64_t thread, const char* name) {
  if (name == nullptr) return kEINVAL;
  if (std::strlen(name) >= 16) return kERANGE;
  wchar_t wide[16];
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wide, 16) <= 0) return kEINVAL;
  uint64_t self = SelfId();
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  ReapCpuClocks();
  HANDLE target = NameTarget(thread, self);
  if (!target) return kESRCH;
  return SUCCEEDED(SetThreadDescription(target, wide)) ? 0 : kESRCH;
}
int PthreadGetName(uint64_t thread, char* name, size_t size) {
  if (name == nullptr) return kEINVAL;
  if (size < 16) return kERANGE;
  uint64_t self = SelfId();
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  ReapCpuClocks();
  HANDLE target = NameTarget(thread, self);
  if (!target) return kESRCH;
  PWSTR description = nullptr;
  if (FAILED(GetThreadDescription(target, &description))) return kESRCH;
  int count = description ? WideCharToMultiByte(CP_UTF8, 0, description, -1, nullptr, 0, nullptr, nullptr) : 1;
  std::string text(count > 0 ? count : 0, '\0');
  bool converted = count > 0 && (!description ||
      WideCharToMultiByte(CP_UTF8, 0, description, -1, text.data(), count, nullptr, nullptr) == count);
  if (description) LocalFree(description);
  if (!converted) return kEINVAL;
  text.resize(static_cast<size_t>(count - 1));
  size_t length = text.size() < 15 ? text.size() : 15;
  if (length < text.size()) {
    while (length && (static_cast<unsigned char>(text[length]) & 0xc0) == 0x80) --length;
  }
  std::memcpy(name, text.data(), length);
  name[length] = 0;
  return 0;
}

int PthreadCpuClock(uint64_t thread, int* clock_id) {
  if (clock_id == nullptr) return kEINVAL;
  // SelfId can allocate an identity for a host/ART-created caller. Other
  // identities must come from the live bionic registry, never a cast handle.
  uint64_t self = SelfId();
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  ReapCpuClocks();
  HANDLE target = nullptr;
  if (thread == self) {
    target = GetCurrentThread();
  } else {
    auto found = g_threads.find(thread);
    if (found != g_threads.end()) target = found->second->handle;
    auto external = g_external_threads.find(thread);
    if (external != g_external_threads.end()) {
      target = external->second.handle;
      if (target == nullptr) return kEAGAIN;
    }
  }
  // A previously acquired clock also retains an externally created caller.
  for (const auto& clock : g_cpu_clocks) {
    if (clock.handle != nullptr && clock.thread == thread) {
      *clock_id = clock.id;
      return 0;
    }
  }
  if (target == nullptr || WaitForSingleObject(target, 0) != WAIT_TIMEOUT) return kESRCH;
  if (g_next_cpu_clock < INT_MIN) return kEAGAIN;
  for (auto& clock : g_cpu_clocks) {
    if (clock.handle != nullptr) continue;
    HANDLE retained = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), target, GetCurrentProcess(), &retained,
                         THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0)) return kEAGAIN;
    clock = {thread, retained, static_cast<int>(g_next_cpu_clock--)};
    *clock_id = clock.id;
    return 0;
  }
  return kEAGAIN;
}

int ReadPthreadCpuClock(int clock_id, int64_t* nanos) {
  std::lock_guard<std::mutex> lock(g_threads_mutex);
  ReapCpuClocks();
  for (const auto& clock : g_cpu_clocks) {
    if (clock.handle == nullptr || clock.id != clock_id) continue;
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(clock.handle, &created, &exited, &kernel, &user)) return kEINVAL;
    auto ticks = [](FILETIME t) {
      return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
    };
    *nanos = static_cast<int64_t>((ticks(kernel) + ticks(user)) * 100);
    return 0;
  }
  return kEINVAL;
}

void RegisterPthread(SymbolTable& t) {
#define P(name) t[#name] = reinterpret_cast<void*>(&gesher_bionic_##name)
  P(pthread_attr_init);
  P(pthread_attr_destroy);
  P(pthread_attr_setdetachstate);
  P(pthread_attr_getdetachstate);
  P(pthread_attr_setstacksize);
  P(pthread_attr_getstacksize);
  P(pthread_attr_setguardsize);
  P(pthread_attr_getguardsize);
  P(pthread_attr_setschedpolicy);
  P(pthread_attr_setschedparam);
  P(pthread_attr_getschedparam);
  P(pthread_attr_setscope);
  P(pthread_attr_getstack);
  P(pthread_getattr_np);
  P(__gesher_arm64_set_thread_stack);
  P(__gesher_arm64_pthread_getattr_np);
  P(pthread_create);
  P(pthread_join);
  P(pthread_detach);
  P(pthread_self);
  P(pthread_equal);
  P(pthread_exit);
  P(__pthread_cleanup_push);
  P(__pthread_cleanup_pop);
  P(pthread_gettid_np);
  P(pthread_setname_np);
  P(sched_yield);
  P(pthread_mutexattr_init);
  P(pthread_mutexattr_destroy);
  P(pthread_mutexattr_settype);
  P(pthread_mutexattr_gettype);
  P(pthread_mutexattr_setpshared);
  P(pthread_mutexattr_getpshared);
  P(pthread_mutexattr_setprotocol);
  P(pthread_mutexattr_getprotocol);
  P(pthread_mutex_init);
  P(pthread_mutex_destroy);
  P(pthread_mutex_lock);
  P(pthread_mutex_trylock);
  P(pthread_mutex_timedlock);
  P(pthread_mutex_timedlock_monotonic_np);
  P(pthread_mutex_clocklock);
  P(pthread_mutex_unlock);
  P(pthread_condattr_init);
  P(pthread_condattr_destroy);
  P(pthread_condattr_setclock);
  P(pthread_condattr_getclock);
  P(pthread_condattr_setpshared);
  P(pthread_condattr_getpshared);
  P(pthread_cond_init);
  P(pthread_cond_destroy);
  P(pthread_cond_wait);
  P(pthread_cond_timedwait);
  P(pthread_cond_timedwait_monotonic_np);
  P(pthread_cond_clockwait);
  P(pthread_cond_signal);
  P(pthread_cond_broadcast);
  P(pthread_rwlockattr_init);
  P(pthread_rwlockattr_destroy);
  P(pthread_rwlockattr_setpshared);
  P(pthread_rwlockattr_getpshared);
  P(pthread_rwlock_init);
  P(pthread_rwlock_destroy);
  P(pthread_rwlock_rdlock);
  P(pthread_rwlock_tryrdlock);
  P(pthread_rwlock_wrlock);
  P(pthread_rwlock_trywrlock);
  P(pthread_rwlock_timedrdlock);
  P(pthread_rwlock_timedwrlock);
  P(pthread_rwlock_timedrdlock_monotonic_np);
  P(pthread_rwlock_timedwrlock_monotonic_np);
  P(pthread_rwlock_clockrdlock);
  P(pthread_rwlock_clockwrlock);
  P(pthread_rwlock_unlock);
  P(pthread_barrierattr_init);
  P(pthread_barrierattr_destroy);
  P(pthread_barrierattr_getpshared);
  P(pthread_barrierattr_setpshared);
  P(pthread_barrier_init);
  P(pthread_barrier_destroy);
  P(pthread_barrier_wait);
  P(pthread_once);
  P(pthread_key_create);
  P(pthread_key_delete);
  P(pthread_getspecific);
  P(pthread_setspecific);
#undef P
  t["__cxa_thread_atexit_impl"] = reinterpret_cast<void*>(&gesher_bionic_cxa_thread_atexit_impl);
  t["__register_atfork"] = reinterpret_cast<void*>(&gesher_bionic_register_atfork);
  t["pthread_atfork"] = reinterpret_cast<void*>(&gesher_bionic_pthread_atfork);
}

}  // namespace gesher::bionic

// fork (gesher/fork.h): the thread registry, descriptor slabs, keys and
// pthread_atfork list in a forked child.
GESHER_FORK_LOCK(gesher::kForkOrderProcess, std::mutex, gesher::bionic::g_atfork_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLeaf, std::condition_variable, gesher::bionic::g_atfork_cv);
GESHER_FORK_LOCK(gesher::kForkOrderProcess, std::mutex, gesher::bionic::g_threads_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderProcess, std::mutex, gesher::bionic::g_descriptor_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderProcess, std::mutex, gesher::bionic::g_keys_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLeaf, std::condition_variable,
                 gesher::bionic::g_thread_attributes_changed);
