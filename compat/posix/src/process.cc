// gesher-base: what is left of Linux's process model on Windows (ADR 0045):
// the parent pid, signals to other processes, the uid, and resource limits.
//
// Signals between processes: every process linked with gesher-base keeps a
// mailbox, a named shared section `Local\gesher-signals-<pid>` with a pending
// mask, and a named event that a thread-pool wait watches. kill() on another
// pid sets the signal's bit and the event; the target then delivers it as a
// signal sent to itself (signal.cc: pending until sigwait, as ART's signal
// catcher takes SIGQUIT and SIGUSR1), except that one whose disposition is
// SIG_IGN, or SIG_DFL with a default action of ignoring it, is dropped, and
// SIGTERM, SIGINT and SIGHUP with SIG_DFL end it, as on Linux. Processes
// without a mailbox (not Gesher's) can be ended (signals whose default action
// ends a process) and stopped and continued (SIGSTOP, SIGCONT), not signalled
// otherwise. SIGKILL ends any process. A process ended by a signal exits with
// status 128 + the signal number.
#include <errno.h>
#include <io.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
#include <windows.h>
#include <psapi.h>
#include <gesher/robust_futex.h>
#include <shlobj.h>
#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <gesher/fork.h>
#include <gesher/ptrace_state.h>
#include <gesher/windows_process_identity.h>
#include <gesher/resource_limits.h>
#include <gesher/tid.h>

#include "internal.h"
#include "../../usb_storage/protected_runtime_client.h"
#include "../../usb_storage/protected_signal.h"

// Set by the bionic shim (compat/bionic/signal_bionic.cc) in processes that
// run loaded Android code: it gets each signal another process sends first
// and returns nonzero if it delivered it to the code's own handlers.
extern "C" {
int (*gesher_signal_hook)(int sig, int sender_pid) = nullptr;
int gesher_kill_other(pid_t pid, int sig);
}

namespace {

using Mailbox = gesher::usb_storage::ProtectedSignalMailbox;
static_assert(NSIG == 65);

LONG64 CreationTime(HANDLE process) {
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
  return static_cast<LONG64>((static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime);
}

// Makes `mailbox` the one of the process created at `created`: a stale
// mailbox (another owner) is emptied first.
void ClaimMailbox(Mailbox* mailbox, LONG64 created, bool forked) {
  if (InterlockedCompareExchange64(&mailbox->owner_created, 0, 0) != created) {
    InterlockedExchange64(&mailbox->pending, 0);
    InterlockedExchange(&mailbox->forked, 0);
    InterlockedExchange64(&mailbox->owner_created, created);
  }
  if (forked) InterlockedExchange(&mailbox->forked, 1);
}

std::wstring MailboxName(DWORD pid) { return L"Local\\gesher-signals-" + std::to_wstring(pid); }
std::wstring EventName(DWORD pid) { return L"Local\\gesher-signal-" + std::to_wstring(pid); }

Mailbox* g_mailbox = nullptr;
HANDLE g_mailbox_section = nullptr;
HANDLE g_mailbox_event = nullptr;
HANDLE g_mailbox_wait = nullptr;
bool g_protected_mailbox = false;
std::mutex g_mailbox_mutex;

bool DefaultIgnores(int sig) {
  return sig == SIGCHLD || sig == SIGCONT || sig == SIGURG || sig == SIGWINCH;
}

// The program an exec in this process started, which replaces it: signals sent
// here go there (gesher::SetExecForward).
std::atomic<DWORD> g_exec_forward{0};

void Deliver(int sig) {
  if (const DWORD target = g_exec_forward.load(std::memory_order_acquire)) {
    gesher_kill_other(static_cast<pid_t>(target), sig);
    return;
  }
  // The bionic shim takes the signals its loaded code handles (exec2 track,
  // ADR 0055): gesher_signal_hook below.
  if (gesher_signal_hook != nullptr &&
      gesher_signal_hook(sig, static_cast<int>(g_mailbox->senders[sig])) != 0) {
    return;
  }
  struct sigaction sa = {};
  gesher_sigaction_raw(sig, nullptr, &sa);
  if (sa.sa_handler == SIG_IGN) return;
  if (sa.sa_handler == SIG_DFL) {
    if (DefaultIgnores(sig)) return;
    if (sig == SIGTERM || sig == SIGINT || sig == SIGHUP) {
      gesher::RobustListProcessExit(gesher::SignalExitCode(sig));
      TerminateProcess(GetCurrentProcess(), gesher::SignalExitCode(sig));
    }
  }
  kill(getpid(), sig);
}

void CALLBACK OnSignal(void*, BOOLEAN) {
  LONG64 bits = InterlockedExchange64(&g_mailbox->pending, 0);
  for (int sig = 1; sig < NSIG; ++sig) {
    if ((bits >> (sig - 1)) & 1) Deliver(sig);
  }
}

// A forked child's mailbox has no thread pool to watch its event (the
// parent's pool does not exist in the clone): a thread of its own does.
DWORD WINAPI MailboxThread(void* event) {
  for (;;) {
    if (WaitForSingleObject(static_cast<HANDLE>(event), INFINITE) != WAIT_OBJECT_0) return 1;
    std::lock_guard<std::mutex> helper(gesher::ForkHelperLock());
    OnSignal(nullptr, FALSE);
  }
}

extern const bool g_fork_exit_codes;

bool OpenMailbox(bool thread_pool) {
  DWORD pid = GetCurrentProcessId();
  g_mailbox_section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      sizeof(Mailbox), MailboxName(pid).c_str());
  if (g_mailbox_section == nullptr) return false;
  auto* mailbox = static_cast<Mailbox*>(MapViewOfFile(g_mailbox_section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Mailbox)));
  g_mailbox_event = CreateEventW(nullptr, FALSE, FALSE, EventName(pid).c_str());
  if (mailbox == nullptr || g_mailbox_event == nullptr) return false;
  // A forked child's mailbox already exists (its parent made it for this
  // process, and may have posted signals to it): those are delivered as soon
  // as it is watched.
  ClaimMailbox(mailbox, CreationTime(GetCurrentProcess()), !thread_pool || g_fork_exit_codes);
  g_mailbox = mailbox;
  if (thread_pool) {
    return RegisterWaitForSingleObject(&g_mailbox_wait, g_mailbox_event, OnSignal, nullptr, INFINITE,
                                       WT_EXECUTEDEFAULT) != FALSE;
  }
  return gesher::StartHelperThread(MailboxThread, g_mailbox_event, 64 * 1024);  // the section and event stay open for the life of the process
}

// A process whose parent uses the forked child's exit codes (a program a
// forked child exec'd, which replaces it, or spawned): the parent decodes this
// process's status with them, so its death by a signal uses them too
// (gesher/fork.h). The parent's mailbox says so; nothing is passed in the
// program's environment.
const bool g_fork_exit_codes = [] {
  const pid_t parent = getppid();
  return parent > 1 && gesher::IsForkedChild(static_cast<DWORD>(parent));
}();

// The mailbox of this process, made at startup (posix.cmake keeps this file
// linked into every executable).
const bool g_mailbox_ready = OpenMailbox(true);

using NtProcessFn = LONG(NTAPI*)(HANDLE);

NtProcessFn NtFunction(const char* name) {
  return reinterpret_cast<NtProcessFn>(
      reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name)));
}

bool EndsByDefault(int sig) {
  return !DefaultIgnores(sig) && sig != SIGSTOP && sig != SIGTSTP;
}

}  // namespace

extern "C" {

// Anchors this file (-u in posix.cmake): the mailbox must exist in every process.
int gesher_signal_mailbox_anchor = 0;

// Native bootstrap calls the executable owner once, before running guest code.
// The authority made these unnamed objects for this exact process. A guest
// cannot replace the mailbox after bootstrap or opt an ordinary process in.
__declspec(dllexport) DWORD gesher_install_protected_signal_resources(HANDLE section, HANDLE event) {
  uint32_t uid = 0, gid = 0;
  if (!gesher::usb_storage::ProtectedRuntimeCredentials(&uid, &gid) || !section || !event) {
    return ERROR_ACCESS_DENIED;
  }
  std::lock_guard lock(g_mailbox_mutex);
  if (g_protected_mailbox) return ERROR_ALREADY_ASSIGNED;
  HANDLE owned_section = nullptr, owned_event = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), section, GetCurrentProcess(), &owned_section,
      FILE_MAP_READ | FILE_MAP_WRITE, FALSE, 0)) return GetLastError();
  if (!DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &owned_event,
      SYNCHRONIZE, FALSE, 0)) {
    const DWORD error = GetLastError();
    CloseHandle(owned_section);
    return error;
  }
  auto* view = static_cast<Mailbox*>(MapViewOfFile(owned_section,
      FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Mailbox)));
  if (!view) {
    const DWORD error = GetLastError();
    CloseHandle(owned_section);
    CloseHandle(owned_event);
    return error;
  }
  // Retire the ordinary named callback completely before changing its view.
  if (g_mailbox_wait && !UnregisterWaitEx(g_mailbox_wait, INVALID_HANDLE_VALUE)) {
    const DWORD error = GetLastError();
    UnmapViewOfFile(view);
    CloseHandle(owned_section);
    CloseHandle(owned_event);
    return error;
  }
  g_mailbox_wait = nullptr;
  if (g_mailbox) UnmapViewOfFile(g_mailbox);
  if (g_mailbox_section) CloseHandle(g_mailbox_section);
  if (g_mailbox_event) CloseHandle(g_mailbox_event);
  g_mailbox = view;
  g_mailbox_section = owned_section;
  g_mailbox_event = owned_event;
  g_protected_mailbox = true;
  if (gesher::InForkedChild()) {
    return gesher::StartHelperThread(MailboxThread, g_mailbox_event, 64 * 1024)
        ? ERROR_SUCCESS : GetLastError();
  }
  return RegisterWaitForSingleObject(&g_mailbox_wait, g_mailbox_event, OnSignal, nullptr,
      INFINITE, WT_EXECUTEDEFAULT) ? ERROR_SUCCESS : GetLastError();
}

