// gesher arm64 translator: guest-side libc pieces (gesher_arm64.dll; ADR 0047,
// docs/arm64.md).
//
// The guest calls the same bionic shim (compat/bionic) an x86-64 .so calls,
// through trampolines. That is right for nearly all of libc, because bionic's
// LP64 types are the same on x86-64 and arm64 — except for a few interfaces
// whose layout or numbering is architecture-specific:
//  - struct stat (144 bytes on x86-64, 128 on arm64) and struct epoll_event
//    (packed, 12 bytes on x86-64; 16 on arm64): wrappers convert;
//  - syscall(2) numbers (arm64 uses the generic table): a translation table
//    onto the shim's functions, shared with raw `SVC #0` in guest code;
//  - getauxval(AT_HWCAP): arm64 capability bits, only those the translator
//    implements (no LSE atomics, so outline-atomics code takes LL/SC paths);
//  - mallinfo: AAPCS64 passes its struct return's address in x8;
//  - setjmp/longjmp: they save and restore registers, so they must be guest
//    code (AArch64, emitted here), not the host's;
//  - the floating-point environment (FPCR/FPSR, fenv_t, FE_* values);
//  - strtold-family conversions use that guest rounding/exception environment;
//  - four O_* open flags (O_DIRECTORY, O_NOFOLLOW, O_DIRECT, O_LARGEFILE);
//  - localeconv's CHAR_MAX sentinels (unsigned char on Android arm64);
//  - DNS bitstring rendering's plain-char promotion (unsigned on arm64);
//  - dlsym: returns these definitions for those names;
//  - the shim's va_list functions (vsnprintf...): registered so the guest's
//    AAPCS64 va_list is converted to System V when the guest calls them.
// The loader asks guest_symbol(name) before binding a guest import to the shim.

#include "translator.h"
#include "guest_setjmp.h"
#include "numeric_fenv.h"
#include <gesher/symbol_table.h>

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace gesher_arm64 {

namespace {

using HostFn6 = int64_t(GESHER_SYSV*)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t);

gesher::SymbolTable g_overrides;

void* Host(const char* name) {
  return g_host != nullptr && g_host->resolve != nullptr ? g_host->resolve(name) : nullptr;
}

int* HostErrno() {
  static auto errno_fn = reinterpret_cast<int*(GESHER_SYSV*)()>(Host("__errno"));
  return errno_fn != nullptr ? errno_fn() : nullptr;
}

void SetErrno(int e) {
  if (int* p = HostErrno()) *p = e;
}

constexpr int kENOSYS = 38;
constexpr int kEFAULT = 14;

// pthread_create inherits its caller's floating-point environment. Capture
// guest FPCR/FPSR rather than the host's restored x86 environment here.
using ThreadStart = void*(GESHER_SYSV*)(void*);
using ThreadCreate = int(GESHER_SYSV*)(void*, const void*, ThreadStart, void*);
ThreadCreate g_pthread_create = nullptr;
struct GuestThreadStart {
  ThreadStart function;
  void* argument;
  uint32_t fpcr;
  uint32_t fpsr;
  std::atomic<int32_t> references{2};
  std::atomic<int32_t> ready{0};
};
void ReleaseGuestThreadStart(GuestThreadStart* start) {
  if (start->references.fetch_sub(1, std::memory_order_acq_rel) == 1) delete start;
}
// --- fork, vfork, clone (ADR 0092) -------------------------------------------------
// A real child process: the bionic shim clones this process
// (RtlCloneUserProcess) with its locks and the translator's held (the hooks),
// and the child, with this thread only, returns from the same host call to
// the same guest code with 0, the parent with the child's pid. It runs on
// this thread's Env (its guest stack, TLS and Jits) in its own copy of the
// address space.
constexpr int kSigchld = 17;
constexpr int kEINVAL = 22;

// CLONE_CHILD_CLEARTID's word in a raw clone's child (its forking thread).
thread_local uint64_t t_clear_child_tid = 0;
void* g_host_syscall = nullptr;
void* g_exit_thread = nullptr;

struct ForkHooks {
  int (GESHER_SYSV* try_prepare)();
  void (GESHER_SYSV* parent)();
  void (GESHER_SYSV* child)();
  int (GESHER_SYSV* mapping)(int op);  // the guest mapping lock: 0 try, 1 unlock, 2 child
};
// The guest mapping lock (below) for the shim's fork rounds.
int GESHER_SYSV GuestMappingForFork(int op);
const ForkHooks kForkHooks = {&TryForkPrepare, &ForkParent, &ForkChild, &GuestMappingForFork};
using ShimFork = int(GESHER_SYSV*)(int, int, const ForkHooks*);
ShimFork g_shim_fork = nullptr;

int ForkProcess(int exit_signal, bool run_atfork) {
  if (g_shim_fork == nullptr) {
    SetErrno(kENOSYS);
    return -1;
  }
  ReleaseRetiredForFork();
  return g_shim_fork(exit_signal, run_atfork ? 1 : 0, &kForkHooks);
}

// fork(), and vfork() as a copy too (POSIX allows it; the child of vfork
// may only exec or _exit, which a copy also serves). pthread_atfork
// handlers run around both; _Fork runs none.
int GESHER_SYSV GuestFork() { return ForkProcess(kSigchld, true); }
int GESHER_SYSV GuestUnderscoreFork() { return ForkProcess(kSigchld, false); }

// clone(2), arm64's argument order: flags, newsp, parent_tid, tls, child_tid.
// A fork-like clone (no CLONE_VM, no CLONE_THREAD) makes a real child as
// fork does, with the exit signal in CSIGNAL (0: none; such a "clone child"
// is waited for with __WCLONE or __WALL). Thread-style clones and flags this
// process model cannot give (shared memory, descriptor table or fs info,
// a new TLS, vfork suspension, namespaces, tracing) stay ENOSYS, as every
// clone was before. CLONE_CHILD_SETTID and CLONE_CHILD_CLEARTID (bionic's own
// fork uses both) act on the child's copy of the word: its thread id is
// stored there, and cleared (with a futex wake) when that thread leaves by the
// raw exit system call. Returns the raw result (-errno).
constexpr uint64_t kCloneVm = 0x100, kCloneSighand = 0x800, kCloneThread = 0x10000,
                   kCloneParentSettid = 0x100000, kCloneChildCleartid = 0x200000,
                   kCloneDetached = 0x400000, kCloneUntraced = 0x800000,
                   kCloneChildSettid = 0x1000000, kCsignal = 0xff;
int64_t GuestClone(const uint64_t a[6]) {
  const uint64_t flags = a[0];
  // Linux's own validity checks first.
  if ((flags & kCloneThread) != 0 && (flags & kCloneSighand) == 0) return -kEINVAL;
  if ((flags & kCloneSighand) != 0 && (flags & kCloneVm) == 0) return -kEINVAL;
  const int exit_signal = static_cast<int>(flags & kCsignal);
  if (exit_signal > 64) return -kEINVAL;
  constexpr uint64_t kSupported = kCsignal | kCloneParentSettid | kCloneChildSettid |
                                  kCloneChildCleartid | kCloneDetached | kCloneUntraced;
  if ((flags & ~kSupported) != 0) return -kENOSYS;
  int pid = ForkProcess(exit_signal, false);
  if (pid < 0) {
    int* e = HostErrno();
    return -(e != nullptr && *e != 0 ? *e : kENOSYS);
  }
  // The kernel ignores a fault writing these words; so does WriteProcessMemory.
  if (pid > 0 && (flags & kCloneParentSettid) != 0) {
    const int32_t value = pid;
    WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(a[2]), &value, sizeof(value), nullptr);
  }
  if (pid == 0 && (flags & kCloneChildSettid) != 0) {
    // The child's thread id, as its gettid() returns it (tid == pid for the
    // thread group leader).
    const int32_t value = static_cast<int32_t>(GetCurrentProcessId());
    WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(a[4]), &value, sizeof(value), nullptr);
  }
  if (pid == 0 && (flags & kCloneChildCleartid) != 0) t_clear_child_tid = a[4];
  return pid;
}

// The raw exit system call: CLONE_CHILD_CLEARTID's word is cleared and woken
// (FUTEX_WAKE, one waiter) as the thread leaves, then the shim ends it.
int64_t GuestRawExit(int64_t code) {
  if (t_clear_child_tid != 0) {
    const int32_t zero = 0;
    if (WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(t_clear_child_tid), &zero,
                           sizeof(zero), nullptr) &&
        g_host_syscall != nullptr) {
      reinterpret_cast<int64_t(GESHER_SYSV*)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                                             int64_t)>(g_host_syscall)(202, static_cast<int64_t>(t_clear_child_tid),
                                                                       1 /*FUTEX_WAKE*/, 1, 0, 0, 0);
    }
  }
  if (g_exit_thread != nullptr) reinterpret_cast<void(GESHER_SYSV*)(int)>(g_exit_thread)(static_cast<int>(code));
  SetErrno(kENOSYS);
  return -1;
}

void* GESHER_SYSV StartGuestThread(void* opaque) {
  auto* start = static_cast<GuestThreadStart*>(opaque);
  ThreadStart function = start->function;
  void* argument = start->argument;
  // Creating the Env publishes its private stack before the creator can query
  // this pthread. Release the startup record before guest code, which may
  // terminate through pthread_exit rather than returning through this frame.
  SetGuestFpcr(start->fpcr);
  SetGuestFpsr(start->fpsr);
  start->ready.store(1, std::memory_order_release);
  WakeByAddressAll(&start->ready);
  ReleaseGuestThreadStart(start);
  return function(argument);
}
int GESHER_SYSV GuestPthreadCreate(void* thread, const void* attributes, ThreadStart function, void* argument) {
  auto* start = new (std::nothrow) GuestThreadStart{function, argument, GuestFpcr(), GuestFpsr()};
  if (start == nullptr) return 12;  // Android ENOMEM.
  int result = g_pthread_create(thread, attributes, StartGuestThread, start);
  if (result != 0) {
    delete start;
  } else {
    int32_t pending = 0;
    while (start->ready.load(std::memory_order_acquire) == 0)
      WaitOnAddress(&start->ready, &pending, sizeof pending, INFINITE);
    ReleaseGuestThreadStart(start);
  }
  return result;
}

