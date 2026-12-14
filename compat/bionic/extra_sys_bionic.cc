// gesher bionic shim: system-level functions beyond the core files
// (docs/native-libs.md, ADR 0057): POSIX semaphores, scheduling parameters,
// pthread spinlocks and the timed and attribute forms the core lacks,
// resource usage (with reaped children's), utime/utimes, clock_nanosleep, sysinfo, prctl, getrandom,
// memfd_create, madvise, dup3, flock and lockf, statfs, the xattr
// family, the mount table and mount. Registered (from
// RegisterExtra) before the core files, so their definitions win.

#include "extra_bionic.h"

#include <gesher/bionic_shim.h>
#include <gesher/elf_loader.h>
#include <gesher/clocks.h>
#include <gesher/procfs_fd.h>
#include <gesher/ptrace_state.h>
#include <gesher/xattr.h>
#include <gesher/futex_interrupt.h>
#include <gesher/record_locks.h>
#include <gesher/resource_limits.h>

#include <windows.h>
// bcrypt.h needs windows.h first.
#include <bcrypt.h>
#define PSAPI_VERSION 2
#include <psapi.h>

#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <io.h>
#include <linux/futex.h>
#include <mntent.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>

extern "C" int gesher_is_socket(int fd);  // gesher-base (socket.cc)