// kill() of a pid other than this process's (signal.cc).
int gesher_kill_other(pid_t pid, int sig) {
  if (pid == -1) return errno = EPERM, -1;  // every process: not for an app
  if (pid < -1) pid = -pid;                 // a process group is one process
  if (pid == static_cast<pid_t>(GetCurrentProcessId())) return kill(pid, sig);
  if (gesher::usb_storage::ProtectedRuntimeEnabled()) {
    const DWORD status = gesher::usb_storage::ProtectedSignalChild(static_cast<uint32_t>(pid), sig);
    if (status == ERROR_SUCCESS) return 0;
    errno = status == ERROR_PROCESS_ABORTED || status == ERROR_NOT_FOUND ? ESRCH :
            status == ERROR_INVALID_PARAMETER ? EINVAL : EPERM;
    return -1;
  }
  DWORD access = PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE |
                 (sig == SIGKILL || EndsByDefault(sig) ? PROCESS_TERMINATE : 0) |
                 (sig == SIGSTOP || sig == SIGCONT ? PROCESS_SUSPEND_RESUME : 0);
  HANDLE process = OpenProcess(access, FALSE, static_cast<DWORD>(pid));
  if (process == nullptr) {
    DWORD error = GetLastError();
    // A process that exists but is not ours (another user, a protected one).
    if (error == ERROR_ACCESS_DENIED) {
      HANDLE q = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
      if (q != nullptr) CloseHandle(q);
      return errno = q != nullptr ? EPERM : ESRCH, -1;
    }
    return errno = ESRCH, -1;
  }
  int result = 0;
  DWORD code = 0;
  if (GetExitCodeProcess(process, &code) && code != STILL_ACTIVE) {
    // Exited: Windows keeps the pid while handles to it are open, which says
    // nothing about whether its parent has waited for it; as after a wait.
    CloseHandle(process);
    return errno = ESRCH, -1;
  } else if (sig == 0) {
    // Existence and permission only.
  } else if (sig == SIGKILL) {
    const DWORD killed = gesher::IsForkedChild(static_cast<DWORD>(pid))
                             ? gesher::ForkSignalExitCode(SIGKILL)
                             : 128 + SIGKILL;
    // The kernel walks a killed process's robust futex lists; a process
    // that registered one walks it before it is terminated.
    gesher::RobustListBeforeKill(static_cast<DWORD>(pid));
    if (!TerminateProcess(process, killed)) result = gesher::FailWithLastError();
  } else if (sig == SIGSTOP || sig == SIGCONT) {
    NtProcessFn fn = NtFunction(sig == SIGSTOP ? "NtSuspendProcess" : "NtResumeProcess");
    if (fn == nullptr || fn(process) < 0) result = (errno = EPERM, -1);
    if (sig == SIGCONT) {
      // A Gesher process also gets SIGCONT itself (its default: ignore).
    }
  }
  if (result == 0 && sig != 0 && sig != SIGKILL && sig != SIGSTOP &&
      !(GetExitCodeProcess(process, &code) && code != STILL_ACTIVE)) {
    HANDLE section = OpenFileMappingW(FILE_MAP_WRITE, FALSE, MailboxName(pid).c_str());
    HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, EventName(pid).c_str());
    Mailbox* mailbox = section != nullptr ? static_cast<Mailbox*>(MapViewOfFile(
                                                section, FILE_MAP_WRITE, 0, 0, sizeof(Mailbox)))
                                          : nullptr;
    // A mailbox some earlier process with this pid left is not the target's.
    const LONG64 owner = mailbox != nullptr ? InterlockedCompareExchange64(&mailbox->owner_created, 0, 0) : 0;
    if (mailbox != nullptr && owner != 0 && owner != CreationTime(process)) {
      UnmapViewOfFile(mailbox);
      mailbox = nullptr;
    }
    if (mailbox != nullptr && event != nullptr) {
      InterlockedExchange(&mailbox->senders[sig], static_cast<LONG>(GetCurrentProcessId()));
      InterlockedOr64(&mailbox->pending, static_cast<LONG64>(1) << (sig - 1));
      SetEvent(event);
    } else if (EndsByDefault(sig) && sig != SIGCONT) {
      // Not a Gesher process: the default action, which ends it.
      if (!TerminateProcess(process, 128 + sig)) result = gesher::FailWithLastError();
    }
    if (mailbox != nullptr) UnmapViewOfFile(mailbox);
    if (section != nullptr) CloseHandle(section);
    if (event != nullptr) CloseHandle(event);
  }
  CloseHandle(process);
  return result;
}

// The process that started this one, while it runs and is older than this
// one (Windows reuses pids); 1 otherwise, as Linux reparents an orphan to init.
pid_t getppid(void) {
  const DWORD parent = gesher::process_identity::ReadParentProcessId(GetCurrentProcess(), GetCurrentProcessId());
  if (parent == 0) return 1;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parent);
  if (h == nullptr) return 1;
  FILETIME parent_created, own_created, exited, kernel, user;
  DWORD code = 0;
  bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE &&
               GetProcessTimes(h, &parent_created, &exited, &kernel, &user) &&
               GetProcessTimes(GetCurrentProcess(), &own_created, &exited, &kernel, &user) &&
               CompareFileTime(&parent_created, &own_created) <= 0;
  CloseHandle(h);
  return alive ? static_cast<pid_t>(parent) : 1;
}

}  // extern "C"

// --- resource limits ---------------------------------------------------------------
//
// One table per process, in the executable's copy of gesher-base (every module
// links gesher-base statically; they all resolve gesher_resource_owner_v1 in
// the executable), with Linux's defaults; the fd limit is the CRT's (8192),
// which sysconf(_SC_OPEN_MAX) reports too. What is enforced, and where
// (docs/resource-limits.md):
//
//   RLIMIT_NOFILE  the bionic shim's descriptor-creating calls (EMFILE, EBADF
//                  and EINVAL as Linux), with LowestFreeDescriptor below;
//   RLIMIT_FSIZE   the bionic shim's write, truncate and allocate calls on
//                  regular files (SIGXFSZ and EFBIG, short writes);
//   RLIMIT_AS, RLIMIT_DATA  the smaller of the two soft limits is a Windows
//                  job's per-process committed-memory limit: a commit past it
//                  fails, so mmap and malloc fail with ENOMEM;
//   RLIMIT_CPU     a watchdog thread samples the process's CPU time (user +
//                  kernel): SIGXCPU at the soft limit and every second after
//                  it, SIGKILL at the hard limit, as Linux's posix-cpu-timers.
//
// The others are reported and can be lowered (and raised again up to the
// hard limit), as on Linux, without being enforced.

namespace {

constexpr int kLimits = 16;  // RLIMIT_NLIMITS

// Linux's soft limits, as the lock-free reads see them before the table is
// filled in (a reader racing the first fill sees these, never a 0).
// RLIMIT_STACK's is the executable's stack reserve once filled in.
constexpr uint64_t DefaultCurrent(int resource) {
  return resource == RLIMIT_CORE || resource == RLIMIT_NICE || resource == RLIMIT_RTPRIO ? 0
       : resource == RLIMIT_NOFILE    ? static_cast<uint64_t>(gesher::kDescriptorTableSize)
       : resource == RLIMIT_MEMLOCK   ? 8 * 1024 * 1024
       : resource == RLIMIT_SIGPENDING ? 63438
       : resource == RLIMIT_MSGQUEUE  ? 819200
                                      : RLIM_INFINITY;
}

struct ResourceOwner {
  std::mutex mutex;
  // Set (release) once `limits` is filled in, under `mutex`.
  std::atomic<bool> ready{false};
  struct rlimit limits[kLimits] = {};
  // rlim_cur of each, for the enforcing paths' lock-free reads.
  std::atomic<uint64_t> current[kLimits] = {
      DefaultCurrent(0),  DefaultCurrent(1),  DefaultCurrent(2),  DefaultCurrent(3),
      DefaultCurrent(4),  DefaultCurrent(5),  DefaultCurrent(6),  DefaultCurrent(7),
      DefaultCurrent(8),  DefaultCurrent(9),  DefaultCurrent(10), DefaultCurrent(11),
      DefaultCurrent(12), DefaultCurrent(13), DefaultCurrent(14), DefaultCurrent(15)};
  // Reaped children (RUSAGE_CHILDREN).
  gesher::ChildUsage children = {};
  // RLIMIT_AS / RLIMIT_DATA: the job this process is in once one was set.
  HANDLE memory_job = nullptr;
  // RLIMIT_CPU: the watchdog and the event that wakes it when the limit
  // changes. The thread is started under `cpu_start`, never under `mutex`.
  std::mutex cpu_start;
  HANDLE cpu_wake = nullptr;
  std::atomic<bool> cpu_watchdog{false};
};

// Constant-initialized: modules loaded before the executable's static
// constructors run already use it.
ResourceOwner g_resource_owner;

ResourceOwner& Resources() {
  using OwnerFn = ResourceOwner* (*)();
  static ResourceOwner* owner = [] {
    auto get = reinterpret_cast<OwnerFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(nullptr), "gesher_resource_owner_v1")));
    // An executable without gesher-base (a host that only loads DLLs): this
    // module's own table, which is then the process's only one.
    return get != nullptr ? get() : &g_resource_owner;
  }();
  return *owner;
}