// arm64's wchar_t is unsigned; x86_64's common width entry takes signed wchar32.
using WidthFn = int(GESHER_SYSV*)(uint32_t);
WidthFn g_wcwidth = nullptr;

int GESHER_SYSV GuestWcwidth(uint32_t c) {
  // All out-of-range unsigned values have the same ICU properties. Keep them
  // outside x86_64's signed C0 branch while sharing its exact Unicode logic.
  return g_wcwidth(c >= UINT32_C(0x80000000) ? UINT32_C(0x110000) : c);
}

int GESHER_SYSV GuestWcswidth(const uint32_t* s, size_t n) {
  int total = 0;
  for (size_t i = 0; i < n && s[i] != 0; ++i) {
    int width = GuestWcwidth(s[i]);
    if (width == -1) return -1;
    total += width;
  }
  return total;
}

// --- localeconv: identical LP64 pointers, architecture-specific char values ----
struct Arm64Lconv {
  const char* strings[10];
  uint8_t indicators[14];
};
static_assert(sizeof(Arm64Lconv) == 96 && offsetof(Arm64Lconv, indicators) == 80);
void* g_localeconv = nullptr;

const Arm64Lconv* GESHER_SYSV GuestLocaleconv() {
  static const Arm64Lconv locale = [] {
    using Function = const void*(GESHER_SYSV*)();
    Arm64Lconv result;
    std::memcpy(&result, reinterpret_cast<Function>(g_localeconv)(), sizeof(result));
    // Both bionic locales use CHAR_MAX for all fourteen monetary indicators.
    // The host/x86-64 char is signed (127); Android arm64 char is unsigned.
    std::memset(result.indicators, 0xff, sizeof(result.indicators));
    return result;
  }();
  return &locale;
}

// --- struct stat ---------------------------------------------------------------
struct X64Stat {  // bionic x86-64 struct stat
  uint64_t st_dev, st_ino, st_nlink;
  uint32_t st_mode, st_uid, st_gid, pad0;
  uint64_t st_rdev;
  int64_t st_size, st_blksize, st_blocks;
  int64_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
  int64_t unused[3];
};
static_assert(sizeof(X64Stat) == 144, "x86-64 struct stat");
struct A64Stat {  // bionic arm64 struct stat
  uint64_t st_dev, st_ino;
  uint32_t st_mode, st_nlink, st_uid, st_gid;
  uint64_t st_rdev, pad1;
  int64_t st_size;
  int32_t st_blksize, pad2;
  int64_t st_blocks;
  int64_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
  uint32_t unused4, unused5;
};
static_assert(sizeof(A64Stat) == 128, "arm64 struct stat");

void ToGuest(const X64Stat& h, A64Stat* g) {
  std::memset(g, 0, sizeof(*g));
  g->st_dev = h.st_dev;
  g->st_ino = h.st_ino;
  g->st_mode = h.st_mode;
  g->st_nlink = static_cast<uint32_t>(h.st_nlink);
  g->st_uid = h.st_uid;
  g->st_gid = h.st_gid;
  g->st_rdev = h.st_rdev;
  g->st_size = h.st_size;
  g->st_blksize = static_cast<int32_t>(h.st_blksize);
  g->st_blocks = h.st_blocks;
  g->atime = h.atime;
  g->atime_ns = h.atime_ns;
  g->mtime = h.mtime;
  g->mtime_ns = h.mtime_ns;
  g->ctime = h.ctime;
  g->ctime_ns = h.ctime_ns;
}

void* g_stat = nullptr;
void* g_lstat = nullptr;
void* g_fstat = nullptr;
void* g_fstatat = nullptr;

int GESHER_SYSV GuestStat(const char* path, A64Stat* st) {
  X64Stat h;
  int r = reinterpret_cast<int(GESHER_SYSV*)(const char*, X64Stat*)>(g_stat)(path, &h);
  if (r == 0 && st != nullptr) ToGuest(h, st);
  return r;
}
int GESHER_SYSV GuestLstat(const char* path, A64Stat* st) {
  X64Stat h;
  int r = reinterpret_cast<int(GESHER_SYSV*)(const char*, X64Stat*)>(g_lstat)(path, &h);
  if (r == 0 && st != nullptr) ToGuest(h, st);
  return r;
}
int GESHER_SYSV GuestFstat(int fd, A64Stat* st) {
  X64Stat h;
  int r = reinterpret_cast<int(GESHER_SYSV*)(int, X64Stat*)>(g_fstat)(fd, &h);
  if (r == 0 && st != nullptr) ToGuest(h, st);
  return r;
}
int GESHER_SYSV GuestFstatat(int dirfd, const char* path, A64Stat* st, int flags) {
  X64Stat h;
  int r = reinterpret_cast<int(GESHER_SYSV*)(int, const char*, X64Stat*, int)>(g_fstatat)(
      dirfd, path, &h, flags);
  if (r == 0 && st != nullptr) ToGuest(h, st);
  return r;
}

// Traversal callbacks have the same stat-layout difference as stat().
struct GuestFtwInfo { int base, level; };
using GuestFtwFn = int(GESHER_SYSV*)(const char*, const A64Stat*, int);
using GuestNftwFn = int(GESHER_SYSV*)(const char*, const A64Stat*, int, GuestFtwInfo*);
using HostFtwCallback = int(GESHER_SYSV*)(const char*, const X64Stat*, int);
using HostNftwCallback = int(GESHER_SYSV*)(const char*, const X64Stat*, int, GuestFtwInfo*);
void* g_ftw = nullptr;
void* g_nftw = nullptr;
thread_local GuestFtwFn g_ftw_callback = nullptr;
thread_local GuestNftwFn g_nftw_callback = nullptr;
int GESHER_SYSV GuestFtwCallback(const char* path, const X64Stat* host, int type) {
  A64Stat guest;
  ToGuest(*host, &guest);
  return g_ftw_callback(path, &guest, type);
}
int GESHER_SYSV GuestNftwCallback(const char* path, const X64Stat* host, int type, GuestFtwInfo* info) {
  A64Stat guest;
  ToGuest(*host, &guest);
  return g_nftw_callback(path, &guest, type, info);
}
int GESHER_SYSV GuestFtw(const char* path, GuestFtwFn fn, int nfds) {
  if (!path || !fn) { SetErrno(22); return -1; }
  auto saved = g_ftw_callback;
  g_ftw_callback = fn;
  int result = reinterpret_cast<int(GESHER_SYSV*)(const char*, HostFtwCallback, int)>(g_ftw)(
      path, GuestFtwCallback, nfds);
  g_ftw_callback = saved;
  return result;
}
int GESHER_SYSV GuestNftw(const char* path, GuestNftwFn fn, int nfds, int flags) {
  if (!path || !fn) { SetErrno(22); return -1; }
  auto saved = g_nftw_callback;
  g_nftw_callback = fn;
  int result = reinterpret_cast<int(GESHER_SYSV*)(const char*, HostNftwCallback, int, int)>(g_nftw)(
      path, GuestNftwCallback, nfds, flags);
  g_nftw_callback = saved;
  return result;
}

// --- struct epoll_event ------------------------------------------------------
struct __attribute__((packed)) X64EpollEvent {
  uint32_t events;
  uint64_t data;
};
struct A64EpollEvent {
  uint32_t events;
  uint32_t pad;
  uint64_t data;
};
static_assert(sizeof(X64EpollEvent) == 12 && sizeof(A64EpollEvent) == 16, "epoll_event");

void* g_epoll_ctl = nullptr;
void* g_epoll_wait = nullptr;
void* g_epoll_pwait = nullptr;

int GESHER_SYSV GuestEpollCtl(int ep, int op, int fd, A64EpollEvent* ev) {
  X64EpollEvent h{};
  if (ev != nullptr) {
    h.events = ev->events;
    h.data = ev->data;
  }
  return reinterpret_cast<int(GESHER_SYSV*)(int, int, int, X64EpollEvent*)>(g_epoll_ctl)(
      ep, op, fd, ev != nullptr ? &h : nullptr);
}
int GESHER_SYSV GuestEpollPwait(int ep, A64EpollEvent* evs, int max, int timeout,
                                const void* sigmask) {
  if (max <= 0 || evs == nullptr) {
    SetErrno(22);  // EINVAL
    return -1;
  }
  std::vector<X64EpollEvent> h(static_cast<size_t>(max));
  int r = g_epoll_pwait != nullptr
              ? reinterpret_cast<int(GESHER_SYSV*)(int, X64EpollEvent*, int, int, const void*)>(
                    g_epoll_pwait)(ep, h.data(), max, timeout, sigmask)
              : reinterpret_cast<int(GESHER_SYSV*)(int, X64EpollEvent*, int, int)>(g_epoll_wait)(
                    ep, h.data(), max, timeout);
  for (int i = 0; i < r; ++i) {
    evs[i].events = h[i].events;
    evs[i].pad = 0;
    evs[i].data = h[i].data;
  }
  return r;
}
int GESHER_SYSV GuestEpollWait(int ep, A64EpollEvent* evs, int max, int timeout) {
  return GuestEpollPwait(ep, evs, max, timeout, nullptr);
}

// --- open flags -----------------------------------------------------------------
// Four O_* bits are numbered differently on arm64 (the generic table) and
// x86-64 (the shim's): O_DIRECTORY, O_NOFOLLOW, O_DIRECT, O_LARGEFILE.
// libc++'s std::filesystem::remove_all opens entries with O_DIRECTORY |
// O_NOFOLLOW to tell directories from files, so they must mean the same.
constexpr int kA64Directory = 040000, kA64Nofollow = 0100000, kA64Direct = 0200000,
              kA64Largefile = 0400000;
constexpr int kX64Directory = 0200000, kX64Nofollow = 0400000, kX64Direct = 040000,
              kX64Largefile = 0100000;
constexpr int kMovedBits = 040000 | 0100000 | 0200000 | 0400000;

int ToHostFlags(int f) {
  int out = f & ~kMovedBits;
  if (f & kA64Directory) out |= kX64Directory;
  if (f & kA64Nofollow) out |= kX64Nofollow;
  if (f & kA64Direct) out |= kX64Direct;
  if (f & kA64Largefile) out |= kX64Largefile;
  return out;
}
int ToGuestFlags(int f) {
  int out = f & ~kMovedBits;
  if (f & kX64Directory) out |= kA64Directory;
  if (f & kX64Nofollow) out |= kA64Nofollow;
  if (f & kX64Direct) out |= kA64Direct;
  if (f & kX64Largefile) out |= kA64Largefile;
  return out;
}