namespace gesher::bionic {

// fcntl F_SETLKW/F_OFD_SETLKW (shim_internal.h): the wait in gesher-base
// watches this thread's signal-interrupt flag; signals run here, and the
// call restarts or fails with EINTR as Linux's -ERESTARTSYS does.
// Runs the signals that interrupted a wait; nonzero keeps the wait (and its
// place among the waiters) when no handler without SA_RESTART ran.
static int RestartRecordLockWait(void*) {
  DetachSignalInterrupt();
  const int ran = DeliverAfterInterrupt();
  AttachSignalInterrupt();
  return ran != kHandlersWithoutRestart;
}

int BlockingRecordLock(int fd, int command, void* lock) {
  ::gesher_futex_interrupt* cell = AttachSignalInterrupt();
  const int result = gesher_fcntl_lock_wait(fd, command, lock, cell != nullptr ? &cell->requested : nullptr,
                                            cell != nullptr ? RestartRecordLockWait : nullptr, nullptr);
  const int error = errno;
  if (cell == nullptr) return errno = error, result;
  // A request that arrived as the lock was taken (or before the first try,
  // which takes a free lock without looking at it) has no wait left to end:
  // clear it so the next interruptible wait does not fail spuriously. The
  // signal itself stays queued and runs just below.
  InterlockedExchange(&cell->requested, 0);
  DetachSignalInterrupt();
  DeliverAfterInterrupt();
  return errno = error, result;
}

namespace {

#define E(name, fn) t[name] = reinterpret_cast<void*>(&fn)

template <class Fn>
Fn Shim(const char* name) {
  return reinterpret_cast<Fn>(LookupBionicSymbol(name));
}

std::atomic<uint32_t>* Word(void* p, int i = 0) {
  return reinterpret_cast<std::atomic<uint32_t>*>(static_cast<uint32_t*>(p) + i);
}

int64_t NowRealtimeNs() {
  LinuxTimespec ts = RealtimeNow();
  return ts.tv_sec * 1000000000 + ts.tv_nsec;
}
int64_t NowMonotonicNs() { return gesher::MonotonicNanos(); }
// Milliseconds until an absolute time on `clock` (0 realtime, else monotonic);
// -1 if it has passed, capped at a finite Windows wait interval otherwise.
int64_t MsUntil(const LinuxTimespec* abs, int clock) {
  int64_t now = clock == 0 ? NowRealtimeNs() : NowMonotonicNs();
  // time_t permits dates beyond int64 nanoseconds. Compute before clamping,
  // so a valid distant deadline cannot wrap into an immediate timeout.
  __int128 left = static_cast<__int128>(abs->tv_sec) * 1000000000 + abs->tv_nsec - now;
  if (left <= 0) return -1;
  __int128 ms = (left + 999999) / 1000000;
  return static_cast<int64_t>(ms > 0x7ffffffe ? 0x7ffffffe : ms);
}

// --- POSIX semaphores on bionic's sem_t ------------------------------------

// The low bits of word 0 carry the count. Private semaphores keep their
// original layout. A shared waiter sets kSemWaiting while the count is zero
// so an uncontended shared post needs no futex operation.
constexpr uint32_t kSemShared = 1u << 31;
constexpr uint32_t kSemWaiting = 1u << 30;
constexpr uint32_t kSemCountMask = kSemWaiting - 1;
static_assert(kSemValueMax <= kSemCountMask);

int BIONIC_SYSV SemInit(void* s, int pshared, unsigned v) {
  if (v > kSemValueMax) return errno = kEINVAL, -1;
  Word(s)->store(v | (pshared != 0 ? kSemShared : 0));
  return 0;
}
int BIONIC_SYSV SemDestroy(void*) { return 0; }
int BIONIC_SYSV SemPost(void* s) {
  uint32_t state = Word(s)->load();
  uint32_t count;
  do {
    count = state & kSemCountMask;
    if (count == kSemValueMax) return errno = EOVERFLOW, -1;
  } while (!Word(s)->compare_exchange_weak(state, (count + 1) | (state & kSemShared)));
  if ((state & kSemShared) == 0) {
    WakeByAddressSingle(Word(s));
  } else if (state & kSemWaiting) {
    // Posting clears the contention bit. Wake every contender so that
    // those that find the count back at zero can mark contention again.
    const int saved_errno = errno;
    ::syscall(SYS_futex, reinterpret_cast<volatile int*>(s), FUTEX_WAKE, INT_MAX,
              nullptr, nullptr, 0);
    errno = saved_errno;
  }
  return 0;
}
bool SemTake(void* s, uint32_t& state) {
  state = Word(s)->load();
  while (state & kSemCountMask) {
    if (Word(s)->compare_exchange_weak(state, state - 1)) return true;
  }
  return false;
}
int BIONIC_SYSV SemTrywait(void* s) {
  uint32_t state;
  if (SemTake(s, state)) return 0;
  errno = kEAGAIN;
  return -1;
}

int WaitSharedSemaphore(void* s, const LinuxTimespec* abs, int clock) {
  timespec deadline{};
  if (abs != nullptr) {
    if (abs->tv_sec < 0) return kETIMEDOUT;
    deadline.tv_sec = abs->tv_sec;
    deadline.tv_nsec = static_cast<long>(abs->tv_nsec);
  }
  const int operation = FUTEX_WAIT_BITSET | (clock == 0 ? FUTEX_CLOCK_REALTIME : 0);
  auto* interrupt = AttachSignalInterrupt();
  const int saved_errno = errno;
  const long result = ::syscall(SYS_futex, reinterpret_cast<volatile int*>(s), operation,
                                static_cast<int>(kSemShared | kSemWaiting),
                                abs == nullptr ? nullptr : &deadline, nullptr,
                                static_cast<int>(FUTEX_BITSET_MATCH_ANY));
  const int error = result < 0 ? errno : 0;
  errno = saved_errno;
  if (interrupt != nullptr) {
    DetachSignalInterrupt();
    const int handlers = DeliverAfterInterrupt();
    if (error == kEINTR) {
      if (handlers == kNoHandler) return 0;
      if (abs == nullptr) {
        const auto target_sdk = Shim<int (BIONIC_SYSV*)()>("android_get_application_target_sdk_version");
        if (handlers == kHandlersRestart || (target_sdk != nullptr && target_sdk() < 24)) return 0;
      }
    }
  }
  return error == kEAGAIN ? 0 : error;
}

// Waits until the count is positive or `abs` passes on `clock` (no `abs`: forever).
int SemWaitUntil(void* s, const LinuxTimespec* abs, int clock) {
  for (;;) {
    uint32_t state;
    if (SemTake(s, state)) return 0;
    if (abs != nullptr && (abs->tv_nsec < 0 || abs->tv_nsec >= 1000000000))
      return errno = kEINVAL, -1;
    if (state & kSemShared) {
      const uint32_t waiting = kSemShared | kSemWaiting;
      if (state != waiting && !Word(s)->compare_exchange_strong(state, waiting)) continue;
      if (const int error = WaitSharedSemaphore(s, abs, clock)) return errno = error, -1;
    } else {
      DeliverPendingSignals();
      DWORD ms = INFINITE;
      if (abs != nullptr) {
        int64_t left = MsUntil(abs, clock);
        if (left < 0) return errno = kETIMEDOUT, -1;
        ms = static_cast<DWORD>(left);
      }
      uint32_t zero = 0;
      WaitOnAddress(Word(s), &zero, 4, ms);
    }
  }
}
int BIONIC_SYSV SemWait(void* s) { return SemWaitUntil(s, nullptr, 0); }
int BIONIC_SYSV SemTimedwait(void* s, const LinuxTimespec* abs) { return SemWaitUntil(s, abs, 0); }
int BIONIC_SYSV SemTimedwaitMonotonic(void* s, const LinuxTimespec* abs) { return SemWaitUntil(s, abs, 1); }
int BIONIC_SYSV SemClockwait(void* s, int clock, const LinuxTimespec* abs) {
  // Android's clock-selection failure returns the error number directly,
  // unlike a valid-clock semaphore wait's -1/errno convention.
  if (clock != 0 && clock != 1) return kEINVAL;
  return SemWaitUntil(s, abs, clock);
}
int BIONIC_SYSV SemGetvalue(void* s, int* v) {
  *v = static_cast<int>(Word(s)->load() & kSemCountMask);
  return 0;
}
// Named semaphores: bionic has none either.
void* BIONIC_SYSV SemOpen(const char*, int) {
  errno = kENOSYS;
  return nullptr;  // SEM_FAILED
}
int BIONIC_SYSV SemNamed(void*) {
  errno = kENOSYS;
  return -1;
}

// --- scheduling ---------------------------------------------------------------------

int BIONIC_SYSV SchedPriorityMin(int policy) { return policy == 1 || policy == 2 ? 1 : 0; }  // FIFO/RR
int BIONIC_SYSV SchedPriorityMax(int policy) { return policy == 1 || policy == 2 ? 99 : 0; }
int BIONIC_SYSV SchedGetparam(int, int* param) {
  if (param) *param = 0;
  return 0;
}
int BIONIC_SYSV SchedSetparam(int, const int*) { return 0; }
int BIONIC_SYSV SchedGetscheduler(int) { return 0; }  // SCHED_OTHER
int BIONIC_SYSV SchedSetscheduler(int, int policy, const int*) {
  if (policy != 0 && policy != 3 && policy != 5) return errno = kEPERM, -1;  // OTHER, BATCH, IDLE
  return 0;
}
int BIONIC_SYSV SchedRrGetInterval(int, LinuxTimespec* ts) {
  if (ts) *ts = {0, 100000000};
  return 0;
}
int ProcessorCount() {
  DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
  return n == 0 ? 1 : static_cast<int>(n);
}
int BIONIC_SYSV SchedGetaffinity(int, size_t size, uint8_t* set) {
  // Linux requires a whole-word mask large enough for every reported CPU.
  // Reject short masks before touching them, including the size-zero case.
  constexpr size_t word = sizeof(uint64_t);
  if (size == 0 || size % word != 0) return errno = kEINVAL, -1;
  int n = ProcessorCount();
  size_t required = ((static_cast<size_t>(n) + 63) / 64) * word;
  if (size < required) return errno = kEINVAL, -1;
  if (set == nullptr) return errno = kEFAULT, -1;
  std::memset(set, 0, size);
  for (int i = 0; i < n && static_cast<size_t>(i / 8) < size; ++i) set[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
  return 0;
}
int BIONIC_SYSV SchedSetaffinity(int, size_t, const uint8_t*) { return 0; }
int BIONIC_SYSV SchedCpucount(size_t size, const uint8_t* set) {
  int c = 0;
  for (size_t i = 0; i < size; ++i) c += __builtin_popcount(set[i]);
  return c;
}
void* BIONIC_SYSV SchedCpualloc(size_t count) { return std::calloc((count + 63) / 64, 8); }
void BIONIC_SYSV SchedCpufree(void* p) { std::free(p); }

// --- pthread additions ----------------------------------------------------------------

int BIONIC_SYSV PthreadGetschedparam(uint64_t, int* policy, int* param) {
  if (policy) *policy = 0;
  if (param) *param = 0;
  return 0;
}
int BIONIC_SYSV PthreadSetschedparam(uint64_t, int, const int*) { return 0; }
int BIONIC_SYSV PthreadSetschedprio(uint64_t, int) { return 0; }
int BIONIC_SYSV PthreadAttrGetschedpolicy(const bionic_pthread_attr_t* a, int* p) {
  *p = a->sched_policy;
  return 0;
}
int BIONIC_SYSV PthreadAttrGetscope(const bionic_pthread_attr_t*, int* scope) {
  *scope = 0;  // PTHREAD_SCOPE_SYSTEM
  return 0;
}
int BIONIC_SYSV PthreadAttrGetinheritsched(const bionic_pthread_attr_t* attr, int* v) {
  // Android's constants differ from glibc: EXPLICIT=0, INHERIT=1. Before
  // Android P there was no setter; preserve its policy-dependent default.
  if ((attr->flags & 4) != 0) *v = 1;
  else if ((attr->flags & 8) != 0) *v = 0;
  else *v = attr->sched_policy == 0 ? 1 : 0;
  return 0;
}
int BIONIC_SYSV PthreadAttrSetinheritsched(bionic_pthread_attr_t* attr, int value) {
  if (value == 0) attr->flags = (attr->flags & ~uint32_t{4}) | 8;
  else if (value == 1) attr->flags = (attr->flags & ~uint32_t{8}) | 4;
  else return kEINVAL;
  return 0;
}
int BIONIC_SYSV PthreadAttrSetstack(bionic_pthread_attr_t* a, void* base, size_t size) {
  // Match the pinned bionic contract and the guest's 4096-byte page size.
  // This validates the attribute; CreateThread still owns the actual stack.
  if (size < 16384 || (size & 4095) != 0 ||
      (reinterpret_cast<uintptr_t>(base) & 4095) != 0) return kEINVAL;
  a->stack_base = base;
  a->stack_size = size;
  return 0;
}
int BIONIC_SYSV PthreadGetnameNp(uint64_t thread, char* buf, size_t size) {
  return PthreadGetName(thread, buf, size);
}
int BIONIC_SYSV PthreadGetcpuclockid(uint64_t thread, int* clock) {
  return PthreadCpuClock(thread, clock);
}
int BIONIC_SYSV PthreadRwlockattrSetkind(void*, int) { return 0; }
int BIONIC_SYSV PthreadRwlockattrGetkind(const int64_t*, int* v) {
  *v = 0;
  return 0;
}

// Spinlocks (8 bytes): word 0 is 1 while held.
int BIONIC_SYSV SpinInit(void* l, int) {
  Word(l)->store(0);
  return 0;
}
int BIONIC_SYSV SpinDestroy(void*) { return 0; }
int BIONIC_SYSV SpinTrylock(void* l) {
  uint32_t zero = 0;
  return Word(l)->compare_exchange_strong(zero, 1, std::memory_order_acquire) ? 0 : kEBUSY;
}
int BIONIC_SYSV SpinLock(void* l) {
  for (int spins = 0; SpinTrylock(l) != 0; ++spins) {
#if defined(__x86_64__)
    __asm__ __volatile__("pause" ::: "memory");
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
    if (spins > 100) SwitchToThread();
  }
  return 0;
}
int BIONIC_SYSV SpinUnlock(void* l) {
  Word(l)->store(0, std::memory_order_release);
  return 0;
}

// --- resource usage and time --------------------------------------------------------

int64_t FileTime100ns(FILETIME f) {
  return (static_cast<int64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
}
struct LinuxTimeval {
  int64_t tv_sec, tv_usec;
};
struct LinuxRusage {
  LinuxTimeval ru_utime, ru_stime;
  int64_t ru_maxrss, ru_ixrss, ru_idrss, ru_isrss, ru_minflt, ru_majflt, ru_nswap, ru_inblock,
      ru_oublock, ru_msgsnd, ru_msgrcv, ru_nsignals, ru_nvcsw, ru_nivcsw;
};
static_assert(sizeof(LinuxRusage) == 144, "struct rusage");
LinuxTimeval Tv(int64_t t100) { return {t100 / 10000000, (t100 % 10000000) / 10}; }
int BIONIC_SYSV Getrusage(int who, LinuxRusage* ru) {
  if (ru == nullptr) return errno = kEFAULT, -1;
  std::memset(ru, 0, sizeof(*ru));
  FILETIME c, e, k, u;
  if (who == 1) {  // RUSAGE_THREAD
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return errno = kEINVAL, -1;
  } else if (who == 0) {  // RUSAGE_SELF
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return errno = kEINVAL, -1;
  } else if (who == -1) {  // RUSAGE_CHILDREN: the children this process reaped
    const gesher::ChildUsage children = gesher::ReapedChildUsage();
    ru->ru_utime = Tv(static_cast<int64_t>(children.user_100ns));
    ru->ru_stime = Tv(static_cast<int64_t>(children.kernel_100ns));
    ru->ru_maxrss = static_cast<int64_t>(children.maxrss_kib);
    ru->ru_minflt = static_cast<int64_t>(children.minflt);
    return 0;
  } else {
    return errno = kEINVAL, -1;
  }
  ru->ru_utime = Tv(FileTime100ns(u));
  ru->ru_stime = Tv(FileTime100ns(k));
  PROCESS_MEMORY_COUNTERS pmc;
  if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
    ru->ru_maxrss = static_cast<int64_t>(pmc.PeakWorkingSetSize / 1024);
    ru->ru_minflt = pmc.PageFaultCount;
  }
  return 0;
}
struct LinuxTms {
  int64_t tms_utime, tms_stime, tms_cutime, tms_cstime;
};
int64_t BIONIC_SYSV Times(LinuxTms* t) {
  if (t != nullptr) {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    t->tms_utime = FileTime100ns(u) / 100000;  // clock ticks of 10 ms (_SC_CLK_TCK 100)
    t->tms_stime = FileTime100ns(k) / 100000;
    const gesher::ChildUsage children = gesher::ReapedChildUsage();
    t->tms_cutime = static_cast<int64_t>(children.user_100ns / 100000);
    t->tms_cstime = static_cast<int64_t>(children.kernel_100ns / 100000);
  }
  return static_cast<int64_t>(GetTickCount64() / 10);
}

using UtimensatFn = int(BIONIC_SYSV*)(int, const char*, const LinuxTimespec*, int);
using FutimensFn = int(BIONIC_SYSV*)(int, const LinuxTimespec*);
constexpr int kAtFdcwd = -100;
constexpr int kAtSymlinkNofollow = 0x100;
int SetTimes(int dirfd, const char* path, const LinuxTimespec* ts, int flags) {
  static auto fn = Shim<UtimensatFn>("utimensat");
  if (fn == nullptr) return errno = kENOSYS, -1;
  return fn(dirfd, path, ts, flags);
}
int BIONIC_SYSV Utime(const char* path, const int64_t* times) {  // struct utimbuf {actime, modtime}
  if (times == nullptr) return SetTimes(kAtFdcwd, path, nullptr, 0);
  LinuxTimespec ts[2] = {{times[0], 0}, {times[1], 0}};
  return SetTimes(kAtFdcwd, path, ts, 0);
}
int TimesFromTimeval(const LinuxTimeval* tv, LinuxTimespec ts[2]) {
  for (int i = 0; i < 2; ++i) {
    if (tv[i].tv_usec < 0 || tv[i].tv_usec >= 1000000) return -1;
    ts[i] = {tv[i].tv_sec, tv[i].tv_usec * 1000};
  }
  return 0;
}
int BIONIC_SYSV Utimes(const char* path, const LinuxTimeval* tv) {
  if (tv == nullptr) return SetTimes(kAtFdcwd, path, nullptr, 0);
  LinuxTimespec ts[2];
  if (TimesFromTimeval(tv, ts) != 0) return errno = kEINVAL, -1;
  return SetTimes(kAtFdcwd, path, ts, 0);
}
int BIONIC_SYSV Lutimes(const char* path, const LinuxTimeval* tv) {
  if (tv == nullptr) return SetTimes(kAtFdcwd, path, nullptr, kAtSymlinkNofollow);
  LinuxTimespec ts[2];
  if (TimesFromTimeval(tv, ts) != 0) return errno = kEINVAL, -1;
  return SetTimes(kAtFdcwd, path, ts, kAtSymlinkNofollow);
}
int BIONIC_SYSV Futimesat(int dirfd, const char* path, const LinuxTimeval* tv) {
  if (tv == nullptr) return SetTimes(dirfd, path, nullptr, 0);
  LinuxTimespec ts[2];
  if (TimesFromTimeval(tv, ts) != 0) return errno = kEINVAL, -1;
  return SetTimes(dirfd, path, ts, 0);
}
int BIONIC_SYSV Futimes(int fd, const LinuxTimeval* tv) {
  static auto fn = Shim<FutimensFn>("futimens");
  if (fn == nullptr) return errno = kENOSYS, -1;
  if (tv == nullptr) return fn(fd, nullptr);
  LinuxTimespec ts[2];
  if (TimesFromTimeval(tv, ts) != 0) return errno = kEINVAL, -1;
  return fn(fd, ts);
}

// clock_nanosleep returns the error number (not -1/errno).
int BIONIC_SYSV ClockNanosleep(int clock, int flags, const LinuxTimespec* req, LinuxTimespec* rem) {
  struct RestoreErrno {
    int saved;
    ~RestoreErrno() { errno = saved; }
  } restore_errno{errno};
  switch (clock) {
    case 0: case 1: case 7:  // REALTIME, MONOTONIC, BOOTTIME
      break;
    case 2:  // PROCESS_CPUTIME: elapsed-time sleeps cannot implement CPU time.
    case 4: case 5: case 6:  // RAW/COARSE clocks cannot be used for Linux sleeps.
    case 8: case 9: case 11:  // Alarm clocks and TAI have no Windows backend here.
      return kEOPNOTSUPP;
    default:  // Includes CLOCK_THREAD_CPUTIME_ID, as in bionic's wrapper.
      return kEINVAL;
  }
  if (req == nullptr) return kEFAULT;
  if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000) return kEINVAL;

  const bool absolute = (flags & 1) != 0;  // TIMER_ABSTIME; other Linux flag bits are ignored.
  const bool realtime_absolute = absolute && clock == 0;
  auto now = [realtime_absolute, clock]() -> __int128 {
    if (realtime_absolute) {
      LinuxTimespec value = RealtimeNow();
      return static_cast<__int128>(value.tv_sec) * 1000000000 + value.tv_nsec;
    }
    // Relative REALTIME uses an awake-time budget; BOOTTIME includes suspend.
    return clock == 7 ? gesher::BoottimeNanos() : NowMonotonicNs();
  };
  const __int128 requested = static_cast<__int128>(req->tv_sec) * 1000000000 + req->tv_nsec;
  __int128 deadline = absolute ? requested : now() + requested;
  // Linux hrtimers saturate both converted timespecs and relative-deadline
  // addition at signed nanosecond KTIME_MAX, even for a wider time_t input.
  if (deadline > INT64_MAX) deadline = INT64_MAX;
  for (;;) {
    __int128 left = deadline - now();
    if (left <= 0) {
      // Preserve signal delivery even when no host wait is necessary. The
      // errno restorer also covers a handler run at this completion boundary.
      DeliverPendingSignals();
      return 0;
    }
    __int128 milliseconds = (left + 999999) / 1000000;
    if (milliseconds > 0x7ffffffe) milliseconds = 0x7ffffffe;
    // Wall-clock adjustment still needs a finite recheck. BOOTTIME has an
    // independent resume notification and does not add an awake-time slice.
    if (realtime_absolute && milliseconds > 1000) milliseconds = 1000;
    struct Observation { int clock; int64_t at; } observed{clock, 0};
    auto observe = [](void* value) {
      auto& sample = *static_cast<Observation*>(value);
      sample.at = sample.clock == 7 ? gesher::BoottimeNanos() : NowMonotonicNs();
    };
    int error = 0;
    if (clock == 7) {
      error = InterruptibleBoottimeSleepObserved(static_cast<int64_t>(deadline), observe, &observed);
    } else {
      bool interrupted = InterruptibleSleepObserved(static_cast<uint32_t>(milliseconds), observe,
                                                    &observed, &error);
      if (error == 0 && interrupted) error = kEINTR;
    }
    if (error != 0) {
      if (error == kEINTR && !absolute && rem != nullptr) {
        // Relative waits report the interval left when the signal interrupted
        // them, before its handler runs. Absolute waits never write rem.
        left = deadline - observed.at;
        if (left < 0) left = 0;
        *rem = {static_cast<int64_t>(left / 1000000000),
                static_cast<int64_t>(left % 1000000000)};
      }
      return error;
    }
    // A wait slice (or an early Windows wake) never completes the full request
    // until the selected clock reaches its deadline.
  }
}
int BIONIC_SYSV ClockGetcpuclockid(int pid, int* clock) {
  if (pid != 0 && pid != static_cast<int>(GetCurrentProcessId())) return kESRCH;
  *clock = 2;  // CLOCK_PROCESS_CPUTIME_ID
  return 0;
}
int BIONIC_SYSV ClockSettime(int, const LinuxTimespec*) { return errno = kEPERM, -1; }
int BIONIC_SYSV Settimeofday(const void*, const void*) { return errno = kEPERM, -1; }

int BIONIC_SYSV Sysinfo(void* out) {
  if (out == nullptr) return errno = kEFAULT, -1;
  // Fill only Linux's 112 bytes.
  struct {
    int64_t uptime;
    uint64_t loads[3];
    uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint32_t pad2;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
    uint32_t pad3;
  } s{};
  static_assert(sizeof(s) == 112, "struct sysinfo");
  s.uptime = static_cast<int64_t>(GetTickCount64() / 1000);
  MEMORYSTATUSEX m;
  m.dwLength = sizeof(m);
  if (GlobalMemoryStatusEx(&m)) {
    s.totalram = m.ullTotalPhys;
    s.freeram = m.ullAvailPhys;
    s.totalswap = m.ullTotalPageFile > m.ullTotalPhys ? m.ullTotalPageFile - m.ullTotalPhys : 0;
    s.freeswap = m.ullAvailPageFile > m.ullAvailPhys ? m.ullAvailPageFile - m.ullAvailPhys : 0;
  }
  s.procs = 1;
  s.mem_unit = 1;
  std::memcpy(out, &s, sizeof(s));
  return 0;
}

// --- Linux system calls as functions ------------------------------------------------

int BIONIC_SYSV Prctl(int option, uint64_t a2, uint64_t, uint64_t, uint64_t) {
  switch (option) {
    case 15: {  // PR_SET_NAME
      const char* name = reinterpret_cast<const char*>(a2);
      if (name == nullptr) return errno = kEFAULT, -1;
      size_t length = strnlen(name, 15);
      while (length && (static_cast<unsigned char>(name[length]) & 0xc0) == 0x80) --length;
      char truncated[16];
      std::memcpy(truncated, name, length);
      truncated[length] = 0;
      int error = PthreadSetName(PthreadSelfId(), truncated);
      return error == 0 ? 0 : (errno = error, -1);
    }
    case 16: {  // PR_GET_NAME
      if (a2 == 0) return errno = kEFAULT, -1;
      int error = PthreadGetName(PthreadSelfId(), reinterpret_cast<char*>(a2), 16);
      return error == 0 ? 0 : (errno = error, -1);
    }
    case 3:   // PR_GET_DUMPABLE
      return gesher::ptrace::GetDumpable();
    case 4:             // PR_SET_DUMPABLE
    case 0x59616d61: {  // PR_SET_PTRACER (Yama; ADR 0093)
      const int error =
          option == 4 ? gesher::ptrace::SetDumpable(a2) : gesher::ptrace::SetPtracer(a2);
      return error == 0 ? 0 : (errno = -error, -1);
    }
    case 1:   // PR_SET_PDEATHSIG
    case 29:  // PR_SET_TIMERSLACK
    case 38:  // PR_SET_NO_NEW_PRIVS
    case 0x53564d41:  // PR_SET_VMA (anonymous mapping names)
      return 0;
    case 2:   // PR_GET_PDEATHSIG
      if (a2 != 0) *reinterpret_cast<int*>(a2) = 0;
      return 0;
    case 39:  // PR_GET_NO_NEW_PRIVS
    case 23:  // PR_CAPBSET_READ
      return 0;
    default:
      return errno = kEINVAL, -1;
  }
}
int64_t BIONIC_SYSV Getrandom(void* buf, size_t n, unsigned) {
  if (n > 0x7fffffff) n = 0x7fffffff;
  if (BCryptGenRandom(nullptr, static_cast<PUCHAR>(buf), static_cast<ULONG>(n),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return errno = kEINVAL, -1;
  }
  return static_cast<int64_t>(n);
}
int BIONIC_SYSV Getentropy(void* buf, size_t n) {
  if (n > 256) return errno = 5, -1;  // EIO, as bionic
  return Getrandom(buf, n, 0) < 0 ? -1 : 0;
}
int BIONIC_SYSV MemfdCreate(const char* name, unsigned flags) { return memfd_create(name, flags); }
int BIONIC_SYSV Madvise(void* addr, size_t len, int advice) { return madvise(addr, len, advice); }

// fnmatch over gesher-base's (src/fnmatch.cc). bionic's FNM_NOESCAPE and
// FNM_PATHNAME are 0x01 and 0x02, the reverse of the glibc values gesher-base
// uses; FNM_PERIOD, FNM_LEADING_DIR, FNM_CASEFOLD and FNM_NOMATCH agree.
int BIONIC_SYSV Fnmatch(const char* pattern, const char* string, int flags) {
  constexpr int kBionicNoescape = 0x01, kBionicPathname = 0x02;
  int host = flags & ~(kBionicNoescape | kBionicPathname);
  if ((flags & kBionicNoescape) != 0) host |= FNM_NOESCAPE;
  if ((flags & kBionicPathname) != 0) host |= FNM_PATHNAME;
  return fnmatch(pattern, string, host);
}
int BIONIC_SYSV Msync(void* addr, size_t len, int flags) {
  return gesher::elf::SyncLoadedMemory(addr, len, flags);
}
int BIONIC_SYSV Mlock(const void* addr, size_t len) { return mlock(addr, len); }
int BIONIC_SYSV Munlock(const void* addr, size_t len) { return munlock(addr, len); }
int UnsupportedLockMode() {
  struct rlimit limit;
  getrlimit(RLIMIT_MEMLOCK, &limit);
  return errno = (limit.rlim_cur == 0 ? kEPERM : kEOPNOTSUPP), -1;
}
int BIONIC_SYSV Mlock2(const void* addr, size_t len, int flags) {
  constexpr int kMlockOnFault = 1;
  if (flags == 0) return mlock(addr, len);
  if (flags != kMlockOnFault) return errno = kEINVAL, -1;
  return UnsupportedLockMode();
}
int BIONIC_SYSV Mlockall(int flags) {
  constexpr int kMclOnFault = 4;
  constexpr int kScope = MCL_CURRENT | MCL_FUTURE;
  if ((flags & kScope) == 0 || (flags & ~(kScope | kMclOnFault)) != 0) {
    return errno = kEINVAL, -1;
  }
  return UnsupportedLockMode();
}
int BIONIC_SYSV Munlockall() { return munlockall(); }
int BIONIC_SYSV Zero2(const void*, size_t) { return 0; }
int BIONIC_SYSV Zero1(int) { return 0; }
// The mapping layer owns logical holes and PROT_NONE reservations as well as
// the native working-set query; keep both libc and raw syscall results there.
int BIONIC_SYSV Mincore(void* addr, size_t len, unsigned char* vec) {
  return mincore(addr, len, vec);
}
int BIONIC_SYSV PosixMadvise(void*, size_t, int) { return 0; }
int BIONIC_SYSV Dup3(int oldfd, int newfd, int flags) {
  return dup3(oldfd, newfd, flags);
}
int BIONIC_SYSV Flock(int fd, int op) { return flock(fd, op); }
// lockf shares fcntl's process-owned record locks; F_LOCK is F_SETLKW's wait.
int BIONIC_SYSV Lockf(int fd, int cmd, int64_t length) {
  static_assert(sizeof(off_t) == sizeof(length));
  struct flock lock{};
  lock.l_whence = SEEK_CUR;
  lock.l_len = static_cast<off_t>(length);
  switch (cmd) {
    case 0:  // F_ULOCK
      lock.l_type = F_UNLCK;
      return fcntl(fd, F_SETLK, &lock);
    case 1:  // F_LOCK: waits for the range, as bionic's fcntl(F_SETLKW).
      lock.l_type = F_WRLCK;
      return BlockingRecordLock(fd, F_SETLKW, &lock);
    case 2:  // F_TLOCK
      lock.l_type = F_WRLCK;
      return fcntl(fd, F_SETLK, &lock);
    case 3:  // F_TEST uses a read-lock query, matching bionic's lockf64.
      lock.l_type = F_RDLCK;
      if (fcntl(fd, F_GETLK, &lock) < 0) return -1;
      if (lock.l_type == F_UNLCK || lock.l_pid == getpid()) return 0;
      return errno = EACCES, -1;
    default:
      return errno = kEINVAL, -1;
  }
}
int BIONIC_SYSV PosixFadvise(int fd, int64_t off, int64_t len, int advice) {
  return posix_fadvise(fd, static_cast<off_t>(off), static_cast<off_t>(len), advice);
}
int BIONIC_SYSV PosixFallocate(int fd, int64_t off, int64_t len) {
  return posix_fallocate(fd, static_cast<off_t>(off), static_cast<off_t>(len));
}
int BIONIC_SYSV Fallocate(int fd, int mode, int64_t off, int64_t len) {
  if (mode != 0) return errno = kEOPNOTSUPP, -1;
  int r = PosixFallocate(fd, off, len);
  if (r != 0) return errno = r, -1;
  return 0;
}
void BIONIC_SYSV Sync() {}
int BIONIC_SYSV Getpid() { return static_cast<int>(GetCurrentProcessId()); }
int BIONIC_SYSV Getpgid(int pid) { return pid == 0 ? Getpid() : pid; }
int BIONIC_SYSV Setsid() { return Getpid(); }
int BIONIC_SYSV Getgroups(int size, uint32_t* list) {
  if (size < 0) return errno = kEINVAL, -1;
  if (size == 0) return 1;
  if (list == nullptr) return errno = kEFAULT, -1;
  list[0] = static_cast<uint32_t>(getgid());
  return 1;
}
int BIONIC_SYSV Setgroups(size_t, const uint32_t*) { return errno = kEPERM, -1; }
int BIONIC_SYSV Getresuid(uint32_t* r, uint32_t* e, uint32_t* s) {
  *r = *e = *s = static_cast<uint32_t>(getuid());
  return 0;
}
int BIONIC_SYSV Getresgid(uint32_t* r, uint32_t* e, uint32_t* s) {
  *r = *e = *s = static_cast<uint32_t>(getgid());
  return 0;
}
char* BIONIC_SYSV Ttyname(int fd) {
  static char name[] = "/dev/tty";
  if (!isatty(fd)) return errno = 25, nullptr;  // ENOTTY
  return name;
}
int BIONIC_SYSV TtynameR(int fd, char* buf, size_t size) {
  if (!isatty(fd)) return 25;
  if (size < 9) return kERANGE;
  std::strcpy(buf, "/dev/tty");
  return 0;
}
int BIONIC_SYSV Tcgetattr(int fd, void* t) {
  if (!isatty(fd)) return errno = 25, -1;
  std::memset(t, 0, 60);  // struct termios: a raw terminal
  return 0;
}
int BIONIC_SYSV Tcsetattr(int fd, int, const void*) {
  if (!isatty(fd)) return errno = 25, -1;
  return 0;
}
// inotify: gesher-base's (Linux's event layout, an fd poll/epoll wait on).
int BIONIC_SYSV InotifyInit() { return inotify_init(); }
int BIONIC_SYSV InotifyInit1(int flags) { return inotify_init1(flags); }
int BIONIC_SYSV InotifyAddWatch(int fd, const char* path, uint32_t mask) {
  return inotify_add_watch(fd, path, mask);
}
int BIONIC_SYSV InotifyRmWatch(int fd, int wd) { return inotify_rm_watch(fd, wd); }
int BIONIC_SYSV Getdomainname(char* buf, size_t size) {
  if (size == 0) return errno = kEINVAL, -1;
  std::snprintf(buf, size, "(none)");
  return 0;
}
int BIONIC_SYSV Sethostname(const char*, size_t) { return errno = kEPERM, -1; }

// --- statfs, extended attributes, the mount table ----------------------------
// An import the shim lacks is bound to a stub that aborts when called
// (compat/elf/elf_loader.cc), so these must exist even where they only fail.

// bionic's LP64 struct statfs; x86_64 and arm64 lay it out alike (every field
// 64-bit but the two-int fsid). statfs64 is the same structure.
struct BionicStatfs {
  uint64_t f_type;
  uint64_t f_bsize;
  uint64_t f_blocks;
  uint64_t f_bfree;
  uint64_t f_bavail;
  uint64_t f_files;
  uint64_t f_ffree;
  int32_t f_fsid[2];
  uint64_t f_namelen;
  uint64_t f_frsize;
  uint64_t f_flags;
  uint64_t f_spare[4];
};
static_assert(sizeof(BionicStatfs) == 120, "bionic LP64 struct statfs");
static_assert(offsetof(BionicStatfs, f_fsid) == 56, "bionic LP64 struct statfs");
static_assert(offsetof(BionicStatfs, f_namelen) == 64, "bionic LP64 struct statfs");

constexpr uint64_t kExt4SuperMagic = 0xEF53;  // what an Android /data reports
constexpr uint64_t kStRdonly = 0x0001;
constexpr uint64_t kStValid = 0x0020;         // f_flags is filled in

void FillStatfs(const struct statvfs& v, BionicStatfs* out) {
  std::memset(out, 0, sizeof(*out));
  out->f_type = kExt4SuperMagic;
  out->f_bsize = v.f_bsize;
  out->f_frsize = v.f_frsize != 0 ? v.f_frsize : v.f_bsize;
  out->f_blocks = v.f_blocks;
  out->f_bfree = v.f_bfree;
  out->f_bavail = v.f_bavail;
  out->f_files = v.f_files;
  out->f_ffree = v.f_ffree;
  out->f_namelen = v.f_namemax != 0 ? v.f_namemax : 255;
  out->f_flags = kStValid | ((v.f_flag & ST_RDONLY) != 0 ? kStRdonly : 0);
}

// The volume's serial number (f_fsid), name limit and read-only flag, from
// the volume that holds `path` (a Windows path); best effort: the sizes are
// gesher-base's statvfs's either way.
void AddVolumeInfo(const wchar_t* path, BionicStatfs* out) {
  wchar_t root[MAX_PATH + 1];
  if (!GetVolumePathNameW(path, root, MAX_PATH + 1)) return;
  DWORD serial = 0, max_component = 0, flags = 0;
  if (!GetVolumeInformationW(root, nullptr, 0, &serial, &max_component, &flags, nullptr, 0)) {
    return;
  }
  out->f_fsid[0] = static_cast<int32_t>(serial);
  if (max_component != 0) out->f_namelen = max_component;
  if ((flags & FILE_READ_ONLY_VOLUME) != 0) out->f_flags |= kStRdonly;
}

// statfs over gesher-base's statvfs, which takes the .so's path as the rest
// of the shim's file calls do (an Android directory that is not on the disk,
// such as /data, answers for the volume it would be on).
// /proc and /sys are file systems of their own on Linux: statfs of their names
// (and fstatfs of an fd open on one) reports procfs or sysfs, not the volume.
constexpr uint64_t kProcSuperMagic = 0x9FA0;
constexpr uint64_t kSysfsMagic = 0x62656572;
constexpr uint64_t kStRelatime = 0x0400;
constexpr uint64_t kPipefsMagic = 0x50495045;
constexpr uint64_t kSockfsMagic = 0x534F434B;
void FillVirtualStatfs(const std::string& linux_path, BionicStatfs* out) {
  std::memset(out, 0, sizeof(*out));
  out->f_type = linux_path.rfind("/sys", 0) == 0 ? kSysfsMagic : kProcSuperMagic;
  out->f_bsize = 4096;
  out->f_frsize = 4096;
  out->f_namelen = 255;
  // Android's init mounts both with no flags: only the default relatime.
  out->f_flags = kStValid | kStRelatime;
}

int BIONIC_SYSV Fstatfs(int fd, BionicStatfs* out);

int BIONIC_SYSV Statfs(const char* path, BionicStatfs* out) {
  if (path == nullptr || out == nullptr) return errno = kEFAULT, -1;
  // statfs follows a link at the end of the path, /proc's too: the file
  // system of /proc/self/exe's file, of fd n's for /proc/self/fd/<n>; EPERM
  // for a map_files link, which Linux lets no ordinary process follow.
  std::string virtual_path, target;
  int link_fd = -1;
  const int proc = ::gesher::ProcfsFollow(path, &virtual_path, &link_fd, &target);
  if (proc < 0) return -1;
  if (proc > 0) {
    if (link_fd >= 0) return Fstatfs(link_fd, out);
    if (!target.empty()) return Statfs(target.c_str(), out);
    FillVirtualStatfs(virtual_path, out);
    return 0;
  }
  struct statvfs v;
  std::memset(&v, 0, sizeof(v));
  if (::statvfs(path, &v) != 0) return -1;
  FillStatfs(v, out);
  int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
  if (n > 0) {
    std::wstring w(static_cast<size_t>(n), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w.data(), n) > 0) {
      AddVolumeInfo(w.c_str(), out);
    }
  }
  return 0;
}

// fstatfs answers for the volume that holds the fd's file: its root, as
// statfs takes it (gesher-base's fstatvfs asks GetDiskFreeSpaceEx for the
// file's own path, which it only takes for a directory, and fails on a file).
int BIONIC_SYSV Fstatfs(int fd, BionicStatfs* out) {
  if (out == nullptr) return errno = kEFAULT, -1;
  std::string virtual_path;
  bool directory;
  if (::gesher::ProcfsDescriptor(fd, &virtual_path, &directory)) {
    // USB /dev/block directories also carry their virtual identity. They
    // retain Statfs(path)'s existing backing-volume policy, never procfs's
    // type merely because their readonly metadata file has a tag.
    if (virtual_path.rfind("/proc", 0) != 0 && virtual_path.rfind("/sys", 0) != 0) {
      return Statfs(virtual_path.c_str(), out);
    }
    FillVirtualStatfs(virtual_path, out);
    return 0;
  }
  auto h = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
  if (h == INVALID_HANDLE_VALUE || h == nullptr) return errno = kEBADF, -1;
  // A FIFO is on the file system that holds its file, as on Linux (its
  // descriptor's handle is a placeholder pipe): that file's volume.
  std::wstring fifo_file;
  bool fifo;
  if (!::gesher::FifoFilePath(fd, &fifo_file, &fifo)) return -1;
  // A pipe or a socket is on Linux's pipefs or sockfs.
  const bool pipe = !fifo && GetFileType(h) == FILE_TYPE_PIPE;
  if (pipe || gesher_is_socket(fd)) {
    std::memset(out, 0, sizeof(*out));
    out->f_type = pipe ? kPipefsMagic : kSockfsMagic;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_namelen = 255;
    out->f_flags = kStValid;
    return 0;
  }
  std::wstring w(32768, L'\0');
  DWORD len = fifo ? static_cast<DWORD>(fifo_file.size())
                   : GetFinalPathNameByHandleW(h, w.data(), 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (len == 0 || len >= 32768) return errno = kEBADF, -1;
  if (fifo) w = fifo_file;
  w.resize(len);
  wchar_t root[MAX_PATH + 1];
  if (!GetVolumePathNameW(w.c_str(), root, MAX_PATH + 1)) return errno = kEBADF, -1;
  std::wstring r(root);
  if (r.rfind(L"\\\\?\\", 0) == 0) r = r.substr(4);
  int n = WideCharToMultiByte(CP_UTF8, 0, r.c_str(), -1, nullptr, 0, nullptr, nullptr);
  std::string path(n > 0 ? static_cast<size_t>(n) : 0, '\0');
  if (n <= 0 || WideCharToMultiByte(CP_UTF8, 0, r.c_str(), -1, path.data(), n, nullptr,
                                    nullptr) <= 0) {
    return errno = kEBADF, -1;
  }
  struct statvfs v;
  std::memset(&v, 0, sizeof(v));
  if (::statvfs(path.c_str(), &v) != 0) return -1;
  FillStatfs(v, out);
  AddVolumeInfo(w.c_str(), out);
  return 0;
}

ssize_t BIONIC_SYSV Getxattr(const char* path, const char* name, void* value, size_t size) {
  return ::getxattr(path, name, value, size);
}
ssize_t BIONIC_SYSV Lgetxattr(const char* path, const char* name, void* value, size_t size) {
  return ::lgetxattr(path, name, value, size);
}
ssize_t BIONIC_SYSV RawFgetxattr(int fd, const char* name, void* value, size_t size) {
  return ::fgetxattr(fd, name, value, size);
}
int BIONIC_SYSV RawFsetxattr(int fd, const char* name, const void* value, size_t size, int flags) {
  return ::fsetxattr(fd, name, value, size, flags);
}
ssize_t BIONIC_SYSV RawFlistxattr(int fd, char* list, size_t size) {
  return ::flistxattr(fd, list, size);
}
ssize_t BIONIC_SYSV Fgetxattr(int fd, const char* name, void* value, size_t size) {
  return ::gesher::BionicFgetxattr(fd, name, value, size);
}
int BIONIC_SYSV Setxattr(const char* path, const char* name, const void* value, size_t size,
                       int flags) {
  return ::setxattr(path, name, value, size, flags);
}
int BIONIC_SYSV Lsetxattr(const char* path, const char* name, const void* value, size_t size,
                        int flags) {
  return ::lsetxattr(path, name, value, size, flags);
}
int BIONIC_SYSV Fsetxattr(int fd, const char* name, const void* value, size_t size, int flags) {
  return ::gesher::BionicFsetxattr(fd, name, value, size, flags);
}
ssize_t BIONIC_SYSV Listxattr(const char* path, char* list, size_t size) {
  return ::listxattr(path, list, size);
}
ssize_t BIONIC_SYSV Llistxattr(const char* path, char* list, size_t size) {
  return ::llistxattr(path, list, size);
}
ssize_t BIONIC_SYSV Flistxattr(int fd, char* list, size_t size) {
  return ::gesher::BionicFlistxattr(fd, list, size);
}
int BIONIC_SYSV Removexattr(const char* path, const char* name) {
  return ::removexattr(path, name);
}
int BIONIC_SYSV Lremovexattr(const char* path, const char* name) {
  return ::lremovexattr(path, name);
}
int BIONIC_SYSV Fremovexattr(int fd, const char* name) {
  return ::fremovexattr(fd, name);
}

// The mount table is gesher-base's: setmntent opens an empty stream (the mode
// is not passed on: bionic's "re" is not a CRT fopen mode), getmntent finds
// no entries. mount and umount fail as for an unprivileged Linux process.
FILE* BIONIC_SYSV Setmntent(const char* path, const char*) { return setmntent(path, "r"); }
struct mntent* BIONIC_SYSV Getmntent(FILE* stream) { return getmntent(stream); }
struct mntent* BIONIC_SYSV GetmntentR(FILE* stream, struct mntent* entry, char* buf, int size) {
  return getmntent_r(stream, entry, buf, size);
}
int BIONIC_SYSV Endmntent(FILE* stream) { return endmntent(stream); }
char* BIONIC_SYSV Hasmntopt(const struct mntent* entry, const char* opt) {
  return entry != nullptr && opt != nullptr ? hasmntopt(entry, opt) : nullptr;
}
int64_t BIONIC_SYSV MountUnpermitted() { return errno = kEPERM, -1; }

}  // namespace

// --- setjmp/longjmp (x86-64, System V) ---------------------------------------
// bionic's x86-64 jmp_buf is 11 longs; the layout is the shim's own, since
// only these functions read it: rbx, rbp, r12-r15, the stack pointer after
// the return, the return address, whether the signal mask was saved, the
// mask. setjmp saves the mask (bionic's does), _setjmp does not, sigsetjmp
// when asked; every longjmp restores it if it was saved. (The arm64
// translator has guest versions: guest_libc.cc.)
extern "C" void BIONIC_SYSV gesher_bionic_jmp_savemask(uint64_t* env) {
  static auto fn = Shim<int(BIONIC_SYSV*)(int, const uint64_t*, uint64_t*)>("sigprocmask");
#if defined(__x86_64__)
  env[9] = 0;
  if (fn != nullptr) fn(0 /* SIG_BLOCK */, nullptr, &env[9]);
#elif defined(__aarch64__)
  env[24] = 0;
  if (fn != nullptr) fn(0 /* SIG_BLOCK */, nullptr, &env[24]);
#endif
}
extern "C" void BIONIC_SYSV gesher_bionic_jmp_restoremask(uint64_t* env) {
  static auto fn = Shim<int(BIONIC_SYSV*)(int, const uint64_t*, uint64_t*)>("sigprocmask");
#if defined(__x86_64__)
  if (fn != nullptr) fn(2 /* SIG_SETMASK */, &env[9], nullptr);
#elif defined(__aarch64__)
  if (fn != nullptr) fn(2 /* SIG_SETMASK */, &env[24], nullptr);
#endif
}
#if defined(__x86_64__)
asm(".text\n"
    ".globl gesher_bionic_setjmp\n"
    ".p2align 4\n"
    "gesher_bionic_setjmp:\n"
    "  movl $1, %esi\n"
    "  jmp gesher_bionic_sigsetjmp\n"
    ".globl gesher_bionic__setjmp\n"
    ".p2align 4\n"
    "gesher_bionic__setjmp:\n"
    "  xorl %esi, %esi\n"
    ".globl gesher_bionic_sigsetjmp\n"
    "gesher_bionic_sigsetjmp:\n"
    "  movq %rbx, 0(%rdi)\n"
    "  movq %rbp, 8(%rdi)\n"
    "  movq %r12, 16(%rdi)\n"
    "  movq %r13, 24(%rdi)\n"
    "  movq %r14, 32(%rdi)\n"
    "  movq %r15, 40(%rdi)\n"
    "  leaq 8(%rsp), %rdx\n"
    "  movq %rdx, 48(%rdi)\n"
    "  movq (%rsp), %rdx\n"
    "  movq %rdx, 56(%rdi)\n"
    "  movslq %esi, %rsi\n"
    "  movq %rsi, 64(%rdi)\n"
    "  testq %rsi, %rsi\n"
    "  jz 1f\n"
    "  subq $8, %rsp\n"
    "  call gesher_bionic_jmp_savemask\n"
    "  addq $8, %rsp\n"
    "1:\n"
    "  xorl %eax, %eax\n"
    "  ret\n"
    ".globl gesher_bionic_longjmp\n"
    ".p2align 4\n"
    "gesher_bionic_longjmp:\n"
    "  cmpq $0, 64(%rdi)\n"
    "  je 1f\n"
    "  pushq %rdi\n"
    "  pushq %rsi\n"
    "  subq $8, %rsp\n"
    "  call gesher_bionic_jmp_restoremask\n"
    "  addq $8, %rsp\n"
    "  popq %rsi\n"
    "  popq %rdi\n"
    "1:\n"
    "  movq 0(%rdi), %rbx\n"
    "  movq 8(%rdi), %rbp\n"
    "  movq 16(%rdi), %r12\n"
    "  movq 24(%rdi), %r13\n"
    "  movq 32(%rdi), %r14\n"
    "  movq 40(%rdi), %r15\n"
    "  movq 48(%rdi), %rsp\n"
    "  movl %esi, %eax\n"
    "  testl %eax, %eax\n"
    "  jnz 2f\n"
    "  movl $1, %eax\n"
    "2:\n"
    "  jmp *56(%rdi)\n");
#elif defined(__aarch64__)
asm(".text\n"
    ".globl gesher_bionic_setjmp\n"
    ".p2align 2\n"
    "gesher_bionic_setjmp:\n"
    "  mov w1, #1\n"
    "  b gesher_bionic_sigsetjmp\n"
    ".globl gesher_bionic__setjmp\n"
    ".p2align 2\n"
    "gesher_bionic__setjmp:\n"
    "  mov w1, #0\n"
    ".globl gesher_bionic_sigsetjmp\n"
    "gesher_bionic_sigsetjmp:\n"
    "  stp x19, x20, [x0, #0]\n"
    "  stp x21, x22, [x0, #16]\n"
    "  stp x23, x24, [x0, #32]\n"
    "  stp x25, x26, [x0, #48]\n"
    "  stp x27, x28, [x0, #64]\n"
    "  stp x29, x30, [x0, #80]\n"
    "  mov x2, sp\n"
    "  str x2, [x0, #96]\n"
    "  stp d8, d9, [x0, #104]\n"
    "  stp d10, d11, [x0, #120]\n"
    "  stp d12, d13, [x0, #136]\n"
    "  stp d14, d15, [x0, #152]\n"
    "  str w1, [x0, #168]\n"
    "  cbz w1, 1f\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  mov x29, sp\n"
    "  str x0, [sp, #16]\n"
    "  bl gesher_bionic_jmp_savemask\n"
    "  ldr x0, [sp, #16]\n"
    "  ldp x29, x30, [sp], #32\n"
    "1:\n"
    "  mov w0, #0\n"
    "  ret\n"
    ".globl gesher_bionic_longjmp\n"
    ".p2align 2\n"
    "gesher_bionic_longjmp:\n"
    "  ldr w2, [x0, #168]\n"
    "  cbz w2, 1f\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  bl gesher_bionic_jmp_restoremask\n"
    "  ldp x0, x1, [sp, #16]\n"
    "  ldp x29, x30, [sp], #32\n"
    "1:\n"
    "  ldp x19, x20, [x0, #0]\n"
    "  ldp x21, x22, [x0, #16]\n"
    "  ldp x23, x24, [x0, #32]\n"
    "  ldp x25, x26, [x0, #48]\n"
    "  ldp x27, x28, [x0, #64]\n"
    "  ldp x29, x30, [x0, #80]\n"
    "  ldr x2, [x0, #96]\n"
    "  mov sp, x2\n"
    "  ldp d8, d9, [x0, #104]\n"
    "  ldp d10, d11, [x0, #120]\n"
    "  ldp d12, d13, [x0, #136]\n"
    "  ldp d14, d15, [x0, #152]\n"
    "  cmp w1, #0\n"
    "  mov w2, #1\n"
    "  csel w0, w1, w2, ne\n"
    "  br x30\n");
#endif
extern "C" int gesher_bionic_setjmp();
extern "C" int gesher_bionic__setjmp();
extern "C" int gesher_bionic_sigsetjmp();
extern "C" void gesher_bionic_longjmp();

void RegisterExtraSys(SymbolTable& t) {
  t["setjmp"] = reinterpret_cast<void*>(&gesher_bionic_setjmp);
  t["_setjmp"] = reinterpret_cast<void*>(&gesher_bionic__setjmp);
  t["sigsetjmp"] = reinterpret_cast<void*>(&gesher_bionic_sigsetjmp);
  t["longjmp"] = reinterpret_cast<void*>(&gesher_bionic_longjmp);
  t["_longjmp"] = reinterpret_cast<void*>(&gesher_bionic_longjmp);
  t["siglongjmp"] = reinterpret_cast<void*>(&gesher_bionic_longjmp);
  E("sem_init", SemInit);
  E("sem_destroy", SemDestroy);
  E("sem_post", SemPost);
  E("sem_wait", SemWait);
  E("sem_trywait", SemTrywait);
  E("sem_timedwait", SemTimedwait);
  E("sem_timedwait_monotonic_np", SemTimedwaitMonotonic);
  E("sem_clockwait", SemClockwait);
  E("sem_getvalue", SemGetvalue);
  E("sem_open", SemOpen);
  E("sem_close", SemNamed);
  E("sem_unlink", SemNamed);
  E("sched_get_priority_min", SchedPriorityMin);
  E("sched_get_priority_max", SchedPriorityMax);
  E("sched_getparam", SchedGetparam);
  E("sched_setparam", SchedSetparam);
  E("sched_getscheduler", SchedGetscheduler);
  E("sched_setscheduler", SchedSetscheduler);
  E("sched_rr_get_interval", SchedRrGetInterval);
  E("sched_getaffinity", SchedGetaffinity);
  E("sched_setaffinity", SchedSetaffinity);
  E("__sched_cpucount", SchedCpucount);
  E("__sched_cpualloc", SchedCpualloc);
  E("__sched_cpufree", SchedCpufree);
  E("pthread_getschedparam", PthreadGetschedparam);
  E("pthread_setschedparam", PthreadSetschedparam);
  E("pthread_setschedprio", PthreadSetschedprio);
  E("pthread_attr_getschedpolicy", PthreadAttrGetschedpolicy);
  E("pthread_attr_getscope", PthreadAttrGetscope);
  E("pthread_attr_getinheritsched", PthreadAttrGetinheritsched);
  E("pthread_attr_setinheritsched", PthreadAttrSetinheritsched);
  E("pthread_attr_setstack", PthreadAttrSetstack);
  E("pthread_getname_np", PthreadGetnameNp);
  E("pthread_getcpuclockid", PthreadGetcpuclockid);
  E("pthread_rwlockattr_getkind_np", PthreadRwlockattrGetkind);
  E("pthread_rwlockattr_setkind_np", PthreadRwlockattrSetkind);
  E("pthread_spin_init", SpinInit);
  E("pthread_spin_destroy", SpinDestroy);
  E("pthread_spin_lock", SpinLock);
  E("pthread_spin_trylock", SpinTrylock);
  E("pthread_spin_unlock", SpinUnlock);
  E("getrusage", Getrusage);
  E("times", Times);
  E("utime", Utime);
  E("utimes", Utimes);
  E("lutimes", Lutimes);
  E("futimes", Futimes);
  E("futimesat", Futimesat);
  E("clock_nanosleep", ClockNanosleep);
  E("clock_getcpuclockid", ClockGetcpuclockid);
  E("clock_settime", ClockSettime);
  E("settimeofday", Settimeofday);
  E("sysinfo", Sysinfo);
  E("prctl", Prctl);
  E("getrandom", Getrandom);
  E("getentropy", Getentropy);
  E("memfd_create", MemfdCreate);
  E("madvise", Madvise);
  E("fnmatch", Fnmatch);
  E("posix_madvise", PosixMadvise);
  E("msync", Msync);
  E("mlock", Mlock);
  E("munlock", Munlock);
  E("mlock2", Mlock2);
  E("mlockall", Mlockall);
  E("munlockall", Munlockall);
  E("mincore", Mincore);
  E("dup3", Dup3);
  E("flock", Flock);
  E("lockf", Lockf);
  E("lockf64", Lockf);
  E("posix_fadvise", PosixFadvise);
  E("posix_fadvise64", PosixFadvise);
  E("posix_fallocate", PosixFallocate);
  E("posix_fallocate64", PosixFallocate);
  E("fallocate", Fallocate);
  E("fallocate64", Fallocate);
  E("sync", Sync);
  E("syncfs", Zero1);
  E("getpgrp", Getpid);
  E("getpgid", Getpgid);
  E("getsid", Getpgid);
  E("setsid", Setsid);
  E("setpgid", Zero2);
  E("getgroups", Getgroups);
  E("setgroups", Setgroups);
  E("getresuid", Getresuid);
  E("getresgid", Getresgid);
  E("ttyname", Ttyname);
  E("ttyname_r", TtynameR);
  E("tcgetattr", Tcgetattr);
  E("tcsetattr", Tcsetattr);
  E("inotify_init", InotifyInit);
  E("inotify_init1", InotifyInit1);
  E("inotify_add_watch", InotifyAddWatch);
  E("inotify_rm_watch", InotifyRmWatch);
  E("getdomainname", Getdomainname);
  E("sethostname", Sethostname);
  E("statfs", Statfs);
  E("statfs64", Statfs);
  E("fstatfs", Fstatfs);
  E("fstatfs64", Fstatfs);
  E("getxattr", Getxattr);
  E("lgetxattr", Lgetxattr);
  E("fgetxattr", Fgetxattr);
  E("__fgetxattr", RawFgetxattr);
  E("setxattr", Setxattr);
  E("lsetxattr", Lsetxattr);
  E("fsetxattr", Fsetxattr);
  E("__fsetxattr", RawFsetxattr);
  E("listxattr", Listxattr);
  E("llistxattr", Llistxattr);
  E("flistxattr", Flistxattr);
  E("__flistxattr", RawFlistxattr);
  E("removexattr", Removexattr);
  E("lremovexattr", Lremovexattr);
  E("fremovexattr", Fremovexattr);
  E("setmntent", Setmntent);
  E("getmntent", Getmntent);
  E("getmntent_r", GetmntentR);
  E("endmntent", Endmntent);
  E("hasmntopt", Hasmntopt);
  E("mount", MountUnpermitted);
  E("umount", MountUnpermitted);
  E("umount2", MountUnpermitted);
}

}  // namespace gesher::bionic