// In the fork set only where the table lives: every module registers in its
// own registry, and the same lock twice would never be taken.
std::mutex* OwnedResourceMutex() {
  return &Resources() == &g_resource_owner ? &g_resource_owner.mutex : nullptr;
}

// The main thread's stack: the executable's stack reserve.
rlim_t MainStack() {
  auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  return nt->OptionalHeader.SizeOfStackReserve;
}

void PublishLocked(ResourceOwner& owner, int resource) {
  owner.current[resource].store(owner.limits[resource].rlim_cur, std::memory_order_release);
}

void InitLimitsLocked(ResourceOwner& owner) {
  if (owner.ready.load(std::memory_order_relaxed)) return;
  for (struct rlimit& l : owner.limits) l = {RLIM_INFINITY, RLIM_INFINITY};
  owner.limits[RLIMIT_STACK] = {MainStack(), RLIM_INFINITY};
  owner.limits[RLIMIT_CORE] = {0, RLIM_INFINITY};  // no core dumps
  owner.limits[RLIMIT_NOFILE] = {gesher::kDescriptorTableSize, gesher::kDescriptorTableSize};
  owner.limits[RLIMIT_MEMLOCK] = {8 * 1024 * 1024, 8 * 1024 * 1024};
  owner.limits[RLIMIT_SIGPENDING] = {63438, 63438};
  owner.limits[RLIMIT_MSGQUEUE] = {819200, 819200};
  owner.limits[RLIMIT_NICE] = {0, 0};
  owner.limits[RLIMIT_RTPRIO] = {0, 0};
  for (int resource = 0; resource < kLimits; ++resource) PublishLocked(owner, resource);
  owner.ready.store(true, std::memory_order_release);
}

// --- RLIMIT_AS / RLIMIT_DATA: a job's per-process committed-memory limit ---

// The job lets every process this one starts leave it silently: Gesher does
// not pass limits to a spawned program (its getrlimit reports the defaults),
// so none of them is held to this process's limit either; and processes that
// ask to leave a job (CREATE_BREAKAWAY_FROM_JOB) still may.
constexpr DWORD kJobFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;

// Applies min(as, data) (soft limits, bytes); errno on failure, with the
// previous limit still in force.
int ApplyMemoryLimitLocked(ResourceOwner& owner, rlim_t as, rlim_t data) {
  const rlim_t limit = std::min(as, data);
  if (limit == RLIM_INFINITY && owner.memory_job == nullptr) return 0;
  if (owner.memory_job == nullptr) {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) return gesher::ErrnoFromWin32(GetLastError());
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = kJobFlags;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof info) ||
        !AssignProcessToJobObject(job, GetCurrentProcess())) {
      const DWORD error = GetLastError();
      CloseHandle(job);
      return error == ERROR_ACCESS_DENIED ? EPERM : gesher::ErrnoFromWin32(error);
    }
    owner.memory_job = job;
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
  info.BasicLimitInformation.LimitFlags = kJobFlags;
  if (limit != RLIM_INFINITY) {
    info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    // Windows takes whole pages, at least one.
    const rlim_t page = 4096;
    const rlim_t bytes = std::max<rlim_t>(page, std::min<rlim_t>(limit, SIZE_MAX) & ~(page - 1));
    info.ProcessMemoryLimit = static_cast<SIZE_T>(bytes);
  }
  if (!SetInformationJobObject(owner.memory_job, JobObjectExtendedLimitInformation, &info, sizeof info))
    return gesher::ErrnoFromWin32(GetLastError());
  return 0;
}

// --- RLIMIT_CPU: the watchdog ---

uint64_t ProcessCpu100ns() {
  FILETIME created, exited, kernel, user;
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
  auto ticks = [](FILETIME f) {
    return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
  };
  return ticks(user) + ticks(kernel);
}

// A signal the kernel sends: through this process's own mailbox, the way
// another process's kill() arrives (a thread of its own delivers it).
void PostOwnSignal(int sig) {
  const DWORD pid = GetCurrentProcessId();
  HANDLE section = OpenFileMappingW(FILE_MAP_WRITE, FALSE, MailboxName(pid).c_str());
  HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, EventName(pid).c_str());
  auto* mailbox = section != nullptr
      ? static_cast<Mailbox*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(Mailbox)))
      : nullptr;
  if (mailbox != nullptr && event != nullptr) {
    InterlockedExchange(&mailbox->senders[sig], 0);  // the kernel's
    InterlockedOr64(&mailbox->pending, static_cast<LONG64>(1) << (sig - 1));
    SetEvent(event);
  } else {
    raise(sig);
  }
  if (mailbox != nullptr) UnmapViewOfFile(mailbox);
  if (section != nullptr) CloseHandle(section);
  if (event != nullptr) CloseHandle(event);
}

DWORD WINAPI CpuWatchdog(void*) {
  ResourceOwner& owner = Resources();
  constexpr uint64_t kSecond = 10'000'000;  // 100 ns units
  for (;;) {
    rlim_t soft, hard;
    HANDLE wake;
    {
      std::lock_guard<std::mutex> lock(owner.mutex);
      soft = owner.limits[RLIMIT_CPU].rlim_cur;
      hard = owner.limits[RLIMIT_CPU].rlim_max;
      wake = owner.cpu_wake;
    }
    if (soft == RLIM_INFINITY && hard == RLIM_INFINITY) {
      WaitForSingleObject(wake, INFINITE);
      continue;
    }
    // Linux treats a limit of 0 as 1 second.
    if (soft == 0) soft = 1;
    const uint64_t cpu = ProcessCpu100ns();
    if (hard != RLIM_INFINITY && cpu >= hard * kSecond) {
      TerminateProcess(GetCurrentProcess(), gesher::SignalExitCode(SIGKILL));
    }
    uint64_t next = hard == RLIM_INFINITY ? UINT64_MAX : hard * kSecond;
    if (soft != RLIM_INFINITY) {
      if (cpu >= soft * kSecond) {
        PostOwnSignal(SIGXCPU);
        // Linux raises the soft limit a second at a time below the hard
        // limit: the next SIGXCPU comes a second of CPU time later.
        std::lock_guard<std::mutex> lock(owner.mutex);
        struct rlimit& limit = owner.limits[RLIMIT_CPU];
        if (limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < limit.rlim_max) {
          limit.rlim_cur = std::max<rlim_t>(limit.rlim_cur, 1) + 1;
          PublishLocked(owner, RLIMIT_CPU);
        }
        continue;
      }
      next = std::min<uint64_t>(next, soft * kSecond);
    }
    // CPU time grows by at most the number of processors per unit of real
    // time: sleep for that share of what is left, between 10 ms and 1 s.
    const uint64_t processors = std::max<DWORD>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), 1);
    const uint64_t left_ms = (next - cpu) / 10'000 / processors;
    WaitForSingleObject(wake, static_cast<DWORD>(std::clamp<uint64_t>(left_ms, 10, 1000)));
  }
}

// Starts the watchdog once; errno on failure. Called without `mutex` held:
// the new thread takes it, and its start waits for the loader.
int EnsureCpuWatchdog(ResourceOwner& owner) {
  if (owner.cpu_watchdog.load(std::memory_order_acquire)) return 0;
  std::lock_guard<std::mutex> start(owner.cpu_start);
  if (owner.cpu_watchdog.load(std::memory_order_acquire)) return 0;
  {
    std::lock_guard<std::mutex> lock(owner.mutex);
    if (owner.cpu_wake == nullptr) owner.cpu_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (owner.cpu_wake == nullptr) return gesher::ErrnoFromWin32(GetLastError());
  }
  if (!gesher::StartHelperThread(CpuWatchdog, nullptr, 64 * 1024)) return EAGAIN;
  owner.cpu_watchdog.store(true, std::memory_order_release);
  return 0;
}

// After RLIMIT_CPU changed: the watchdog looks again.
void WakeCpuWatchdogLocked(ResourceOwner& owner) {
  if (owner.cpu_wake != nullptr) SetEvent(owner.cpu_wake);
}