void* g_open = nullptr;
void* g_openat = nullptr;
void* g_fcntl = nullptr;
void* g_spawn_addopen = nullptr;

int GESHER_SYSV GuestOpen(const char* path, int flags, int mode) {
  return reinterpret_cast<int(GESHER_SYSV*)(const char*, int, int)>(g_open)(path, ToHostFlags(flags), mode);
}
int GESHER_SYSV GuestOpenat(int dirfd, const char* path, int flags, int mode) {
  return reinterpret_cast<int(GESHER_SYSV*)(int, const char*, int, int)>(g_openat)(
      dirfd, path, ToHostFlags(flags), mode);
}
int GESHER_SYSV GuestSpawnAddOpen(void* actions, int fd, const char* path, int flags, uint32_t mode) {
  return reinterpret_cast<int(GESHER_SYSV*)(void*, int, const char*, int, uint32_t)>(g_spawn_addopen)(
      actions, fd, path, ToHostFlags(flags), mode);
}
int64_t GESHER_SYSV GuestFcntl(int fd, int cmd, int64_t arg) {
  constexpr int kGetfl = 3, kSetfl = 4;
  if (cmd == kSetfl) arg = ToHostFlags(static_cast<int>(arg));
  int64_t r = reinterpret_cast<int64_t(GESHER_SYSV*)(int, int, int64_t)>(g_fcntl)(fd, cmd, arg);
  if (cmd == kGetfl && r >= 0) r = ToGuestFlags(static_cast<int>(r));
  return static_cast<int32_t>(r);
}

// --- getauxval -----------------------------------------------------------------
void* g_getauxval = nullptr;
constexpr uint64_t kHwcap = kGuestHwcap;  // translator.h
const char kPlatform[] = "aarch64";

uint64_t GESHER_SYSV GuestGetauxval(uint64_t type) {
  switch (type) {
    case 16: return kHwcap;                                // AT_HWCAP
    case 26: return 0;                                     // AT_HWCAP2
    case 15: return reinterpret_cast<uint64_t>(kPlatform);  // AT_PLATFORM
    case 3:                                                // AT_PHDR
    case 4:                                                // AT_PHENT
    case 5: {                                              // AT_PHNUM
      // The host's answer first: an ELF-runner program's own headers
      // (compat/elf/exec). Else the main program's (arm64_runtime.cc), as
      // /proc/self/auxv gives them: one page that starts with its ELF header.
      if (g_getauxval != nullptr) {
        int* error = HostErrno();
        const int saved = error != nullptr ? *error : 0;
        auto host_getauxval = reinterpret_cast<uint64_t(GESHER_SYSV*)(uint64_t)>(g_getauxval);
        if (uint64_t value = host_getauxval(type)) return value;
        if (error != nullptr) *error = saved;  // not ENOENT when the page answers
      }
      const auto* phdr = static_cast<const uint8_t*>(Host("__gesher_arm64_phdr"));
      if (phdr == nullptr) break;
      if (type == 3) return reinterpret_cast<uint64_t>(phdr);
      if (type == 4) return 56;  // sizeof(Elf64_Phdr)
      const auto* ehdr =
          reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(phdr) & ~uintptr_t{0xfff});
      uint16_t phnum = 0;
      std::memcpy(&phnum, ehdr + 56, sizeof(phnum));  // e_phnum
      return phnum;
    }
    case 33: {                                             // AT_SYSINFO_EHDR
      // The vDSO is the translator's (arm64_runtime.cc), not the host's: x86_64
      // code in the process keeps the shim's answer.
      void* const vdso = Host("__gesher_arm64_vdso");
      if (vdso != nullptr) return reinterpret_cast<uint64_t>(vdso);
      SetErrno(2);  // ENOENT
      return 0;
    }
    default:
      break;
  }
  return g_getauxval != nullptr
             ? reinterpret_cast<uint64_t(GESHER_SYSV*)(uint64_t)>(g_getauxval)(type)
             : 0;
}

// --- syscall(2) ------------------------------------------------------------------
// arm64 (generic) syscall number -> the shim function that does the same,
// with how its result is returned. 'i': int (-1/errno), 'l': long/pointer,
// 'e': an int that is zero on success or the error number itself.
struct SyscallMap {
  uint32_t nr;
  const char* fn;
  char ret;
};
const SyscallMap kSyscalls[] = {
    {5, "setxattr", 'i'}, {6, "lsetxattr", 'i'}, {7, "__fsetxattr", 'i'},
    {8, "getxattr", 'l'}, {9, "lgetxattr", 'l'}, {10, "__fgetxattr", 'l'},
    {11, "listxattr", 'l'}, {12, "llistxattr", 'l'}, {13, "__flistxattr", 'l'},
    {14, "removexattr", 'i'}, {15, "lremovexattr", 'i'}, {16, "fremovexattr", 'i'},
    {17, "getcwd", 'p'},      {19, "eventfd", 'i'},      {20, "epoll_create1", 'i'},
    {23, "dup", 'i'},         {24, "dup3", 'i'},
    {26, "inotify_init1", 'i'}, {27, "inotify_add_watch", 'i'}, {28, "inotify_rm_watch", 'i'},
    {32, "flock", 'i'},
    {25, "fcntl", 'i'},       {29, "ioctl", 'i'},        {34, "mkdirat", 'i'},
    {35, "unlinkat", 'i'},    {38, "renameat", 'i'},     {43, "statfs", 'i'},
    {44, "fstatfs", 'i'},     {46, "ftruncate", 'i'},    {47, "fallocate", 'i'},
    {48, "faccessat", 'i'},   {56, "openat", 'i'},       {57, "close", 'i'},
    {59, "pipe2", 'i'},       {61, "getdents64", 'l'},   {62, "lseek", 'l'},
    {63, "read", 'l'},
    {64, "write", 'l'},       {65, "readv", 'l'},        {66, "writev", 'l'},
    {67, "pread64", 'l'},     {68, "pwrite64", 'l'},
    // On LP64 the full offset is in a[3]; the shim ignores the fifth word.
    {69, "preadv64", 'l'},    {70, "pwritev64", 'l'},    {78, "readlinkat", 'l'},
    {82, "fsync", 'i'},       {83, "fdatasync", 'i'},    {94, "_exit", 'i'},
    {85, "timerfd_create", 'i'}, {86, "timerfd_settime", 'i'}, {87, "timerfd_gettime", 'i'},
    {101, "nanosleep", 'i'},  {102, "getitimer", 'i'},   {103, "setitimer", 'i'},
    {113, "clock_gettime", 'i'}, {114, "clock_getres", 'i'},
    {117, "__gesher_ptrace_syscall", 'l'}, {260, "wait4", 'i'},
    {124, "sched_yield", 'i'}, {123, "sched_getaffinity", 'i'}, {129, "kill", 'i'},
    {130, "tkill", 'i'},      {131, "tgkill", 'i'},     {132, "sigaltstack", 'i'},
    {160, "uname", 'i'},
    {163, "getrlimit", 'i'},
    {165, "getrusage", 'i'},  {167, "prctl", 'i'},       {169, "gettimeofday", 'i'},
    {172, "getpid", 'i'},     {173, "getppid", 'i'},     {174, "getuid", 'i'},
    {175, "geteuid", 'i'},    {176, "getgid", 'i'},      {177, "getegid", 'i'},
    {179, "sysinfo", 'i'},    {198, "socket", 'i'},      {203, "connect", 'i'},
    // execve: a raw SVC in a forked child (Appdome's loader runs a program with
    // its output on a pipe, #683). Returns only on failure.
    {221, "execve", 'i'},
    {215, "munmap", 'i'},     {222, "mmap", 'l'},        {223, "posix_fadvise64", 'e'},
    {226, "mprotect", 'i'},
    {228, "mlock", 'i'},      {229, "munlock", 'i'},     {230, "mlockall", 'i'},
    {231, "munlockall", 'i'},  {233, "madvise", 'i'},     {278, "getrandom", 'l'},
    {279, "memfd_create", 'i'}, {284, "mlock2", 'i'},
    {260, "wait4", 'i'},
    // These calls share libc's layout. Raw signal and wait syscalls below
    // need their kernel argument layout and timeout writeback instead.
    {49, "chdir", 'i'},       {199, "socketpair", 'i'},  {200, "bind", 'i'},
    {201, "listen", 'i'},     {202, "accept", 'i'},      {204, "getsockname", 'i'},
    {205, "getpeername", 'i'}, {206, "sendto", 'l'},      {207, "recvfrom", 'l'},
    {208, "setsockopt", 'i'}, {209, "getsockopt", 'i'},  {210, "shutdown", 'i'},
    {211, "sendmsg", 'l'},    {212, "recvmsg", 'l'},     {227, "msync", 'i'},
    {232, "mincore", 'i'},    {242, "accept4", 'i'},
};
std::unordered_map<uint32_t, std::pair<void*, char>> g_syscalls;

// mprotect/mmap: the host never runs guest code (guest code pages are not
// executable, so a host call of a guest function pointer faults into its
// host_entry stub). A guest that makes pages PROT_EXEC itself - an
// anti-tamper library re-protecting its own text, libtaz_full.so - would make
// them host-executable: a host call of a guest pointer there (pthread_once,
// qsort, a JNI callback) then runs AArch64 bytes as x86 and dies with SIGILL
// (or worse) instead. PROT_EXEC becomes PROT_READ: the translator reads it,
// and the pages become guest code. A guest may write code into memory that is
// no guest library's: Facebook's force_dlopen (libforce_dlopen.so, WhatsApp)
// writes a `blr x2` trampoline over the string gai_strerror(EAI_NONAME)
// returns, so that dlopen sees a caller inside libc, then jumps to it.
//
// The translator's own pages hold the trampolines of host functions, and it
// adds one each time the guest binds another. A guest that hooks a libc
// function in place (WhatsApp's libessential) re-protects that trampoline's
// page PROT_READ|PROT_EXEC when done. Those pages stay read-write, or the
// next binding (the next library's imports) faults in the host.
constexpr int kProtRead = 1;
constexpr int kProtWrite = 2;
constexpr int kProtExec = 4;
void* g_mprotect = nullptr;
void* g_mmap = nullptr;
void* g_munmap = nullptr;