// Whether the caller's buffer can be written, as the kernel's copy_to_user
// decides: committed memory whose protection allows writing (a stack's guard
// page grows the stack). Linux answers EFAULT for any other buffer, and
// callers rely on it: Chromium's ProtectedMemory checks that a page is
// read-only by passing it to getrlimit and requiring EFAULT.
bool Writable(void* buffer, size_t size) {
  uintptr_t at = reinterpret_cast<uintptr_t>(buffer);
  if (at == 0 || size > UINTPTR_MAX - at) return false;
  const uintptr_t end = at + size;
  while (at < end) {
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(reinterpret_cast<const void*>(at), &region, sizeof(region)) != sizeof(region) ||
        region.State != MEM_COMMIT) {
      return false;
    }
    const DWORD protection = region.Protect & 0xff;
    if (protection != PAGE_READWRITE && protection != PAGE_WRITECOPY &&
        protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY) {
      return false;
    }
    const uintptr_t next = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
    if (next <= at) return false;
    at = next;
  }
  return true;
}

void ToTimeval(uint64_t t100, struct timeval* tv) {
  tv->tv_sec = static_cast<long>(t100 / 10'000'000);
  tv->tv_usec = static_cast<long>((t100 % 10'000'000) / 10);
}

}  // namespace

GESHER_FORK_LOCK_PTR(gesher::kForkOrderLeaf, std::mutex, OwnedResourceMutex());

namespace gesher {

rlim_t CurrentLimit(int resource) {
  if (resource < 0 || resource >= kLimits) return RLIM_INFINITY;
  ResourceOwner& owner = Resources();
  if (!owner.ready.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(owner.mutex);
    InitLimitsLocked(owner);
  }
  return owner.current[resource].load(std::memory_order_acquire);
}

int LowestFreeDescriptor(int from, int limit) {
  limit = std::min(limit, kDescriptorTableSize);
  const int saved = errno;  // the CRT reports a free slot as EBADF
  int found = -1;
  for (int fd = std::max(from, 0); fd < limit; ++fd) {
    // -2 is a standard descriptor the CRT keeps open without a handle.
    if (_get_osfhandle(fd) == -1) {
      found = fd;
      break;
    }
  }
  errno = saved;
  return found;
}

bool RecordReapedChild(void* process) {
  FILETIME created, exited, kernel, user;
  if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return false;
  auto ticks = [](FILETIME f) {
    return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
  };
  PROCESS_MEMORY_COUNTERS counters = {};
  counters.cb = sizeof(counters);
  const bool memory = K32GetProcessMemoryInfo(process, &counters, sizeof(counters)) != FALSE;
  ResourceOwner& owner = Resources();
  std::lock_guard<std::mutex> lock(owner.mutex);
  owner.children.user_100ns += ticks(user);
  owner.children.kernel_100ns += ticks(kernel);
  if (memory) {
    owner.children.maxrss_kib = std::max<uint64_t>(owner.children.maxrss_kib, counters.PeakWorkingSetSize / 1024);
    owner.children.minflt += counters.PageFaultCount;
  }
  return true;
}

ChildUsage ReapedChildUsage() {
  ResourceOwner& owner = Resources();
  std::lock_guard<std::mutex> lock(owner.mutex);
  return owner.children;
}

// In a forked child (ReinitializeAfterFork): its own children have used
// nothing yet, and the clone has neither the parent's watchdog thread nor,
// necessarily, its job; the limits it inherited are put in force again.
void RearmResourceLimitsAfterFork() {
  ResourceOwner& owner = Resources();
  int error = 0;
  bool cpu_limited = false;
  {
    std::lock_guard<std::mutex> lock(owner.mutex);
    owner.children = {};
    if (!owner.ready.load(std::memory_order_relaxed)) return;
    owner.memory_job = nullptr;
    owner.cpu_wake = nullptr;
    owner.cpu_watchdog.store(false, std::memory_order_relaxed);
    error = ApplyMemoryLimitLocked(owner, owner.limits[RLIMIT_AS].rlim_cur, owner.limits[RLIMIT_DATA].rlim_cur);
    cpu_limited = owner.limits[RLIMIT_CPU].rlim_cur != RLIM_INFINITY ||
                  owner.limits[RLIMIT_CPU].rlim_max != RLIM_INFINITY;
  }
  if (error == 0 && cpu_limited) error = EnsureCpuWatchdog(owner);
  if (error != 0) {
    std::fprintf(stderr, "gesher: forked child could not re-apply its resource limits (errno %d)\n", error);
  }
}

}  // namespace gesher

extern "C" {

// The process's one table (Resources above): the executable's.
__declspec(dllexport) void* gesher_resource_owner_v1() { return &g_resource_owner; }

int getrlimit(int resource, struct rlimit* rlim) {
  if (resource < 0 || resource >= kLimits) return errno = EINVAL, -1;
  if (!Writable(rlim, sizeof(*rlim))) return errno = EFAULT, -1;
  ResourceOwner& owner = Resources();
  std::lock_guard<std::mutex> lock(owner.mutex);
  InitLimitsLocked(owner);
  *rlim = owner.limits[resource];
  return 0;
}

int setrlimit(int resource, const struct rlimit* rlim) {
  if (resource < 0 || resource >= kLimits) return errno = EINVAL, -1;
  if (rlim == nullptr) return errno = EFAULT, -1;
  const struct rlimit wanted = *rlim;
  if (wanted.rlim_cur > wanted.rlim_max) return errno = EINVAL, -1;
  ResourceOwner& owner = Resources();
  // A finite CPU limit needs the watchdog running first (started unlocked).
  if (resource == RLIMIT_CPU && (wanted.rlim_cur != RLIM_INFINITY || wanted.rlim_max != RLIM_INFINITY)) {
    if (int error = EnsureCpuWatchdog(owner); error != 0) return errno = error, -1;
  }
  std::lock_guard<std::mutex> lock(owner.mutex);
  InitLimitsLocked(owner);
  // Raising a hard limit needs CAP_SYS_RESOURCE, which no process here has.
  if (wanted.rlim_max > owner.limits[resource].rlim_max) return errno = EPERM, -1;
  if (resource == RLIMIT_AS || resource == RLIMIT_DATA) {
    const rlim_t as = resource == RLIMIT_AS ? wanted.rlim_cur : owner.limits[RLIMIT_AS].rlim_cur;
    const rlim_t data = resource == RLIMIT_DATA ? wanted.rlim_cur : owner.limits[RLIMIT_DATA].rlim_cur;
    // A limit Windows does not take is not reported as set.
    if (int error = ApplyMemoryLimitLocked(owner, as, data); error != 0) return errno = error, -1;
  }
  owner.limits[resource] = wanted;
  PublishLocked(owner, resource);
  if (resource == RLIMIT_CPU) WakeCpuWatchdogLocked(owner);
  return 0;
}

int prlimit(pid_t pid, int resource, const struct rlimit* new_limit, struct rlimit* old_limit) {
  if (pid != 0 && pid != static_cast<pid_t>(GetCurrentProcessId())) return errno = EPERM, -1;
  if (old_limit != nullptr && getrlimit(resource, old_limit) != 0) return -1;
  return new_limit != nullptr ? setrlimit(resource, new_limit) : 0;
}

int getrusage(int who, struct rusage* usage) {
  if (who != RUSAGE_SELF && who != RUSAGE_CHILDREN && who != RUSAGE_THREAD) {
    return errno = EINVAL, -1;
  }
  if (usage == nullptr) return errno = EFAULT, -1;
  memset(usage, 0, sizeof(*usage));
  if (who == RUSAGE_CHILDREN) {
    const gesher::ChildUsage children = gesher::ReapedChildUsage();
    ToTimeval(children.user_100ns, &usage->ru_utime);
    ToTimeval(children.kernel_100ns, &usage->ru_stime);
    usage->ru_maxrss = static_cast<long long>(children.maxrss_kib);
    usage->ru_minflt = static_cast<long long>(children.minflt);
    return 0;
  }
  FILETIME create, exit, kernel, user;
  BOOL ok = who == RUSAGE_THREAD
                ? GetThreadTimes(GetCurrentThread(), &create, &exit, &kernel, &user)
                : GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user);
  if (!ok) return gesher::FailWithLastError();
  auto ticks = [](FILETIME ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;  // 100 ns units
  };
  ToTimeval(ticks(user), &usage->ru_utime);
  ToTimeval(ticks(kernel), &usage->ru_stime);
  PROCESS_MEMORY_COUNTERS counters = {};
  counters.cb = sizeof(counters);
  if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
    usage->ru_maxrss = static_cast<long long>(counters.PeakWorkingSetSize / 1024);  // kB
    if (who == RUSAGE_SELF) usage->ru_minflt = counters.PageFaultCount;
  }
  return 0;
}

}  // extern "C"

// --- fork: a clone of this process (gesher/fork.h, ADR 0092) ----------------------

namespace {

std::atomic<bool> g_forked_child{false};

// ProcessHandleInformation (51): every handle with its object type.
struct HandleEntry {
  HANDLE value;
  ULONG_PTR handle_count;
  ULONG_PTR pointer_count;
  ACCESS_MASK granted_access;
  ULONG type_index;
  ULONG attributes;
  ULONG reserved;
};
struct HandleSnapshot {
  ULONG_PTR count;
  ULONG_PTR reserved;
  HandleEntry handles[1];
};
constexpr ULONG kObjInherit = 0x2;

using QueryProcessFn = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
using QueryObjectFn = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
struct RtlProcessInformation {
  ULONG length;
  HANDLE process;
  HANDLE thread;
  CLIENT_ID client_id;
  BYTE image_information[64];  // SECTION_IMAGE_INFORMATION
};
using CloneFn = LONG(NTAPI*)(ULONG, PSECURITY_DESCRIPTOR, PSECURITY_DESCRIPTOR, HANDLE,
                             RtlProcessInformation*);
constexpr ULONG kCloneInheritHandles = 0x2;  // RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES
constexpr LONG kStatusProcessCloned = 0x129;

void* Ntdll(const char* name) {
  return reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
}

// --- the clone's address-wait table ----------------------------------------------
//
// ntdll's WaitOnAddress keeps its waiters in a hash table in the PEB,
// PEB.WaitOnAddressHashTable: 128 buckets, indexed by (address >> 5) & 0x7f,
// each the head of a list of wait blocks on the waiting threads' stacks, with
// two flag bits in its low bits. Every wait of a thread that goes through it
// uses it: WaitOnAddress itself, so Gesher's futexes and the guest's mutexes
// and condition variables, and ntdll's CRITICAL_SECTION waits.
// RtlCloneUserProcess copies the PEB with the rest of the address space, so
// the child's table still lists the parent's threads that were waiting at the
// clone, threads the child does not have. A wake in the child can go to one
// of those stale blocks and be lost: the child's real waiter then sleeps for
// ever. ntdll locks every heap for the clone, so a parent's thread that
// allocates is exactly one that waits then. The child's only thread waits for
// nothing at that point, so its table must be empty: it is emptied first
// thing, before any other thread exists in it.
//
// The field is in the public PEB symbols, at 0x3A0 in the 64-bit PEB (x64 and
// ARM64 use the same layout) since Windows 8; RtlpWaitOnAddress was checked
// to index it so on x64 build 26100. An offset that had moved would make the
// clear write over other fields, so it is used only when the layout checks
// out: Windows 8 or later (the real version, which compatibility modes do not
// change), and every non-empty bucket in the parent, just before the clone,
// pointing at committed private read-write memory (a thread's stack) on an
// 8-byte boundary. Otherwise fork fails with EAGAIN rather than make a child
// whose wakes may be lost. In the child only buckets that pass the same check
// are cleared. 32-bit builds have another layout: fork fails there.
//
// SRW locks and condition variables keep their waiters in the lock word
// itself (blocks on the waiters' stacks). The fork set makes the child's copy
// of each of its own locks anew; one outside it (a Windows DLL's, the app's)
// that a parent's thread waited on at the clone keeps that stale waiter in
// the child (ADR 0092).
#if defined(_WIN64)
struct PebLayout {
  BYTE before_wait_table[0x3A0];
  void* volatile wait_on_address_hash_table[128];  // PEB.WaitOnAddressHashTable
};
static_assert(offsetof(PebLayout, wait_on_address_hash_table) == 0x3A0,
              "PEB.WaitOnAddressHashTable is at 0x3A0 in the 64-bit PEB");
static_assert(sizeof(PebLayout) == 0x7A0, "128 pointer-sized buckets");

PebLayout* CurrentPeb() {
  return reinterpret_cast<PebLayout*>(NtCurrentTeb()->ProcessEnvironmentBlock);
}

// A bucket that holds nothing, or a wait block where one can be.
bool PlausibleBucket(void* entry) {
  const uintptr_t block = reinterpret_cast<uintptr_t>(entry) & ~uintptr_t{3};  // the flag bits
  if (block == 0) return true;
  if ((block & 7) != 0) return false;
  MEMORY_BASIC_INFORMATION info;
  if (VirtualQuery(reinterpret_cast<void*>(block), &info, sizeof(info)) != sizeof(info)) return false;
  return info.State == MEM_COMMIT && info.Type == MEM_PRIVATE && info.Protect == PAGE_READWRITE;
}
#endif

// In the parent, with the fork set held: whether the child's table can be
// emptied (above).
bool WaitTableUsable() {
#if defined(_WIN64)
  using VersionFn = void(NTAPI*)(ULONG*, ULONG*, ULONG*);
  static auto version = reinterpret_cast<VersionFn>(Ntdll("RtlGetNtVersionNumbers"));
  if (version == nullptr) return false;
  ULONG major = 0, minor = 0, build = 0;
  version(&major, &minor, &build);
  if (major < 6 || (major == 6 && minor < 2)) return false;
  for (void* entry : CurrentPeb()->wait_on_address_hash_table) {
    if (!PlausibleBucket(entry)) return false;
  }
  return true;
#else
  return false;
#endif
}

// In the child, before anything else runs in it.
void EmptyWaitTable() {
#if defined(_WIN64)
  for (void* volatile& entry : CurrentPeb()->wait_on_address_hash_table) {
    void* value = entry;
    if (value != nullptr && PlausibleBucket(value)) entry = nullptr;
  }
#endif
}

// --- ntdll's own locks across the clone ------------------------------------------
//
// RtlCloneUserProcess takes some of ntdll's SRW locks itself around the clone
// (the protected-policies lock, the .mrdata lock that LdrForkMrdata takes,
// the feature-configuration, TLS and fork locks...) and gives them back in
// both processes. On some Windows builds it does not give every one back in
// the child: on Windows Server 2022 (build 20348) the child keeps
// RtlpProtectedPoliciesSRWLock and LdrpMrdataLock held, so the child's first
// RtlAddFunctionTable (the translator's unwind data for new code) or a fork
// of its own waits for ever. When the clone returns in the child its only
// thread is outside those functions, so each of these locks must be free
// then: one that is still held, or records waiters, is stale (its holder was
// the parent's) and is made free again, first thing in the child (no other
// thread exists yet).
//
// The locks made free are those found in ntdll's code (x86-64 only): in
// RtlCloneUserProcess (its .pdata extent) and in each function it calls with
// a `call rel32` whose target is the start of a .pdata function or lies in
// no .pdata function at all (a leaf), within that callee's first 0x40 bytes:
// every `lea rcx,[rip+X]` followed, after at most three instructions that do
// not write rcx (stack adjustments, pops, `xor edx,edx`/`xor r8d,r8d`,
// `mov edx,imm32`), by a call or jump to the exported
// RtlAcquireSRWLockExclusive/Shared, X inside ntdll's image on an 8-byte
// boundary. Locks taken through a register computed otherwise (the 16
// LdrpDelayedTlsReclaimTable locks, `mov rcx,rbx` in a loop) or deeper in the
// call tree are not found. The scan is the repair, not the proof: whether a
// clone works is checked by doing what a forked child does (CloneWorks): a
// throwaway clone makes them free, adds a function table and makes a clone
// of its own, which takes every lock RtlCloneUserProcess takes, the ones the
// scan does not find included. If one stayed held, that clone hangs and fork
// is turned off.
constexpr int kMaxCloneLocks = 16;
volatile LONG_PTR* g_clone_locks[kMaxCloneLocks];
int g_clone_lock_count = 0;
bool g_clone_locks_found = false;

struct NtdllCode {
  const BYTE* low;
  const BYTE* high;
  const BYTE* acquire_exclusive;
  const BYTE* acquire_shared;
};

#if defined(__x86_64__) || defined(_M_X64)
void AddCloneLock(const NtdllCode& code, const BYTE* lock) {
  if (lock < code.low || lock + sizeof(LONG_PTR) > code.high || (reinterpret_cast<uintptr_t>(lock) & 7) != 0) return;
  for (int i = 0; i < g_clone_lock_count; ++i) {
    if (g_clone_locks[i] == reinterpret_cast<volatile LONG_PTR*>(const_cast<BYTE*>(lock))) return;
  }
  if (g_clone_lock_count < kMaxCloneLocks) {
    g_clone_locks[g_clone_lock_count++] = reinterpret_cast<volatile LONG_PTR*>(const_cast<BYTE*>(lock));
  }
}

int32_t Rel32(const BYTE* at) {
  int32_t value;
  memcpy(&value, at, sizeof(value));
  return value;
}

// The length of an instruction that may stand between the lea and the call
// (it does not write rcx), or 0.
int NeutralLength(const BYTE* at) {
  if (at[0] == 0x48 && at[1] == 0x83 && (at[2] == 0xC4 || at[2] == 0xEC)) return 4;  // add/sub rsp, imm8
  if (at[0] == 0x48 && at[1] == 0x81 && (at[2] == 0xC4 || at[2] == 0xEC)) return 7;  // add/sub rsp, imm32
  if (at[0] == 0x33 && at[1] == 0xD2) return 2;                                      // xor edx,edx
  if (at[0] == 0x45 && at[1] == 0x33 && at[2] == 0xC0) return 3;                     // xor r8d,r8d
  if (at[0] == 0xBA) return 5;                                                       // mov edx,imm32
  if (at[0] == 0x5B || at[0] == 0x5D || at[0] == 0x5E || at[0] == 0x5F) return 1;    // pop rbx/rbp/rsi/rdi
  if (at[0] == 0x41 && at[1] >= 0x5C && at[1] <= 0x5F) return 2;                     // pop r12-r15
  return 0;
}

// Whether `target` may be a function another calls: the start of a .pdata
// function, or in none (a leaf function has no entry).
bool CallTarget(const BYTE* target) {
  DWORD64 base = 0;
  PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(target), &base, nullptr);
  return entry == nullptr || base + entry->BeginAddress == reinterpret_cast<DWORD64>(target);
}