int GuestProt(int prot) { return (prot & kProtExec) != 0 ? (prot & ~kProtExec) | kProtRead : prot; }

// Each guest mprotect/mmap/munmap/mremap changes the host mapping and the
// translator's record of it as one step: otherwise two threads changing the
// same page (RW in one, R-X in the other) could leave the record clean R-X
// while the page is writable. Held over the translator's broadcast too, so a
// later R-X of the same pages cannot see them clean before every Jit has the
// range. Lock order: this, then the translator's protection record, regions,
// live-Jit list, a Jit's page record and dynarmic's own mutex; none of those
// is held while a guest mapping call is made.
std::mutex g_guest_mapping_mutex;

// A guest fork (ADR 0092) holds it across the clone, so no thread is between
// a host mapping change and the record of it. The shim's fork takes it at the
// start of each round, after the pthread_atfork prepare handlers (which may
// map memory under their own locks, as on Linux, where they run before any
// kernel lock) and before the fork set. It is the outermost lock of a guest
// mapping call, and the threads of such a call keep it while they wait for
// gesher-base's mapping lock, which the fork set tries; so the shim tries it
// for a short slice at the start of a round (op 0, 1 when taken) rather than
// only once, and a round that does not get it, like one that fails, gives
// everything back and yields: a thread that holds it while it waits for
// something the forking thread holds (a dl_iterate_phdr callback's fork while
// another thread unmaps that object) is never waited for without bound, and
// the fork fails with EAGAIN at the fork set's deadline instead. A library
// constructor that maps under the ELF loader's lock (which the fork only
// tries) goes on between rounds. The parent and child handlers run after it
// is given back.
//
// The guest heap gate. The clone copies the address space while the
// parent's other threads run on: only the state no thread changes during the
// clone reaches the child consistent. The fork set and the locks above keep
// threads out of Gesher's own state, and ntdll holds the heap's lock for the
// clone, but the heap's low-fragmentation front end (which serves nearly
// every small block) allocates and frees without that lock. A guest thread
// in malloc or free at the clone could leave the child a heap whose bucket
// and block records disagree, and the child's first allocations from that
// bucket would fail it (heap corruption ends a process without a signal).
// Bionic's own fork keeps every thread out of the allocator for the fork
// (its allocators' pthread_atfork handlers lock every arena); this gate does
// the same for the guest's malloc family (below): each call counts itself in
// while the gate is open, and the fork, at the start of a round after the
// mapping lock, closes the gate and waits briefly for the calls in progress
// to leave. Such a call holds no lock the fork holds (the fork set is not
// held yet; a heap call takes no Gesher lock but the aligned-block table's,
// which is in the set), so they leave at once unless preempted; a round in
// which they do not leave in time gives everything back like any round that
// finds a lock busy. Threads that call the guest malloc while it is closed
// wait for it to open, as they would for an arena lock.
constexpr size_t kHeapGateSlots = 64;  // spread over cache lines: no shared write per call
struct alignas(64) HeapGateSlot {
  std::atomic<int32_t> inside{0};
};
HeapGateSlot g_heap_gate_slots[kHeapGateSlots];
std::atomic<int32_t> g_heap_gate_closed{0};
std::atomic<uint32_t> g_heap_gate_next{0};
thread_local int32_t t_heap_gate_depth = 0;
thread_local int32_t t_heap_gate_slot = -1;
// How long a round waits for the heap calls in progress to leave.
constexpr ULONGLONG kHeapGateDrainMs = 50;

class GuestHeapCall {
 public:
  GuestHeapCall() {
    // Nested (a guest handler that interrupted this thread's heap call): the
    // outer call already counts this thread.
    if (t_heap_gate_depth++ > 0) return;
    if (t_heap_gate_slot < 0) {
      t_heap_gate_slot =
          static_cast<int32_t>(g_heap_gate_next.fetch_add(1, std::memory_order_relaxed) % kHeapGateSlots);
    }
    std::atomic<int32_t>& inside = g_heap_gate_slots[t_heap_gate_slot].inside;
    for (unsigned waits = 0;;) {
      // Counted in, then the gate checked; the fork closes it, then reads the
      // counts (both sequentially consistent): one of the two sees the other.
      inside.fetch_add(1, std::memory_order_seq_cst);
      if (g_heap_gate_closed.load(std::memory_order_seq_cst) == 0) return;
      inside.fetch_sub(1, std::memory_order_seq_cst);
      while (g_heap_gate_closed.load(std::memory_order_acquire) != 0) {
        if (waits++ < 64) SwitchToThread();
        else Sleep(1);
      }
    }
  }
  ~GuestHeapCall() {
    if (--t_heap_gate_depth > 0) return;
    // Release: the fork that sees this thread out sees its heap writes done.
    g_heap_gate_slots[t_heap_gate_slot].inside.fetch_sub(1, std::memory_order_release);
  }
  GuestHeapCall(const GuestHeapCall&) = delete;
  GuestHeapCall& operator=(const GuestHeapCall&) = delete;
};

// The calling thread's own count: 1 while it is inside a heap call. A fork
// from a guest handler that interrupted one of this thread's heap calls (a
// crash reporter's SIGSEGV handler forking for a fault inside free, which
// fault_signals delivers on this thread) must not wait for itself: it would
// fail every round until the fork set's deadline. Such a fork leaves the
// child that heap call's state, as a fork from a signal handler does on Linux.
int32_t OwnHeapGateCount(size_t slot) {
  return t_heap_gate_depth > 0 && t_heap_gate_slot == static_cast<int32_t>(slot) ? 1 : 0;
}

bool HeapGateEmpty() {
  for (size_t i = 0; i < kHeapGateSlots; ++i) {
    if (g_heap_gate_slots[i].inside.load(std::memory_order_seq_cst) != OwnHeapGateCount(i)) return false;
  }
  return true;
}

// Closes the gate and waits (bounded) for the heap calls in progress; false,
// with the gate open again, when one is still inside at the bound.
bool CloseHeapGate() {
  g_heap_gate_closed.store(1, std::memory_order_seq_cst);
  const ULONGLONG start = GetTickCount64();
  for (unsigned i = 0; !HeapGateEmpty(); ++i) {
    if (GetTickCount64() - start >= kHeapGateDrainMs) {
      g_heap_gate_closed.store(0, std::memory_order_seq_cst);
      return false;
    }
    if (i < 64) SwitchToThread();
    else Sleep(1);
  }
  return true;
}

void OpenHeapGate() { g_heap_gate_closed.store(0, std::memory_order_seq_cst); }

// In the child: none of the parent's other threads exists, so none is inside
// or waiting; the forking thread keeps only its own count (a heap call a
// handler interrupted, left when the handler returns).
void ResetHeapGateInChild() {
  for (size_t i = 0; i < kHeapGateSlots; ++i) {
    g_heap_gate_slots[i].inside.store(OwnHeapGateCount(i), std::memory_order_relaxed);
  }
  g_heap_gate_closed.store(0, std::memory_order_seq_cst);
}

int GESHER_SYSV GuestMappingForFork(int op) {
  if (op == 0) {
    if (!g_guest_mapping_mutex.try_lock()) return 0;
    if (!CloseHeapGate()) {
      g_guest_mapping_mutex.unlock();
      return 0;
    }
    return 1;
  }
  if (op == 1) {
    OpenHeapGate();
    g_guest_mapping_mutex.unlock();
  } else {
    ResetHeapGateInChild();
    new (&g_guest_mapping_mutex) std::mutex();  // the parent's waiters are not the child's
  }
  return 1;
}

// The guest's malloc family: the shim's functions inside the heap gate.
void* g_malloc = nullptr;
void* g_free = nullptr;
void* g_calloc = nullptr;
void* g_realloc = nullptr;
void* g_reallocarray = nullptr;
void* g_posix_memalign = nullptr;
void* g_memalign = nullptr;
void* g_aligned_alloc = nullptr;

void* GESHER_SYSV GuestMalloc(size_t n) {
  GuestHeapCall call;
  return reinterpret_cast<void*(GESHER_SYSV*)(size_t)>(g_malloc)(n);
}
void GESHER_SYSV GuestFree(void* p) {
  if (p == nullptr) return;  // touches no heap
  GuestHeapCall call;
  reinterpret_cast<void(GESHER_SYSV*)(void*)>(g_free)(p);
}
void* GESHER_SYSV GuestCalloc(size_t n, size_t m) {
  GuestHeapCall call;
  return reinterpret_cast<void*(GESHER_SYSV*)(size_t, size_t)>(g_calloc)(n, m);
}
void* GESHER_SYSV GuestRealloc(void* p, size_t n) {
  GuestHeapCall call;
  return reinterpret_cast<void*(GESHER_SYSV*)(void*, size_t)>(g_realloc)(p, n);
}
void* GESHER_SYSV GuestReallocarray(void* p, size_t count, size_t size) {
  GuestHeapCall call;
  return reinterpret_cast<void*(GESHER_SYSV*)(void*, size_t, size_t)>(g_reallocarray)(p, count, size);
}
int GESHER_SYSV GuestPosixMemalign(void** out, size_t align, size_t size) {
  GuestHeapCall call;
  return reinterpret_cast<int(GESHER_SYSV*)(void**, size_t, size_t)>(g_posix_memalign)(out, align, size);
}
void* GESHER_SYSV GuestMemalign(size_t align, size_t size) {
  GuestHeapCall call;
  return reinterpret_cast<void*(GESHER_SYSV*)(size_t, size_t)>(g_memalign)(align, size);
}
void* GESHER_SYSV GuestAlignedAlloc(size_t align, size_t size) {
  GuestHeapCall call;
  return reinterpret_cast<void*(GESHER_SYSV*)(size_t, size_t)>(g_aligned_alloc)(align, size);
}

using GuestMappingLock = std::lock_guard<std::mutex>;