void ScanCloneLocks(const NtdllCode& code, const BYTE* f, int length, bool callees) {
  if (f < code.low || f + length + 40 > code.high) return;
  for (int i = 0; i < length; ++i) {
    if (callees && f[i] == 0xE8) {
      const BYTE* callee = f + i + 5 + Rel32(f + i + 1);
      if (callee >= code.low && callee < code.high && callee != code.acquire_exclusive &&
          callee != code.acquire_shared && CallTarget(callee)) {
        ScanCloneLocks(code, callee, 0x40, false);
      }
    }
    if (f[i] != 0x48 || f[i + 1] != 0x8D || f[i + 2] != 0x0D) continue;
    const BYTE* lock = f + i + 7 + Rel32(f + i + 3);
    const BYTE* at = f + i + 7;
    for (int between = 0; between <= 3; ++between) {
      if (at[0] == 0xE8 || at[0] == 0xE9) {
        const BYTE* target = at + 5 + Rel32(at + 1);
        if (target == code.acquire_exclusive || target == code.acquire_shared) AddCloneLock(code, lock);
        break;
      }
      const int n = NeutralLength(at);
      if (n == 0) break;
      at += n;
    }
  }
}
#endif

void FindCloneLocks() {
  if (g_clone_locks_found) return;  // a forked child keeps its parent's (the same ntdll)
  g_clone_locks_found = true;
#if defined(__x86_64__) || defined(_M_X64)
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  MODULEINFO module{};
  if (ntdll == nullptr || !K32GetModuleInformation(GetCurrentProcess(), ntdll, &module, sizeof(module))) return;
  NtdllCode code{static_cast<const BYTE*>(module.lpBaseOfDll),
                 static_cast<const BYTE*>(module.lpBaseOfDll) + module.SizeOfImage,
                 static_cast<const BYTE*>(Ntdll("RtlAcquireSRWLockExclusive")),
                 static_cast<const BYTE*>(Ntdll("RtlAcquireSRWLockShared"))};
  const auto* clone = static_cast<const BYTE*>(Ntdll("RtlCloneUserProcess"));
  if (clone == nullptr || code.acquire_exclusive == nullptr || code.acquire_shared == nullptr) return;
  // The function's own extent (its primary .pdata entry), at most 0x600 bytes.
  int length = 0x300;
  DWORD64 base = 0;
  if (PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(clone), &base, nullptr)) {
    if (base + entry->BeginAddress == reinterpret_cast<DWORD64>(clone) && entry->EndAddress > entry->BeginAddress) {
      length = static_cast<int>(std::min<DWORD>(entry->EndAddress - entry->BeginAddress, 0x600));
    }
  }
  ScanCloneLocks(code, clone, length, true);
#else
  // The scan reads x86-64 instructions; on another host it finds nothing,
  // and the capability check decides alone.
#endif
}

// In the child, first thing: no thread holds or waits for these.
void ResetStaleCloneLocks() {
  for (int i = 0; i < g_clone_lock_count; ++i) {
    volatile LONG_PTR* word = g_clone_locks[i];
    if (*word == 0) continue;
    MEMORY_BASIC_INFORMATION info;
    if (VirtualQuery(const_cast<LONG_PTR*>(word), &info, sizeof(info)) != sizeof(info)) continue;
    const bool writable = (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE |
                                           PAGE_EXECUTE_WRITECOPY)) != 0;
    DWORD old = 0;
    if (!writable && !VirtualProtect(const_cast<LONG_PTR*>(word), sizeof(*word), PAGE_READWRITE, &old)) continue;
    *word = 0;
    if (!writable) VirtualProtect(const_cast<LONG_PTR*>(word), sizeof(*word), old, &old);
  }
}

// --- whether a clone works here (CloneWorks) ----------------------------------------
//
// A throwaway clone does what a forked child does with ntdll: it makes the
// stale clone locks free, adds and removes a function table, and makes a
// clone of its own. It ends as soon as that clone returns (it does not wait
// for it), and that clone ends at once, so the two copies exist together
// only while the second is being made. Each copy commits as much memory as
// this process, so the check needs room for two copies besides this one; it
// runs once per ntdll build on a machine: a working result is kept in
// %LOCALAPPDATA%\Gesher\clone-check (named by ntdll's link time and size),
// and a forked child has its parent's result. A copy that cannot be made for
// want of memory proves nothing: fork fails with ENOMEM that time and the
// check runs again at the next fork. Only a check that definitely failed (a
// step that returned an error, or one that did not end in 15 s: a lock never
// given back) turns fork off in this process, with EAGAIN.
RUNTIME_FUNCTION g_probe_table[1];
BYTE g_probe_code[64];
volatile LONG g_probe_step = 0;  // how far the throwaway clone got (read from it)

constexpr DWORD kProbeAddFailed = 2;
constexpr DWORD kProbeCloneFailed = 3;
constexpr DWORD kProbeCloneNoMemory = 5;
constexpr DWORD kProbeCloneQuota = 6;
constexpr DWORD kProbeEnded = 0x0F5E0DEAu;  // the parent ended a probe that did not end

// Memory a clone could not have: ENOMEM, as fork(2).
bool NoMemory(LONG status) {
  return status == static_cast<LONG>(0xC0000017) /* STATUS_NO_MEMORY */ ||
         status == static_cast<LONG>(0xC000012D) /* STATUS_COMMITMENT_LIMIT */ ||
         status == static_cast<LONG>(0xC000009A) /* STATUS_INSUFFICIENT_RESOURCES */;
}
// A quota (a job's active-process limit gives STATUS_QUOTA_EXCEEDED): EAGAIN,
// as Linux's RLIMIT_NPROC or pids cgroup.
bool OverQuota(LONG status) { return status == static_cast<LONG>(0xC0000044); }

[[noreturn]] void CloneProbeChild(CloneFn clone) {
  EmptyWaitTable();
  ResetStaleCloneLocks();
  g_probe_step = 1;
  g_probe_table[0].BeginAddress = 0;
#if defined(__x86_64__) || defined(_M_X64)
  g_probe_table[0].EndAddress = 16;  // an ARM64 entry has no end: the unwind data gives the length
#endif
  g_probe_table[0].UnwindData = 32;
  if (!RtlAddFunctionTable(g_probe_table, 1, reinterpret_cast<DWORD64>(g_probe_code))) {
    TerminateProcess(GetCurrentProcess(), kProbeAddFailed);
  }
  RtlDeleteFunctionTable(g_probe_table);
  g_probe_step = 2;
  RtlProcessInformation info{};
  info.length = sizeof(info);
  const LONG status = clone(0, nullptr, nullptr, nullptr, &info);
  if (status == kStatusProcessCloned) TerminateProcess(GetCurrentProcess(), 0);
  if (status < 0) {
    TerminateProcess(GetCurrentProcess(), NoMemory(status)    ? kProbeCloneNoMemory
                                          : OverQuota(status) ? kProbeCloneQuota
                                                              : kProbeCloneFailed);
  }
  TerminateProcess(GetCurrentProcess(), 0);  // the clone ends on its own, at once
  for (;;) {}
}

// The file that says a clone works: named by ntdll's build (link time and
// size), this gesher-base's build (its image's link time) and the
// architecture. The folder is the user's local application data, read once
// before the first fork, outside the fork set (PrepareFork), from the
// user's profile rather than the environment the app can change.
std::wstring g_clone_check_file;
bool g_clone_check_prepared = false;

DWORD ImageStamp(const void* base) {
  const auto* image = static_cast<const BYTE*>(base);
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
  return reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew)->FileHeader.TimeDateStamp;
}

void PrepareCloneCheckFile() {
  if (g_clone_check_prepared) return;
  g_clone_check_prepared = true;
  PWSTR local = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &local)) || local == nullptr) {
    if (local != nullptr) CoTaskMemFree(local);
    return;
  }
  const std::wstring root = local;
  CoTaskMemFree(local);
  const auto* ntdll = reinterpret_cast<const BYTE*>(GetModuleHandleW(L"ntdll.dll"));
  HMODULE self = nullptr;
  if (ntdll == nullptr || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                              reinterpret_cast<LPCWSTR>(&g_clone_check_file), &self)) {
    return;
  }
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(ntdll);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(ntdll + dos->e_lfanew);
#if defined(__x86_64__) || defined(_M_X64)
  const wchar_t* arch = L"x64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  const wchar_t* arch = L"arm64";
#else
  const wchar_t* arch = L"other";