int GESHER_SYSV GuestMprotect(void* addr, size_t len, int prot) {
  int host_prot = GuestProt(prot);
  if (InTranslatorCode(addr, len)) host_prot = kProtRead | kProtWrite;
  GuestMappingLock lock(g_guest_mapping_mutex);
  int r = reinterpret_cast<int(GESHER_SYSV*)(void*, size_t, int)>(g_mprotect)(addr, len,
                                                                              host_prot);
  // A conservative choice, not a Linux guarantee: arm64 Linux syncs the
  // instruction cache only for a page it has not seen executable yet, and a
  // program that rewrites code that already ran must use IC IVAU. Packers'
  // inline hooks (mprotect RWX, write, mprotect R-X) often rely on the page
  // change alone, so the translations of pages that were writable or not
  // executable before this call are dropped; a range that stays R-X keeps them.
  if (r == 0) GuestProtectionChanged(addr, len, (prot & kProtExec) != 0,
                                     (prot & kProtWrite) != 0, false);
  if (r == 0 && (prot & kProtExec) != 0) AddGuestCode(addr, len);
  // Without PROT_EXEC the pages are data: a call there is SIGSEGV on a
  // device, not a run of what was translated while they were executable.
  // (The translator's own pages stay guest code: GuestCodeUnmapped.)
  if (r == 0 && (prot & kProtExec) == 0) GuestCodeUnmapped(addr, len);
  return r;
}

void* GESHER_SYSV GuestMmap(void* addr, size_t len, int prot, int flags, int fd, int64_t off) {
  GuestMappingLock lock(g_guest_mapping_mutex);
  void* p = reinterpret_cast<void*(GESHER_SYSV*)(void*, size_t, int, int, int, int64_t)>(g_mmap)(
      addr, len, GuestProt(prot), flags, fd, off);
  if (p == reinterpret_cast<void*>(-1)) return p;
  // New contents: an executable mapping may reuse an address (MAP_FIXED, or
  // one an unmapped library or JIT buffer had) whose old code was translated.
  GuestProtectionChanged(p, len, (prot & kProtExec) != 0, (prot & kProtWrite) != 0, true);
  // A mapping that is not executable replaces whatever code was there (a
  // MAP_FIXED over a JIT buffer or a library's text): data until an mprotect.
  if ((prot & kProtExec) != 0) AddGuestCode(p, len);
  else GuestCodeUnmapped(p, len);
  return p;
}

// The pages are gone: no longer guest code, and no translation of them stays
// for whatever is mapped at their addresses next.
int GESHER_SYSV GuestMunmap(void* addr, size_t len) {
  GuestMappingLock lock(g_guest_mapping_mutex);
  int r = reinterpret_cast<int(GESHER_SYSV*)(void*, size_t)>(g_munmap)(addr, len);
  if (r == 0) GuestCodeUnmapped(addr, len);
  return r;
}

// mremap gives both ranges new contents (a move copies the source, which is
// unmapped or, with MREMAP_DONTUNMAP, reads back as zeros): a translation of
// either is stale, and neither keeps the guest's last protection record. A
// guest may move a buffer of new code over pages that ran older code and then
// make it R-X. Shrinking in place unmaps the tail.
constexpr int kMremapFixed = 2;
constexpr int kMremapDontUnmap = 4;
void* g_mremap = nullptr;

void* GESHER_SYSV GuestMremap(void* addr, size_t old_size, size_t new_size, int flags,
                              void* target) {
  GuestMappingLock lock(g_guest_mapping_mutex);
  void* p = reinterpret_cast<void*(GESHER_SYSV*)(void*, size_t, size_t, int, void*)>(g_mremap)(
      addr, old_size, new_size, flags, (flags & kMremapFixed) != 0 ? target : nullptr);
  if (p == reinterpret_cast<void*>(-1)) return p;
  if (p == addr) {
    if (new_size < old_size) {
      GuestCodeUnmapped(static_cast<uint8_t*>(addr) + new_size, old_size - new_size);
    } else if (new_size > old_size && old_size != 0 &&
               InGuestCode(reinterpret_cast<uintptr_t>(addr))) {
      // An executable mapping grown in place: its new pages have its
      // protection, and whatever was translated at their addresses is gone.
      void* tail = static_cast<uint8_t*>(addr) + old_size;
      GuestProtectionChanged(tail, new_size - old_size, true, true, true);
      AddGuestCode(tail, new_size - old_size);
    }
    return p;
  }
  // An old size of 0 duplicates a shared mapping: the source stays.
  GuestMappingMoved(addr, old_size, p, new_size,
                    old_size != 0 && (flags & kMremapDontUnmap) == 0);
  return p;
}

struct KernelTimespec {
  int64_t tv_sec;
  int64_t tv_nsec;
};
struct KernelSigsetArg {
  uint64_t mask;
  uint64_t size;
};
void* g_raw_ppoll = nullptr;
void* g_raw_pselect = nullptr;
void* g_sigprocmask = nullptr;

bool GuestWaitMask(const KernelTimespec* ts, const void* mask, uint64_t sigsetsize) {
  if (ts != nullptr && (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000)) {
    SetErrno(kEINVAL);
    return false;
  }
  if (mask == nullptr) return true;  // the kernel ignores size without a mask
  SetErrno(sigsetsize != 8 ? kEINVAL : kENOSYS);
  // The shim cannot yet replace the mask atomically with entering the wait.
  return false;
}

int64_t GuestPpoll(void* fds, uint32_t n, KernelTimespec* ts, const void* mask,
                    uint64_t sigsetsize) {
  if (!GuestWaitMask(ts, mask, sigsetsize)) return -1;
  if (g_raw_ppoll == nullptr) { SetErrno(kENOSYS); return -1; }
  return reinterpret_cast<int(GESHER_SYSV*)(void*, uint32_t, KernelTimespec*)>(g_raw_ppoll)(
      fds, n, ts);
}

int64_t GuestPselect6(int nfds, void* r, void* w, void* e, KernelTimespec* ts,
                      const KernelSigsetArg* arg) {
  const void* mask = arg != nullptr ? reinterpret_cast<const void*>(arg->mask) : nullptr;
  const uint64_t sigsetsize = arg != nullptr ? arg->size : 0;
  if (!GuestWaitMask(ts, mask, sigsetsize)) return -1;
  if (g_raw_pselect == nullptr) { SetErrno(kENOSYS); return -1; }
  return reinterpret_cast<int(GESHER_SYSV*)(int, void*, void*, void*, KernelTimespec*)>(
      g_raw_pselect)(nfds, r, w, e, ts);
}

int64_t GuestRtSigprocmask(int how, const void* in, void* out, uint64_t sigsetsize) {
  if (sigsetsize != 8) { SetErrno(kEINVAL); return -1; }
  if (g_sigprocmask == nullptr) { SetErrno(kENOSYS); return -1; }
  return reinterpret_cast<int(GESHER_SYSV*)(int, const void*, void*)>(g_sigprocmask)(how, in, out);
}

struct KernelSigaction {
  uint64_t handler;
  uint64_t flags;
  uint64_t restorer;
  uint64_t mask;
};
struct ShimSigaction {
  int32_t flags;
  int32_t pad;
  uint64_t handler;
  uint64_t mask;
  uint64_t restorer;
};
void* g_sigaction = nullptr;

int64_t GuestRtSigaction(int sig, const KernelSigaction* in, KernelSigaction* out,
                         uint64_t sigsetsize) {
  if (sigsetsize != 8) {
    SetErrno(kEINVAL);
    return -1;
  }
  ShimSigaction act{}, old{};
  if (in != nullptr) {
    act.flags = static_cast<int32_t>(in->flags);
    act.handler = in->handler;
    act.mask = in->mask;
    act.restorer = in->restorer;
  }
  int r = reinterpret_cast<int(GESHER_SYSV*)(int, const ShimSigaction*, ShimSigaction*)>(g_sigaction)(
      sig, in != nullptr ? &act : nullptr, out != nullptr ? &old : nullptr);
  if (r != 0) return -1;
  if (out != nullptr) {
    out->handler = old.handler;
    out->flags = static_cast<uint32_t>(old.flags);
    out->restorer = old.restorer;
    out->mask = old.mask;
  }
  return 0;
}