#endif
  wchar_t name[96];
  swprintf(name, 96, L"ntdll-%08lx-%08lx-gesher-%08lx-%ls.ok", static_cast<unsigned long>(nt->FileHeader.TimeDateStamp),
           static_cast<unsigned long>(nt->OptionalHeader.SizeOfImage), static_cast<unsigned long>(ImageStamp(self)),
           arch);
  g_clone_check_file = root + L"\\Gesher\\clone-check\\" + name;
}

void RememberCloneWorks() {
  const std::wstring& file = g_clone_check_file;
  if (file.empty()) return;
  const size_t dir_end = file.rfind(L'\\');
  CreateDirectoryW(file.substr(0, file.rfind(L'\\', dir_end - 1)).c_str(), nullptr);  // ...\Gesher
  CreateDirectoryW(file.substr(0, dir_end).c_str(), nullptr);
  HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

void SayForkOff(const char* why) {
  char text[256];
  const int n = snprintf(text, sizeof(text),
                         "gesher: fork is turned off in this process: a cloned process %s; fork fails with EAGAIN\n",
                         why);
  DWORD written = 0;
  if (n > 0) WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(n), &written, nullptr);
}

// Whether a child of this process can work (above). Called with the fork set
// held. A forked child has its parent's result (the same ntdll).
int g_clone_works = -1;  // -1 not known yet, 0 no, 1 yes
// When the check last could not make its second copy for want of room (a
// process or memory limit): forks go on without it for a while.
ULONGLONG g_clone_check_deferred_at = 0;
bool g_clone_check_deferred = false;
constexpr ULONGLONG kCloneCheckRetryMs = 30000;

bool CloneWorks(CloneFn clone) {
  FindCloneLocks();
  if (g_clone_works >= 0) return g_clone_works != 0 || (errno = EAGAIN, false);
  if (!g_clone_check_file.empty() && GetFileAttributesW(g_clone_check_file.c_str()) != INVALID_FILE_ATTRIBUTES) {
    g_clone_works = 1;
    return true;
  }
  if (g_clone_check_deferred && GetTickCount64() - g_clone_check_deferred_at < kCloneCheckRetryMs) return true;
  g_probe_step = 0;
  RtlProcessInformation info{};
  info.length = sizeof(info);
  const LONG status = clone(0, nullptr, nullptr, nullptr, &info);
  if (status == kStatusProcessCloned) CloneProbeChild(clone);
  if (status < 0) {
    // Not a property of the system: the fork's own clone would fail the same
    // way (one copy, as this one). Nothing is kept.
    return errno = NoMemory(status) ? ENOMEM : EAGAIN, false;
  }
  CloseHandle(info.thread);
  DWORD code = STILL_ACTIVE;
  LONG step = 0;
  if (WaitForSingleObject(info.process, 15000) != WAIT_OBJECT_0) {
    SIZE_T got = 0;
    ReadProcessMemory(info.process, const_cast<LONG*>(&g_probe_step), &step, sizeof(step), &got);
    TerminateProcess(info.process, kProbeEnded);
    WaitForSingleObject(info.process, 5000);
  }
  // Its own code if it ended by itself, even right at the bound.
  GetExitCodeProcess(info.process, &code);
  CloseHandle(info.process);
  if (code == 0) {
    g_clone_works = 1;
    g_clone_check_deferred = false;
    RememberCloneWorks();
    return true;
  }
  if (code == kProbeCloneNoMemory || code == kProbeCloneQuota) {
    // The first copy worked (a function table added); a second copy did not
    // fit within this process's limits (memory, a job's process count). The
    // fork itself needs one copy, not two: it goes on, unchecked at the
    // second level (Server 2022's stale locks are repaired either way), and
    // the check runs again after a while. Nothing is kept.
    g_clone_check_deferred = true;
    g_clone_check_deferred_at = GetTickCount64();
    return true;
  }
  if (code == kProbeAddFailed) {
    SayForkOff("cannot add function tables");
  } else if (code == kProbeCloneFailed) {
    SayForkOff("cannot clone again");
  } else if (code == kProbeEnded && step == 1) {
    SayForkOff("hangs adding function tables (an ntdll lock the clone left held)");
  } else if (code == kProbeEnded && step == 2) {
    SayForkOff("hangs cloning again (an ntdll lock the clone left held)");
  } else {
    // It never got to the checks (a loaded machine, say): nothing proven.
    return errno = EAGAIN, false;
  }
  g_clone_works = 0;
  return errno = EAGAIN, false;
}

// Object types a clone must not share with this process: the thread pool's
// worker factory and its completion ports and wait packets (which would run
// the child's work on this process's threads), ALPC ports (this process's
// connections to system services) and the graphics kernel's objects.
bool Excluded(const std::wstring& type) {
  static const wchar_t* const kTypes[] = {
      L"TpWorkerFactory", L"IoCompletion", L"IoCompletionReserve", L"WaitCompletionPacket",
      L"ALPC Port", L"EtwRegistration", L"EtwConsumer"};
  for (const wchar_t* t : kTypes) {
    if (type == t) return true;
  }
  return type.rfind(L"Dxgk", 0) == 0 || type.rfind(L"Composition", 0) == 0;
}

std::wstring TypeName(HANDLE handle) {
  static auto query = reinterpret_cast<QueryObjectFn>(Ntdll("NtQueryObject"));
  alignas(8) BYTE buffer[1024];
  ULONG size = 0;
  // ObjectTypeInformation (2): PUBLIC_OBJECT_TYPE_INFORMATION, a UNICODE_STRING first.
  if (query == nullptr || query(handle, 2, buffer, sizeof(buffer), &size) < 0) return L"";
  const auto* name = reinterpret_cast<const UNICODE_STRING*>(buffer);
  return std::wstring(name->Buffer, name->Length / sizeof(wchar_t));
}

// A handle made inheritable for a clone, with what identifies its object
// while it stays open: its type and granted access.
struct Changed {
  HANDLE value;
  ULONG type_index;
  ACCESS_MASK access;
};

bool Snapshot(std::vector<BYTE>* buffer) {
  static auto query = reinterpret_cast<QueryProcessFn>(Ntdll("NtQueryInformationProcess"));
  if (query == nullptr) return errno = ENOSYS, false;
  buffer->resize(64 * 1024);
  for (;;) {
    ULONG size = 0;
    LONG status = query(GetCurrentProcess(), 51, buffer->data(), static_cast<ULONG>(buffer->size()),
                        &size);
    if (status >= 0) return true;
    if (status != static_cast<LONG>(0xC0000004) /* STATUS_INFO_LENGTH_MISMATCH */ ||
        buffer->size() > (64u << 20)) {
      return errno = ENOMEM, false;
    }
    buffer->resize(std::max<size_t>(buffer->size() * 2, size + 4096));
  }
}

// In a forked child: the handle values it had when the clone returned, all
// of them inherited (sorted). A handle a parent's thread opened after the
// snapshot that made handles inheritable is not among them.
std::vector<HANDLE> g_fork_inherited;

void RecordInheritedHandles() {
  std::vector<BYTE> buffer;
  g_fork_inherited.clear();
  if (!Snapshot(&buffer)) return;
  const auto* snapshot = reinterpret_cast<const HandleSnapshot*>(buffer.data());
  g_fork_inherited.reserve(static_cast<size_t>(snapshot->count));
  for (ULONG_PTR i = 0; i < snapshot->count; ++i) g_fork_inherited.push_back(snapshot->handles[i].value);
  std::sort(g_fork_inherited.begin(), g_fork_inherited.end());
}