// libc-style result: -1 with errno set on failure.
int64_t DoSyscall(uint64_t nr, const int64_t a[6]) {
  switch (nr) {
    case 72:  // pselect6: sixth argument is {mask pointer, size}, not sigset_t*
      return GuestPselect6(static_cast<int>(a[0]), reinterpret_cast<void*>(a[1]),
                            reinterpret_cast<void*>(a[2]), reinterpret_cast<void*>(a[3]),
                            reinterpret_cast<KernelTimespec*>(a[4]),
                            reinterpret_cast<const KernelSigsetArg*>(a[5]));
    case 73:  // ppoll: kernel nfds is unsigned int, timeout is in/out
      return GuestPpoll(reinterpret_cast<void*>(a[0]), static_cast<uint32_t>(a[1]),
                        reinterpret_cast<KernelTimespec*>(a[2]), reinterpret_cast<const void*>(a[3]),
                        static_cast<uint64_t>(a[4]));
    case 135:  // rt_sigprocmask: size is required even when just reading the mask
      return GuestRtSigprocmask(static_cast<int>(a[0]), reinterpret_cast<const void*>(a[1]),
                                reinterpret_cast<void*>(a[2]), static_cast<uint64_t>(a[3]));
    case 98:   // futex -> the shim's syscall(SYS_futex = 202)
    case 178:  // gettid -> SYS_gettid = 186
      if (g_host_syscall == nullptr) break;
      return reinterpret_cast<int64_t(GESHER_SYSV*)(int64_t, int64_t, int64_t, int64_t, int64_t,
                                                     int64_t, int64_t)>(g_host_syscall)(
          nr == 98 ? 202 : 186, a[0], a[1], a[2], a[3], a[4], a[5]);
    case 99:   // set_robust_list -> SYS_set_robust_list = 273
    case 100:  // get_robust_list -> SYS_get_robust_list = 274
      if (g_host_syscall == nullptr) break;
      return reinterpret_cast<int64_t(GESHER_SYSV*)(int64_t, int64_t, int64_t, int64_t, int64_t,
                                                     int64_t, int64_t)>(g_host_syscall)(
          nr == 99 ? 273 : 274, a[0], a[1], a[2], a[3], a[4], a[5]);
    case 80:  // fstat
      return GuestFstat(static_cast<int>(a[0]), reinterpret_cast<A64Stat*>(a[1]));
    case 79:  // newfstatat
      return GuestFstatat(static_cast<int>(a[0]), reinterpret_cast<const char*>(a[1]),
                          reinterpret_cast<A64Stat*>(a[2]), static_cast<int>(a[3]));
    case 21:  // epoll_ctl
      return GuestEpollCtl(static_cast<int>(a[0]), static_cast<int>(a[1]), static_cast<int>(a[2]),
                           reinterpret_cast<A64EpollEvent*>(a[3]));
    case 22:  // epoll_pwait
      return GuestEpollPwait(static_cast<int>(a[0]), reinterpret_cast<A64EpollEvent*>(a[1]),
                             static_cast<int>(a[2]), static_cast<int>(a[3]),
                             reinterpret_cast<const void*>(a[4]));
    case 56:  // openat
      if (g_openat == nullptr) break;
      return GuestOpenat(static_cast<int>(a[0]), reinterpret_cast<const char*>(a[1]),
                         static_cast<int>(a[2]), static_cast<int>(a[3]));
    case 25:  // fcntl
      if (g_fcntl == nullptr) break;
      return GuestFcntl(static_cast<int>(a[0]), static_cast<int>(a[1]), a[2]);
    case 226:  // mprotect
      if (g_mprotect == nullptr) break;
      return GuestMprotect(reinterpret_cast<void*>(a[0]), static_cast<size_t>(a[1]),
                           static_cast<int>(a[2]));
    case 215:  // munmap
      if (g_munmap == nullptr) break;
      return GuestMunmap(reinterpret_cast<void*>(a[0]), static_cast<size_t>(a[1]));
    case 216:  // mremap
      if (g_mremap == nullptr) break;
      return reinterpret_cast<int64_t>(GuestMremap(reinterpret_cast<void*>(a[0]),
                                                   static_cast<size_t>(a[1]),
                                                   static_cast<size_t>(a[2]),
                                                   static_cast<int>(a[3]),
                                                   reinterpret_cast<void*>(a[4])));
    case 222:  // mmap
      if (g_mmap == nullptr) break;
      return reinterpret_cast<int64_t>(GuestMmap(reinterpret_cast<void*>(a[0]),
                                                 static_cast<size_t>(a[1]), static_cast<int>(a[2]),
                                                 static_cast<int>(a[3]), static_cast<int>(a[4]),
                                                 a[5]));
    case 134:  // rt_sigaction(sig, act, oact, sigsetsize): the kernel's
               // struct (handler, flags, restorer, mask), bionic's LP64 one
               // (flags, handler, mask, restorer) in the shim.
      if (g_sigaction == nullptr) break;
      return GuestRtSigaction(static_cast<int>(a[0]), reinterpret_cast<const KernelSigaction*>(a[1]),
                              reinterpret_cast<KernelSigaction*>(a[2]), static_cast<uint64_t>(a[3]));
    case 220: {  // clone (syscall(2): the child goes on in the caller's frame)
      const uint64_t args[6] = {static_cast<uint64_t>(a[0]), static_cast<uint64_t>(a[1]),
                                static_cast<uint64_t>(a[2]), static_cast<uint64_t>(a[3]),
                                static_cast<uint64_t>(a[4]), static_cast<uint64_t>(a[5])};
      const int64_t r = GuestClone(args);
      if (r >= 0) return r;
      SetErrno(static_cast<int>(-r));
      return -1;
    }
    case 93:  // exit (the calling thread)
      return GuestRawExit(a[0]);
    case 168:  // getcpu(cpu, node, cache)
      if (a[0] != 0) *reinterpret_cast<uint32_t*>(a[0]) = 0;
      if (a[1] != 0) *reinterpret_cast<uint32_t*>(a[1]) = 0;
      return 0;
    default: {
      auto it = g_syscalls.find(static_cast<uint32_t>(nr));
      if (it == g_syscalls.end() || it->second.first == nullptr) break;
      int64_t r = reinterpret_cast<HostFn6>(it->second.first)(a[0], a[1], a[2], a[3], a[4], a[5]);
      if (it->second.second == 'i') return static_cast<int32_t>(r);
      if (it->second.second == 'e') {
        const int error = static_cast<int32_t>(r);
        if (error == 0) return 0;
        SetErrno(error);
        return -1;
      }
      if (it->second.second == 'p') return r == 0 ? -1 : static_cast<int64_t>(std::strlen(reinterpret_cast<const char*>(r)) + 1);
      return r;
    }
  }
  SetErrno(kENOSYS);
  return -1;
}

int64_t GESHER_SYSV GuestSyscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3,
                                 int64_t a4, int64_t a5) {
  int64_t a[6] = {a0, a1, a2, a3, a4, a5};
  return DoSyscall(static_cast<uint64_t>(nr), a);
}

// --- dlsym --------------------------------------------------------------------------
// The shim's dlopen/dlsym serve the guest too: the platform's libraries
// (libEGL.so, libOpenSLES.so, ...) by name or /system/lib64 path, and its own
// symbols behind a library's handle or RTLD_DEFAULT (compat/bionic,
// ADR 0057). Only the names this file defines differently for the guest are
// answered here first. A libc function comes back as its entry in the arm64
// libc.so image (compat/arm64/arm64_libc.h), as arm64 code finds it on a
// device and as the image's symbol table and the code's own relocations give
// it, so an inline hook placed there sees calls made through any of them.
// Other host function pointers the shim returns are called by the guest
// directly (the translator's host-pointer path).
void* g_dlsym = nullptr;

void* LibcThunk(const char* name) {
  std::string reserved = "__gesher_arm64_libc:";
  reserved += name;
  return Host(reserved.c_str());
}

void* GESHER_SYSV GuestDlsym(void* handle, const char* name) {
  if (name == nullptr) return nullptr;
  if (void* g = GuestSymbol(name)) {
    void* thunk = LibcThunk(name);
    return thunk != nullptr ? thunk : g;
  }
  void* p = g_dlsym != nullptr
                ? reinterpret_cast<void*(GESHER_SYSV*)(void*, const char*)>(g_dlsym)(handle, name)
                : nullptr;
  // The shim's own function (not one a loaded library defines): libc's entry.
  // A name libc has is the shim's, so Host() answers it without a search.
  if (p != nullptr) {
    void* thunk = LibcThunk(name);
    if (thunk != nullptr && p == Host(name)) return thunk;
  }
  return p;
}

// --- setjmp / longjmp (guest code) -------------------------------------------------
// Use the same Bionic provider as sigprocmask and signal delivery. A private
// translator mask would diverge from ordinary guest calls.
using JumpMaskFunction = int(GESHER_SYSV*)(int, const uint64_t*, uint64_t*);
JumpMaskFunction g_jump_sigprocmask = nullptr;
using JumpAbortFunction = void(GESHER_SYSV*)();
JumpAbortFunction g_jump_abort = nullptr;

[[noreturn]] void JumpAbort() {
  // Preserve the shared Bionic abort path, including a guest SIGABRT handler.
  if (g_jump_abort != nullptr) g_jump_abort();
  std::abort();  // Incomplete standalone host, or a broken returning provider.
}

// Bionic's __bionic_setjmp_cookie_get takes the flag as a signed long and
// reports it with %ld, so sigsetjmp(env, -1) reports -1.
[[noreturn]] void GESHER_SYSV JumpInvalidFlag(int64_t flag) {
  std::fprintf(stderr, "gesher arm64: unexpected sigflag value: %lld\n",
               static_cast<long long>(flag));
  JumpAbort();
}

// Bionic's __bionic_setjmp_checksum_mismatch: a corrupted jmp_buf aborts
// before longjmp changes the mask or any register.
[[noreturn]] void GESHER_SYSV JumpChecksumMismatch() {
  std::fputs("gesher arm64: setjmp checksum mismatch\n", stderr);
  JumpAbort();
}

int GESHER_SYSV JumpSigprocmask(int how, const uint64_t* set, uint64_t* old) {
  // The normal runtime always supplies this core libc entry. Standalone DLL
  // fixtures may omit it; a mask-saving jump must not report success in an
  // incomplete host. _setjmp/sigsetjmp(..., 0) do not need the provider.
  if (g_jump_sigprocmask == nullptr) {
    std::fputs("gesher arm64: setjmp signal-mask provider unavailable\n", stderr);
    JumpAbort();
  }
  int rc = g_jump_sigprocmask(how, set, old);
  if (rc != 0) {
    std::fprintf(stderr, "gesher arm64: setjmp signal-mask provider failed: sigprocmask(%d) returned %d\n",
                 how, rc);
    JumpAbort();
  }
  return 0;
}

// --- the floating-point environment ------------------------------------------------
// Rounding uses the actual per-thread FPCR, including direct guest MSR.
// Sticky exception flags and environment snapshots use the actual FPSR.
// The pinned ARM LP64 environment is two 32-bit registers, unlike x86 fenv_t.
int GESHER_SYSV FeSetround(int mode) {
  if (mode < 0 || mode > 3) return -1;
  uint32_t fpcr = GuestFpcr();
  uint32_t next = (fpcr & ~(UINT32_C(3) << 22)) | (static_cast<uint32_t>(mode) << 22);
  if (next != fpcr) SetGuestFpcr(next);
  return 0;
}
int GESHER_SYSV FeGetround() { return (GuestFpcr() >> 22) & 3; }
int GESHER_SYSV FeZero() { return 0; }
constexpr uint32_t kArmFeAll = 0x9f;  // Includes Android ARM FE_DENORMAL (0x80).
int GESHER_SYSV FeTestexcept(int excepts) {
  return GuestFpsr() & (static_cast<uint32_t>(excepts) & kArmFeAll);
}
int GESHER_SYSV FeClearexcept(int excepts) {
  SetGuestFpsr(GuestFpsr() & ~(static_cast<uint32_t>(excepts) & kArmFeAll));
  return 0;
}
struct ArmFenv { uint32_t control; uint32_t status; };
static_assert(sizeof(ArmFenv) == 8);
const ArmFenv kArmDefaultEnv = {0, 0};
int GESHER_SYSV FeGetenv(ArmFenv* env) {
  env->control = GuestFpcr();
  env->status = GuestFpsr();
  return 0;
}
int GESHER_SYSV FeSetenv(const ArmFenv* env) {
  if (env->control != GuestFpcr()) SetGuestFpcr(env->control);
  SetGuestFpsr(env->status);
  return 0;
}
int GESHER_SYSV FeHoldexcept(ArmFenv* env) {
  FeGetenv(env);
  SetGuestFpsr(GuestFpsr() & ~kArmFeAll);
  return 0;
}
int GESHER_SYSV FeUpdateenv(const ArmFenv* env) {
  uint32_t excepts = GuestFpsr() & kArmFeAll;
  FeSetenv(env);
  SetGuestFpsr(GuestFpsr() | excepts);
  return 0;
}
int GESHER_SYSV FeGetexceptflag(uint32_t* flag, int excepts) {
  *flag = GuestFpsr() & (static_cast<uint32_t>(excepts) & kArmFeAll);
  return 0;
}
int GESHER_SYSV FeSetexceptflag(const uint32_t* flag, int excepts) {
  uint32_t mask = static_cast<uint32_t>(excepts) & kArmFeAll;
  SetGuestFpsr((GuestFpsr() & ~mask) | (*flag & mask));
  return 0;
}
int GESHER_SYSV FeRaiseexcept(int excepts) {
  uint32_t flag = static_cast<uint32_t>(excepts);
  return FeSetexceptflag(&flag, excepts);
}