// The handles made inheritable for a clone, to be given back their flag.
bool InheritAllHandles(std::vector<Changed>* changed) {
  std::vector<BYTE> buffer;
  if (!Snapshot(&buffer)) return false;
  const auto* snapshot = reinterpret_cast<const HandleSnapshot*>(buffer.data());
  std::vector<std::pair<ULONG, bool>> types;  // type index -> excluded
  for (ULONG_PTR i = 0; i < snapshot->count; ++i) {
    const HandleEntry& entry = snapshot->handles[i];
    if ((entry.attributes & kObjInherit) != 0) continue;
    // The spawn broker's pipe instances stay the root's: a clone holding one
    // would keep it open after the root ends, and a request would wait there.
    if (gesher::IsBrokerHandle(entry.value)) continue;
    bool excluded = false, known = false;
    for (const auto& t : types) {
      if (t.first == entry.type_index) excluded = t.second, known = true;
    }
    if (!known) {
      excluded = Excluded(TypeName(entry.value));
      types.emplace_back(entry.type_index, excluded);
    }
    if (excluded) continue;
    if (SetHandleInformation(entry.value, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
      changed->push_back({entry.value, entry.type_index, entry.granted_access});
    }
  }
  return true;
}

// Gives each handle back its flag if the value still names an object of the
// same type and access: another thread may have closed one meanwhile and
// opened another, inheritable on purpose, at the same value. (Comparing the
// objects themselves would cost a duplicate of every handle.)
void RestoreHandles(const std::vector<Changed>& changed) {
  if (changed.empty()) return;
  std::vector<BYTE> buffer;
  if (!Snapshot(&buffer)) {
    for (const Changed& c : changed) SetHandleInformation(c.value, HANDLE_FLAG_INHERIT, 0);
    return;
  }
  const auto* snapshot = reinterpret_cast<const HandleSnapshot*>(buffer.data());
  std::unordered_map<HANDLE, const HandleEntry*> now;
  now.reserve(static_cast<size_t>(snapshot->count));
  for (ULONG_PTR i = 0; i < snapshot->count; ++i) now[snapshot->handles[i].value] = &snapshot->handles[i];
  for (const Changed& c : changed) {
    auto it = now.find(c.value);
    if (it == now.end() || it->second->type_index != c.type_index ||
        it->second->granted_access != c.access) {
      continue;
    }
    SetHandleInformation(c.value, HANDLE_FLAG_INHERIT, 0);
  }
}

// Gesher's own spawns hold this shared around CreateProcess (they pass
// explicit handle lists anyway); a fork holds it exclusively while every
// handle is inheritable.
SRWLOCK g_spawn_lock = SRWLOCK_INIT;

// The parent's references to its forked children's mailboxes: the child
// opens the same named objects, and a signal sent before it does waits there.
struct ChildMailbox {
  DWORD pid;
  HANDLE section;
  HANDLE event;
};
std::mutex g_child_mailboxes_mutex;
std::vector<ChildMailbox> g_child_mailboxes;

void PrepareChildMailbox(DWORD pid, HANDLE process) {
  HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      sizeof(Mailbox), MailboxName(pid).c_str());
  if (section == nullptr) return;
  if (auto* mailbox = static_cast<Mailbox*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Mailbox)))) {
    ClaimMailbox(mailbox, CreationTime(process), true);
    UnmapViewOfFile(mailbox);
  }
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, EventName(pid).c_str());
  // g_child_mailboxes_mutex is in the fork set, which the caller holds.
  g_child_mailboxes.push_back({pid, section, event});
}

}  // namespace

GESHER_FORK_LOCK(gesher::kForkOrderProcess, std::mutex, g_child_mailboxes_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderProcess, std::mutex, g_mailbox_mutex);

namespace gesher {

void AcquireSpawnLock() { AcquireSRWLockShared(&g_spawn_lock); }
void ReleaseSpawnLock() { ReleaseSRWLockShared(&g_spawn_lock); }

bool InForkedChild() { return g_forked_child.load(std::memory_order_acquire); }

void PrepareFork() { PrepareCloneCheckFile(); }

bool InheritedAtFork(HANDLE handle) {
  return handle != nullptr && InForkedChild() &&
         std::binary_search(g_fork_inherited.begin(), g_fork_inherited.end(), handle);
}

bool UsesForkExitCodes() { return InForkedChild() || g_fork_exit_codes; }

DWORD SignalExitCode(int sig) {
  return UsesForkExitCodes() ? ForkSignalExitCode(sig) : 128 + static_cast<DWORD>(sig);
}

bool IsForkedChild(DWORD pid) {
  HANDLE section = OpenFileMappingW(FILE_MAP_READ, FALSE, MailboxName(pid).c_str());
  if (section == nullptr) return false;
  bool forked = false;
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (auto* mailbox = static_cast<Mailbox*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, sizeof(Mailbox)))) {
    forked = mailbox->forked != 0 && process != nullptr && mailbox->owner_created == CreationTime(process);
    UnmapViewOfFile(mailbox);
  }
  if (process != nullptr) CloseHandle(process);
  CloseHandle(section);
  return forked;
}

void SetExecForward(DWORD pid) { g_exec_forward.store(pid, std::memory_order_release); }

void ForgetChildMailbox(DWORD pid) {
  ForgetForkedChild(pid);
  std::lock_guard<std::mutex> lock(g_child_mailboxes_mutex);
  for (auto it = g_child_mailboxes.begin(); it != g_child_mailboxes.end(); ++it) {
    if (it->pid != pid) continue;
    if (it->section != nullptr) CloseHandle(it->section);
    if (it->event != nullptr) CloseHandle(it->event);
    g_child_mailboxes.erase(it);
    return;
  }
}

int CloneProcess(HANDLE* process, DWORD* pid) {
  static auto clone = reinterpret_cast<CloneFn>(Ntdll("RtlCloneUserProcess"));
  if (clone == nullptr) return errno = ENOSYS, -1;
  // The child's address-wait table must be emptied, and can be only when its
  // layout checks out (above).
  if (!WaitTableUsable()) return errno = EAGAIN, -1;
  // A child that could not use ntdll after the clone would hang (above).
  if (!CloneWorks(clone)) return -1;
  std::vector<Changed> changed;
  changed.reserve(1024);
  AcquireSRWLockExclusive(&g_spawn_lock);
  if (!InheritAllHandles(&changed)) {
    int error = errno;
    RestoreHandles(changed);
    ReleaseSRWLockExclusive(&g_spawn_lock);
    return errno = error, -1;
  }
  RtlProcessInformation info{};
  info.length = sizeof(info);
  LONG status = clone(kCloneInheritHandles, nullptr, nullptr, nullptr, &info);
  if (status == kStatusProcessCloned) {
    // First: no wake in the child may go to a parent's waiter, and none of
    // ntdll's clone locks may stay held (above).
    EmptyWaitTable();
    ResetStaleCloneLocks();
    // Before the child opens any handle of its own.
    RecordInheritedHandles();
    g_forked_child.store(true, std::memory_order_release);
    ResetMainThreadWinTidAfterFork();
    // The child's copies: their own flags again, at the same values.
    RestoreHandles(changed);
    InitializeSRWLock(&g_spawn_lock);
    // The parent's references to its own children's mailboxes are not ours.
    for (ChildMailbox& m : g_child_mailboxes) {
      if (m.section != nullptr) CloseHandle(m.section);
      if (m.event != nullptr) CloseHandle(m.event);
    }
    g_child_mailboxes.clear();
    return 0;
  }
  RestoreHandles(changed);
  ReleaseSRWLockExclusive(&g_spawn_lock);
  if (status < 0) {
    // Memory: ENOMEM as fork(2); a quota (a job's process limit) and anything
    // else EAGAIN.
    return errno = NoMemory(status) ? ENOMEM : EAGAIN, -1;
  }
  CloseHandle(info.thread);
  *process = info.process;
  *pid = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(info.client_id.UniqueProcess));
  // Before fork returns: a signal the parent sends the new pid at once waits
  // in this mailbox until the child watches it.
  PrepareChildMailbox(*pid, *process);
  // A forked descendant of the broker's root (spawn_broker.cc).
  RegisterForkedChild(*pid, *process);
  return 1;
}

bool ReinitializeAfterFork() {
  // IMM32's thread-attach code reads the session's win32k shared memory,
  // which a clone does not map: every thread the child starts would fault
  // there. The child has no windows; IMM32 needs no per-thread state in it.
  if (HMODULE imm = GetModuleHandleW(L"imm32.dll")) DisableThreadLibraryCalls(imm);
  // The parent's mailbox view is shared memory: the child must not take the
  // parent's signals. Its own mailbox is named by its own pid.
  if (g_mailbox) UnmapViewOfFile(g_mailbox);
  if (g_mailbox_section) CloseHandle(g_mailbox_section);
  if (g_mailbox_event) CloseHandle(g_mailbox_event);
  g_mailbox = nullptr; g_mailbox_section = g_mailbox_event = nullptr;
  g_mailbox_wait = nullptr; g_protected_mailbox = false;
  if (usb_storage::ProtectedRuntimeEnabled()) {
    usb_storage::ProtectedStartupResources resources;
    if (usb_storage::ProtectedRuntimeAfterFork(&resources) != ERROR_SUCCESS) return false;
    struct CloseResource {
      usb_storage::ProtectedStartupResources& value;
      ~CloseResource() {
        for (const uint64_t handle : {value.signal_section, value.signal_event, value.standard_handles[0],
            value.standard_handles[1], value.standard_handles[2], value.block_pipe, value.block_gate, value.block_revoked})
          if (handle) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)));
      }
    } owned{resources};
    // A clone retains its actual file/USB open descriptions. Initialization
    // supplies only this child's new authenticated signal and logging route.
    if (resources.standard_handles[0] || resources.standard_handles[1] || resources.standard_handles[2] ||
        resources.block_pipe || resources.block_gate || resources.block_revoked ||
        gesher_install_protected_signal_resources(reinterpret_cast<HANDLE>(resources.signal_section),
            reinterpret_cast<HANDLE>(resources.signal_event)) != ERROR_SUCCESS) return false;
    InterlockedExchange(&g_mailbox->forked, 1);
  } else if (!OpenMailbox(false)) return false;
  // Its limits, inherited with the clone's memory, in force again; its own
  // children's usage starts at zero (Linux's fork).
  RearmResourceLimitsAfterFork();
  // The child's own ptrace state (ADR 0093): its section, named by its pid,
  // with the dumpable flag the parent had at the clone and no tracer or
  // ptracer exception, and its own guard, so that a tracer can stop it from
  // the moment fork returns in it. This is the executable's copy of
  // gesher-base, the one that owns the guard; the child is ready only once
  // the guard really runs.
  return gesher::ptrace::GuardRunning();
}

}  // namespace gesher