// The shim represents Android LP64 long double as a 128-bit vector returned
// in XMM0; the Windows C++ long double type has a different representation.
typedef int32_t QuadResult __attribute__((vector_size(16)));
using StrtoldFn = QuadResult(GESHER_SYSV*)(const char*, char**);
using StrtoldLFn = QuadResult(GESHER_SYSV*)(const char*, char**, void*);
using WcstoldFn = QuadResult(GESHER_SYSV*)(const uint32_t*, uint32_t**);
using WcstoldLFn = QuadResult(GESHER_SYSV*)(const uint32_t*, uint32_t**, void*);
StrtoldFn g_strtold = nullptr;
StrtoldLFn g_strtold_l = nullptr;
WcstoldFn g_wcstold = nullptr;
WcstoldLFn g_wcstold_l = nullptr;

template <typename Fn, typename... Args>
QuadResult ParseWithGuestFenv(Fn fn, Args... args) {
  NumericFenvScope numeric_fenv{GuestFpcr()};
  const QuadResult result = fn(args...);
  // Keep every prior guest status bit, including IDC and QC. Copy exceptions
  // actually raised by the conversion, not flags inferred from its result:
  // Bionic's gdtoa does not raise IEEE flags for every rounded value.
  SetGuestFpsr(GuestFpsr() | numeric_fenv.RaisedArmExceptions());
  return result;
}

QuadResult GESHER_SYSV GuestStrtold(const char* text, char** end) {
  return ParseWithGuestFenv(g_strtold, text, end);
}
QuadResult GESHER_SYSV GuestStrtoldL(const char* text, char** end, void* locale) {
  return ParseWithGuestFenv(g_strtold_l, text, end, locale);
}
QuadResult GESHER_SYSV GuestWcstold(const uint32_t* text, uint32_t** end) {
  return ParseWithGuestFenv(g_wcstold, text, end);
}
QuadResult GESHER_SYSV GuestWcstoldL(const uint32_t* text, uint32_t** end, void* locale) {
  return ParseWithGuestFenv(g_wcstold_l, text, end, locale);
}

struct Fallback {
  const char* name;
  void* fn;
};
#define FB(n, f) {n, reinterpret_cast<void*>(&f)}
const Fallback kFenv[] = {
    FB("fesetround", FeSetround),   FB("fegetround", FeGetround),
    FB("fetestexcept", FeTestexcept), FB("feclearexcept", FeClearexcept),
    FB("feraiseexcept", FeRaiseexcept), FB("fegetenv", FeGetenv),
    FB("fesetenv", FeSetenv),       FB("feholdexcept", FeHoldexcept),
    FB("feupdateenv", FeUpdateenv), FB("fegetexceptflag", FeGetexceptflag),
    FB("fesetexceptflag", FeSetexceptflag), FB("fegetexcept", FeZero),
};
#undef FB

struct VaFn {
  const char* name;
  int index;
};
const VaFn kVaFunctions[] = {
    {"vprintf", 1},          {"vfprintf", 2},         {"vsprintf", 2},
    {"vsnprintf", 3},        {"vdprintf", 2},         {"vasprintf", 2},
    {"__vsprintf_chk", 4},   {"__vsnprintf_chk", 5},  {"vsscanf", 2},
    {"vfscanf", 2},          {"vscanf", 1},           {"vswprintf", 3},
    {"vsyslog", 2},          {"__android_log_vprint", 3},
    {"__android_log_buf_vprint", 4},                  {"__android_log_vassert", 3},
    {"vwprintf", 1},         {"vfwprintf", 2},        {"gzvprintf", 2},
};

// printf-like functions and the va_list forms the shim exports for them. The
// guest's variable arguments are read where AAPCS64 put them (X registers, V
// registers, stack), not from a System V layout the registers and stack were
// copied into: there the ninth floating-point argument would be read from the
// slot of the seventh integer one, a long double would have lost its high
// half, and only the first stack words would be there at all.
struct VariadicFn {
  const char* name;
  const char* va_name;
  int fixed;  // named arguments, all integers or pointers
};
constexpr VariadicFn kVariadicFunctions[] = {
    {"printf", "vprintf", 1},
    {"fprintf", "vfprintf", 2},
    {"sprintf", "vsprintf", 2},
    {"snprintf", "vsnprintf", 3},
    {"dprintf", "vdprintf", 2},
    {"asprintf", "vasprintf", 2},
    {"__sprintf_chk", "__vsprintf_chk", 4},
    {"__snprintf_chk", "__vsnprintf_chk", 5},
    {"wprintf", "vwprintf", 1},
    {"fwprintf", "vfwprintf", 2},
    {"swprintf", "vswprintf", 3},
    {"syslog", "vsyslog", 2},
    {"__android_log_print", "__android_log_vprint", 3},
    {"__android_log_buf_print", "__android_log_buf_vprint", 4},
    {"__android_log_assert", "__android_log_vassert", 3},
    {"gzprintf", "gzvprintf", 2},
};
// The va_list is the argument after the named ones and must be in one of the
// six System V integer registers: a row that could not be registered is a
// build error here, not a function silently left on the generic call.
constexpr bool VariadicRowsFit() {
  for (const VariadicFn& v : kVariadicFunctions) {
    if (v.fixed < 0 || v.fixed >= 6) return false;
  }
  return true;
}
static_assert(VariadicRowsFit(), "a printf-like function has too many named arguments");

void Override(const char* name, void* host_wrapper) {
  if (host_wrapper != nullptr) g_overrides[name] = BindHost(host_wrapper, -1);
}

// A mismatched host must not silently route an ARM64 call to the x86 model.
int64_t GESHER_SYSV MissingArm64DnsBridge(int64_t, int64_t, int64_t,
                                           int64_t, int64_t, int64_t) {
  SetErrno(38);  // Android ENOSYS
  return -1;
}

}  // namespace

void* GuestSymbol(const char* name) {
  auto it = g_overrides.find(name);
  return it == g_overrides.end() ? nullptr : it->second;
}

int64_t GuestRawSyscall(uint64_t nr, const uint64_t args[6]) {
  if (nr == 220) return GuestClone(args);  // clone: raw result already
  int64_t a[6];
  for (int i = 0; i < 6; ++i) a[i] = static_cast<int64_t>(args[i]);
  // Only the named syscall() wrapper publishes an errno value to guest libc.
  int* e = HostErrno();
  int saved_errno = 0;
  if (e != nullptr) {
    saved_errno = *e;
    *e = 0;
  }
  const int64_t result = DoSyscall(nr, a);
  const int error = (e != nullptr && *e != 0) ? *e : kEFAULT;
  if (e != nullptr) *e = saved_errno;
  return result == -1 ? -error : result;
}

bool InitGuestLibc() {
  for (const VaFn& v : kVaFunctions) AddVaListFunction(Host(v.name), v.index);

  // A function the shim has no va_list form for keeps the generic call.
  for (const VariadicFn& v : kVariadicFunctions) {
    AddVariadicFunction(Host(v.name), Host(v.va_name), v.fixed);
  }
  AddPointerVariadicFunction(Host("sscanf"), Host("vsscanf"), 2);
  AddPointerVariadicFunction(Host("fscanf"), Host("vfscanf"), 2);
  AddPointerVariadicFunction(Host("scanf"), Host("vscanf"), 1);
  // execl/execlp/execle: argv as variadic pointers (and execle's envp after
  // the null), read by the shim's va_list forms.
  AddPointerVariadicFunction(Host("execl"), Host("__gesher_vexecl"), 2);
  AddPointerVariadicFunction(Host("execlp"), Host("__gesher_vexeclp"), 2);
  AddPointerVariadicFunction(Host("execle"), Host("__gesher_vexecle"), 2);

  for (const char* name : {"ns_name_ntop", "ns_name_uncompress", "dn_expand"}) {
    std::string entry = std::string("__gesher_arm64_") + name;
    void* bridge = Host(entry.c_str());
    Override(name, bridge ? bridge : reinterpret_cast<void*>(&MissingArm64DnsBridge));
  }

  g_pthread_create = reinterpret_cast<ThreadCreate>(Host("pthread_create"));
  if (g_pthread_create) Override("pthread_create", reinterpret_cast<void*>(&GuestPthreadCreate));
  if (void* getattr = Host("__gesher_arm64_pthread_getattr_np"))
    Override("pthread_getattr_np", getattr);

  g_localeconv = Host("localeconv");
  if (g_localeconv) Override("localeconv", reinterpret_cast<void*>(&GuestLocaleconv));

  g_stat = Host("stat");
  g_lstat = Host("lstat");
  g_fstat = Host("fstat");
  g_fstatat = Host("fstatat");
  if (g_stat) Override("stat", reinterpret_cast<void*>(&GuestStat)), Override("stat64", reinterpret_cast<void*>(&GuestStat));
  if (g_lstat) Override("lstat", reinterpret_cast<void*>(&GuestLstat)), Override("lstat64", reinterpret_cast<void*>(&GuestLstat));
  if (g_fstat) Override("fstat", reinterpret_cast<void*>(&GuestFstat)), Override("fstat64", reinterpret_cast<void*>(&GuestFstat));
  if (g_fstatat) Override("fstatat", reinterpret_cast<void*>(&GuestFstatat)), Override("fstatat64", reinterpret_cast<void*>(&GuestFstatat));

  g_ftw = Host("ftw");
  g_nftw = Host("nftw");
  if (g_ftw) for (const char* name : {"ftw", "ftw64"}) Override(name, reinterpret_cast<void*>(&GuestFtw));
  if (g_nftw) for (const char* name : {"nftw", "nftw64"}) Override(name, reinterpret_cast<void*>(&GuestNftw));

  // AAPCS64's >16-byte callback aggregate is indirect; generic scalar
  // translation cannot feed System V's by-value stack argument.
  if (void* codec_callback = Host("__gesher_AMediaCodec_setAsyncNotifyCallback")) {
    Override("AMediaCodec_setAsyncNotifyCallback", codec_callback);
  }

  g_epoll_ctl = Host("epoll_ctl");
  g_epoll_wait = Host("epoll_wait");
  g_epoll_pwait = Host("epoll_pwait");
  if (g_epoll_ctl) Override("epoll_ctl", reinterpret_cast<void*>(&GuestEpollCtl));
  if (g_epoll_wait || g_epoll_pwait) {
    Override("epoll_wait", reinterpret_cast<void*>(&GuestEpollWait));
    Override("epoll_pwait", reinterpret_cast<void*>(&GuestEpollPwait));
    Override("epoll_pwait64", reinterpret_cast<void*>(&GuestEpollPwait));
  }

  g_getauxval = Host("getauxval");
  g_wcwidth = reinterpret_cast<WidthFn>(Host("wcwidth"));
  if (g_wcwidth != nullptr) {
    Override("wcwidth", reinterpret_cast<void*>(&GuestWcwidth));
    Override("wcswidth", reinterpret_cast<void*>(&GuestWcswidth));
  }
  Override("getauxval", reinterpret_cast<void*>(&GuestGetauxval));

  g_mprotect = Host("mprotect");
  g_mmap = Host("mmap");
  g_munmap = Host("munmap");
  if (g_mprotect) Override("mprotect", reinterpret_cast<void*>(&GuestMprotect));
  if (g_munmap) Override("munmap", reinterpret_cast<void*>(&GuestMunmap));
  g_mremap = Host("mremap");
  if (g_mremap) Override("mremap", reinterpret_cast<void*>(&GuestMremap));
  if (g_mmap) {
    Override("mmap", reinterpret_cast<void*>(&GuestMmap));
    Override("mmap64", reinterpret_cast<void*>(&GuestMmap));
  }

  if (void* writes = Host("__gesher_ptrace_code_writes")) {
    SetExternalCodeWrites(reinterpret_cast<const void*(GESHER_SYSV*)()>(writes)());
    if (void* set_hook = Host("__gesher_ptrace_set_halt_hook")) {
      reinterpret_cast<void(GESHER_SYSV*)(void(GESHER_SYSV*)())>(set_hook)(&HaltForExternalWrites);
    }
  }

  g_host_syscall = Host("syscall");
  for (const SyscallMap& s : kSyscalls) g_syscalls[s.nr] = {Host(s.fn), s.ret};
  Override("syscall", reinterpret_cast<void*>(&GuestSyscall));

  g_open = Host("open");
  g_openat = Host("openat");
  g_fcntl = Host("fcntl");
  g_shim_fork = reinterpret_cast<ShimFork>(Host("__gesher_fork"));
  g_exit_thread = Host("__gesher_exit_thread");
  g_signal_exit_code = reinterpret_cast<unsigned(GESHER_SYSV*)(int)>(Host("__gesher_signal_exit_code"));
  for (const char* n : {"fork", "vfork"}) Override(n, reinterpret_cast<void*>(&GuestFork));
  Override("_Fork", reinterpret_cast<void*>(&GuestUnderscoreFork));
  // The malloc family inside the heap gate a fork closes (GuestMappingForFork).
  struct HeapFunction {
    const char* name;
    void** host;
    void* wrapper;
  };
  const HeapFunction heap_functions[] = {
      {"malloc", &g_malloc, reinterpret_cast<void*>(&GuestMalloc)},
      {"free", &g_free, reinterpret_cast<void*>(&GuestFree)},
      {"calloc", &g_calloc, reinterpret_cast<void*>(&GuestCalloc)},
      {"realloc", &g_realloc, reinterpret_cast<void*>(&GuestRealloc)},
      {"reallocarray", &g_reallocarray, reinterpret_cast<void*>(&GuestReallocarray)},
      {"posix_memalign", &g_posix_memalign, reinterpret_cast<void*>(&GuestPosixMemalign)},
      {"memalign", &g_memalign, reinterpret_cast<void*>(&GuestMemalign)},
      {"aligned_alloc", &g_aligned_alloc, reinterpret_cast<void*>(&GuestAlignedAlloc)},
  };
  for (const HeapFunction& f : heap_functions) {
    *f.host = Host(f.name);
    if (*f.host != nullptr) Override(f.name, f.wrapper);
  }
  g_sigaction = Host("sigaction");
  g_raw_ppoll = Host("__gesher_raw_ppoll");
  g_raw_pselect = Host("__gesher_raw_pselect");
  g_sigprocmask = Host("sigprocmask");

  g_spawn_addopen = Host("posix_spawn_file_actions_addopen");
  if (g_open) {
    for (const char* n : {"open", "open64", "__open_2"}) Override(n, reinterpret_cast<void*>(&GuestOpen));
  }
  if (g_openat) {
    for (const char* n : {"openat", "openat64", "__openat_2"}) Override(n, reinterpret_cast<void*>(&GuestOpenat));
  }
  if (g_fcntl) Override("fcntl", reinterpret_cast<void*>(&GuestFcntl));
  if (g_spawn_addopen) Override("posix_spawn_file_actions_addopen", reinterpret_cast<void*>(&GuestSpawnAddOpen));

  g_dlsym = Host("dlsym");
  if (g_dlsym) Override("dlsym", reinterpret_cast<void*>(&GuestDlsym));

  for (const Fallback& f : kFenv) Override(f.name, f.fn);
  g_strtold = reinterpret_cast<StrtoldFn>(Host("strtold"));
  g_strtold_l = reinterpret_cast<StrtoldLFn>(Host("strtold_l"));
  g_wcstold = reinterpret_cast<WcstoldFn>(Host("wcstold"));
  g_wcstold_l = reinterpret_cast<WcstoldLFn>(Host("wcstold_l"));
  if (g_strtold) Override("strtold", reinterpret_cast<void*>(&GuestStrtold));
  if (g_strtold_l) Override("strtold_l", reinterpret_cast<void*>(&GuestStrtoldL));
  if (g_wcstold) Override("wcstold", reinterpret_cast<void*>(&GuestWcstold));
  if (g_wcstold_l) Override("wcstold_l", reinterpret_cast<void*>(&GuestWcstoldL));
  // Data imports and dlsym must return the ARM object itself, never a callable
  // trampoline or the common host shim's different x86 environment layout.
  g_overrides["__fe_dfl_env"] = const_cast<ArmFenv*>(&kArmDefaultEnv);

  g_jump_sigprocmask = reinterpret_cast<JumpMaskFunction>(Host("sigprocmask"));
  g_jump_abort = reinterpret_cast<JumpAbortFunction>(Host("abort"));
  // The emitted jump code branches to these trampolines unconditionally, and
  // a missing jump override would fall back to the x64 host's incompatible
  // jmp_buf. Refuse to initialize rather than emit a branch to address 0.
  void* mask_entry = BindHost(reinterpret_cast<void*>(&JumpSigprocmask), -1);
  void* invalid_entry = BindHost(reinterpret_cast<void*>(&JumpInvalidFlag), -1);
  void* mismatch_entry = BindHost(reinterpret_cast<void*>(&JumpChecksumMismatch), -1);
  if (mask_entry == nullptr || invalid_entry == nullptr || mismatch_entry == nullptr) {
    std::fputs("gesher arm64: cannot bind the setjmp/longjmp host entries\n", stderr);
    return false;
  }
  uint64_t mask = reinterpret_cast<uint64_t>(mask_entry);
  uint64_t invalid_flag = reinterpret_cast<uint64_t>(invalid_entry);
  struct JumpEntry { const char* name; std::vector<uint32_t> code; };
  const JumpEntry jumps[] = {
    {"setjmp", jump::Save(mask, jump::SaveMask::Always, invalid_flag)},
    {"_setjmp", jump::Save(mask, jump::SaveMask::Never, invalid_flag)},
    {"sigsetjmp", jump::Save(mask, jump::SaveMask::Argument, invalid_flag)},
    {"longjmp", jump::Restore(mask, reinterpret_cast<uint64_t>(mismatch_entry))},
  };
  void* emitted[4] = {};
  for (size_t i = 0; i < 4; ++i) {
    emitted[i] = EmitGuestCode(jumps[i].code.data(), jumps[i].code.size());
    if (emitted[i] == nullptr) {
      std::fprintf(stderr, "gesher arm64: cannot emit guest code for %s\n", jumps[i].name);
      return false;
    }
  }
  for (size_t i = 0; i < 3; ++i) g_overrides[jumps[i].name] = emitted[i];
  for (const char* name : {"longjmp", "_longjmp", "siglongjmp"}) g_overrides[name] = emitted[3];

  // mallinfo returns an 80-byte struct in memory: AAPCS64 passes its address
  // in x8, System V as the hidden first argument (rdi), which the bridge fills
  // from x0. A guest stub moves x8 to x0 and goes on to the shim's mallinfo.
  if (void* mallinfo = Host("mallinfo")) {
    void* entry = BindHost(mallinfo, -1);
    if (entry == nullptr) {
      std::fputs("gesher arm64: cannot bind the mallinfo host entry\n", stderr);
      return false;
    }
    const uint64_t host = reinterpret_cast<uint64_t>(entry);
    const uint32_t stub[] = {
        0xAA0803E0u,  // mov x0, x8
        0x58000070u,  // ldr x16, the address below
        0xD61F0200u,  // br x16
        0xD503201Fu,  // nop (aligns the address)
        static_cast<uint32_t>(host), static_cast<uint32_t>(host >> 32),
    };
    void* code = EmitGuestCode(stub, sizeof(stub) / 4);
    if (code == nullptr) {
      std::fputs("gesher arm64: cannot emit guest code for mallinfo\n", stderr);
      return false;
    }
    g_overrides["mallinfo"] = code;
  }

  // nexttoward(f) and lroundl take their binary128 long double in a whole V
  // register, which the bridge carries (thunks.S): no entry of their own.
  return true;
}

}  // namespace gesher_arm64
