// gesher bionic shim: signals, as far as Windows allows.
//
// Windows has no signals. The shim keeps bionic's model for the .so's own
// use of them, entirely in user space and separate from gesher-base's and
// ART's signal handling (libsigchain): sigaction installs a System V handler
// in the shim's table; masks are per thread; raise, kill, pthread_kill,
// tgkill and tkill generate signals, and handlers run on a thread that does
// not block them.
//
//  - raise(sig), kill(getpid(), sig), pthread_kill(pthread_self(), sig) and
//    tgkill(getpid(), gettid(), sig) run the handler on the calling thread
//    before returning, as on Linux.
//  - A signal sent to another thread (pthread_kill, or tgkill/tkill with that
//    thread's gettid() ID, also as raw syscalls), or to the process while the
//    caller blocks it, is pending: the target runs it at its next delivery
//    point, i.e. when it lowers its mask (sigprocmask, pthread_sigmask,
//    sigsuspend) or enters a sleep or poll through the shim (nanosleep,
//    usleep, sleep, poll, select, epoll_wait, pause). A target running
//    translated ARM64 code is also stopped at the translator's next block
//    boundary to take it, as the kernel interrupts user code. A thread-
//    directed signal the target does not block also interrupts its futex wait
//    (syscall(2) FUTEX_WAIT*: the handler runs, then an untimed wait restarts
//    if the handlers have SA_RESTART, else, and always for a timed wait as
//    the kernel's -ERESTART_RESTARTBLOCK, it fails with EINTR) and the shim's
//    pthread waits (mutex, condition variable, join, once: a spurious wake
//    after the handler). It cannot
//    interrupt x86-64 code or other blocking calls, which take it at their
//    next delivery point. A handler of translated code leaves the
//    interrupted code's FPCR/FPSR as they were, as sigreturn does.
//  - sigwait/sigwaitinfo/sigtimedwait take pending signals. A handler for an
//    unblocked signal outside the set interrupts sigwaitinfo/sigtimedwait;
//    Android's sigwait retries.
//  - Ordinary kill() of another process uses gesher-base's existing mailbox.
//    Remote RT kill and queued-value sends return ENOSYS before that bitmap
//    transport. Ordinary external signals and SIGCHLD are pending if every
//    thread blocks them, to a thread waiting in sigsuspend/pause/a sleep (which
//    then returns EINTR), else on the shim's signal thread at once.
//  - Terminating defaults still end the process (abort() for the core defaults;
//    no core-file claim). Local default-stop delivery returns ENOSYS rather
//    than becoming termination. SIGCHLD, SIGCONT, SIGURG and SIGWINCH ignore.
//  - abort() runs a SIGABRT handler first, as bionic's does.
//  - Synchronous signals from faults (SIGSEGV, SIGBUS, SIGFPE, SIGILL,
//    SIGTRAP) in x86-64 code (and native ARM64 code on an ARM64 build) reach
//    the .so's handlers once ART's chain declines them
//    (GesherBionicFaultHook): the fault's siginfo, the faulting registers in
//    the ucontext, and the handler's changes to them applied on return.
//    Not done: faults in ARM64 code run by the x86-64 translator still end
//    the process with the translator's "Fatal signal" report.
//  - A plain SIGALRM handler (alarm/setitimer) runs on the shim's signal
//    thread: it does not interrupt another thread blocked in
//    read or poll with EINTR. An SA_ONSTACK handler runs on the thread's
//    alternate signal stack (sigaltstack), as Linux builds its frame there:
//    a host handler's own stack pointer is switched (gesher_call_on_stack), and
//    an ARM64 handler run by the x86-64 translator runs with its guest stack
//    pointer there (gesher_arm64_signal_stack). "On the alternate stack"
//    (SS_ONSTACK, EPERM for a change, a nested signal staying there, leaving
//    it by siglongjmp) follows the interrupted code's stack pointer, the
//    guest's for translated code (gesher/signal_stack.h). SA_SIGINFO handlers
//    get the record's siginfo and a ucontext with the thread's actual
//    registers at the delivery point (BionicUcontext below); an ARM64 handler
//    run by the x86-64 translator gets Bionic's arm64 ucontext with the guest
//    registers there (A64Ucontext, from gesher_arm64.dll). On a thread with
//    no guest code under way, such a delivery returns ENOSYS and the signal
//    stays pending.
//  - SIGRTMIN is bionic's: 32 + __SIGRT_RESERVED (10) = 42; SIGRTMAX is 64.

#include "shim_internal.h"

#include <gesher/arm64_runtime.h>
#include <gesher/bionic_shim.h>
#include <gesher/elf_loader.h>
#include <gesher/fault_hook.h>
#include <gesher/fork.h>
#include <gesher/futex_interrupt.h>
#include <gesher/pending_signals.h>
#include <gesher/robust_futex.h>
#include <gesher/signal_stack.h>
#include <unistd.h>
#include <gesher/clocks.h>
#include <gesher/resume.h>
#include <gesher/tid.h>
#include <gesher/timerfd.h>

#include <windows.h>

#include <errno.h>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

// gesher-base's mailbox hook (compat/posix/src/process.cc): signals from
// other processes go to it first.
extern "C" int (*gesher_signal_hook)(int sig, int sender_pid);

namespace gesher::bionic {

// Use the same guest-aware thread bootstrap and TLS/exit cleanup as pthread_create.
extern "C" int BIONIC_SYSV gesher_bionic_pthread_create(
    bionic_pthread_t*, const bionic_pthread_attr_t*, void* (BIONIC_SYSV*)(void*), void*);

namespace {

constexpr int kNsig = 65;  // signals 1..64
// Android 16 Bionic reserves kernel realtime signals 32..41 for its runtime.
// Public SIGRTMIN/SIGRTMAX call these exports rather than expose kernel bounds.
constexpr int kSigrtMin = 32 + 10;
constexpr uintptr_t kSigDfl = 0, kSigIgn = 1;
constexpr int kSaSiginfo = 4, kSaOnstack = 0x08000000, kSaNodefer = 0x40000000;
constexpr uint32_t kSaResethand = 0x80000000u;
constexpr int kSaRestart = 0x10000000;
constexpr int kSigBlock = 0, kSigUnblock = 1, kSigSetmask = 2;
constexpr int kSigkill = 9, kSigstop = 19, kSigabrt = 6;
constexpr int kSigalrm = 14;
constexpr int kSiUser = 0, kSiQueue = -1, kSiTimer = -2, kSiTkill = -6, kSiKernel = 128;

// bionic's LP64 struct sigaction.
struct BionicSigaction {
  int32_t sa_flags;
  int32_t pad;
  uintptr_t handler;
  uint64_t sa_mask;
  uintptr_t sa_restorer;
};

// Linux x86-64 siginfo_t (128 bytes), the fields set here.
// (Field names without the si_ prefix: <signal.h> defines those as macros.)
struct BionicSiginfo {
  int32_t signo;
  int32_t error;
  int32_t code;
  int32_t pad;
  int32_t pid;
  uint32_t uid;
  uint64_t value;
  uint8_t rest[128 - 32];
};
static_assert(sizeof(BionicSiginfo) == 128);

struct BionicStack {
  void* ss_sp;
  int32_t ss_flags;
  uint64_t ss_size;
};

static_assert(sizeof(BionicStack) == 24);

// Bionic's ucontext_t for the guest ABI (NDK sys/ucontext.h). The shim delivers
// a handler on the receiving thread itself, at the point where that thread
// takes the signal (raise, an unblocking mask change, sigsuspend, an
// interrupted wait). The machine context is that thread's actual register
// state there (RtlCaptureContext), as Linux reports the state at the kernel
// entry the signal interrupted; uc_sigmask is the mask the thread returns to.
// Changes a handler makes to the context are not applied on return.
#if defined(__x86_64__)
struct BionicUcontext {
  uint64_t uc_flags;
  void* uc_link;
  BionicStack uc_stack;
  int64_t gregs[23];
  void* fpregs;
  uint64_t reserved1[8];
  uint64_t uc_sigmask;
  uint8_t fpregs_mem[512];
};
static_assert(offsetof(BionicUcontext, gregs) == 40);
static_assert(offsetof(BionicUcontext, uc_sigmask) == 296);
static_assert(offsetof(BionicUcontext, fpregs_mem) == 304);
static_assert(sizeof(BionicUcontext) == 816);

enum { R8, R9, R10, R11, R12, R13, R14, R15, RDI, RSI, RBP, RBX, RDX, RAX, RCX, RSP, RIP, EFL,
       CSGSFS, ERR, TRAPNO, OLDMASK, CR2 };

void FillMachineContext(const CONTEXT& c, BionicUcontext* uc) {
  int64_t* g = uc->gregs;
  g[R8] = c.R8; g[R9] = c.R9; g[R10] = c.R10; g[R11] = c.R11;
  g[R12] = c.R12; g[R13] = c.R13; g[R14] = c.R14; g[R15] = c.R15;
  g[RDI] = c.Rdi; g[RSI] = c.Rsi; g[RBP] = c.Rbp; g[RBX] = c.Rbx;
  g[RDX] = c.Rdx; g[RAX] = c.Rax; g[RCX] = c.Rcx; g[RSP] = c.Rsp;
  g[RIP] = c.Rip;
  g[EFL] = c.EFlags;
  g[CSGSFS] = static_cast<int64_t>(c.SegCs) | (static_cast<int64_t>(c.SegGs) << 16) |
              (static_cast<int64_t>(c.SegFs) << 32);
  // CONTEXT.FltSave is an FXSAVE image, as _libc_fpstate is.
  static_assert(sizeof(uc->fpregs_mem) == sizeof(c.FltSave));
  memcpy(uc->fpregs_mem, &c.FltSave, sizeof(uc->fpregs_mem));
  uc->fpregs = uc->fpregs_mem;
}

// A fault's trap frame: the exception vector, its error code and, for a page
// fault, CR2 (gesher/fault_hook.h).
void FillFaultContext(const gesher_fault& fault, BionicUcontext* uc) {
  uc->gregs[ERR] = static_cast<int64_t>(fault.err);
  uc->gregs[TRAPNO] = static_cast<int64_t>(fault.trapno);
  if (fault.trapno == 14) uc->gregs[CR2] = reinterpret_cast<int64_t>(fault.addr);
}

// sigreturn: the frame's registers go back to the interrupted code. Of the
// flags, only those Linux lets user code change (FIX_EFLAGS: AC, OF, DF, TF,
// SF, ZF, AF, PF, CF, RF); the segment registers stay.
void ApplyMachineContext(const BionicUcontext& uc, CONTEXT* c) {
  const int64_t* g = uc.gregs;
  c->R8 = g[R8]; c->R9 = g[R9]; c->R10 = g[R10]; c->R11 = g[R11];
  c->R12 = g[R12]; c->R13 = g[R13]; c->R14 = g[R14]; c->R15 = g[R15];
  c->Rdi = g[RDI]; c->Rsi = g[RSI]; c->Rbp = g[RBP]; c->Rbx = g[RBX];
  c->Rdx = g[RDX]; c->Rax = g[RAX]; c->Rcx = g[RCX]; c->Rsp = g[RSP];
  c->Rip = g[RIP];
  constexpr DWORD kUserFlags = 0x50dd5;
  c->EFlags = (c->EFlags & ~kUserFlags) | (static_cast<DWORD>(g[EFL]) & kUserFlags);
  if (uc.fpregs != nullptr) {
    memcpy(&c->FltSave, uc.fpregs, sizeof(c->FltSave));
    c->MxCsr = c->FltSave.MxCsr;
  }
}
#endif

// Bionic's arm64 ucontext_t (the kernel's struct ucontext with its
// struct sigcontext): the native ARM64 build's own frame, and on x86-64 the
// frame of an ARM64 handler run by the translator (gesher_arm64.dll), whose
// machine context is the guest's registers where the thread takes the signal.
struct alignas(16) A64Ucontext {
  uint64_t uc_flags;
  void* uc_link;
  BionicStack uc_stack;
  uint64_t uc_sigmask;
  uint8_t padding[120];
  alignas(16) uint64_t fault_address;
  uint64_t regs[31];
  uint64_t sp;
  uint64_t pc;
  uint64_t pstate;
  alignas(16) uint8_t reserved[4096];
};
static_assert(offsetof(A64Ucontext, uc_sigmask) == 40);
static_assert(offsetof(A64Ucontext, fault_address) == 176);
static_assert(offsetof(A64Ucontext, reserved) == 464);
static_assert(sizeof(A64Ucontext) == 4560);

#if defined(__aarch64__)
using BionicUcontext = A64Ucontext;

void FillMachineContext(const CONTEXT& c, BionicUcontext* uc) {
  for (int i = 0; i < 29; ++i) uc->regs[i] = c.X[i];
  uc->regs[29] = c.Fp;
  uc->regs[30] = c.Lr;
  uc->sp = c.Sp;
  uc->pc = c.Pc;
  uc->pstate = c.Cpsr;
  // The kernel's FPSIMD record (asm/sigcontext.h fpsimd_context), then the
  // zero terminator already in place.
  struct Fpsimd {
    uint32_t magic, size, fpsr, fpcr;
    uint64_t vregs[64];
  };
  static_assert(sizeof(Fpsimd) == 528);
  Fpsimd fp{0x46508001u, sizeof(Fpsimd), c.Fpsr, c.Fpcr, {}};
  static_assert(sizeof(fp.vregs) == sizeof(c.V));
  memcpy(fp.vregs, c.V, sizeof(fp.vregs));
  memcpy(uc->reserved, &fp, sizeof(fp));
}

// The data abort's address (sigcontext.fault_address), for a fault.
void FillFaultContext(const gesher_fault& fault, BionicUcontext* uc) {
  if (fault.signo == 11 || fault.signo == 7) {  // SIGSEGV, SIGBUS
    uc->fault_address = reinterpret_cast<uint64_t>(fault.addr);
  }
}

// sigreturn: the frame's registers go back to the interrupted code; of
// PSTATE only the condition flags (NZCV), and the FPSIMD record if the frame
// still has it first in __reserved.
void ApplyMachineContext(const BionicUcontext& uc, CONTEXT* c) {
  for (int i = 0; i < 29; ++i) c->X[i] = uc.regs[i];
  c->Fp = uc.regs[29];
  c->Lr = uc.regs[30];
  c->Sp = uc.sp;
  c->Pc = uc.pc;
  constexpr DWORD kNzcv = 0xf0000000u;
  c->Cpsr = (c->Cpsr & ~kNzcv) | (static_cast<DWORD>(uc.pstate) & kNzcv);
  uint32_t head[4];
  memcpy(head, uc.reserved, sizeof(head));
  if (head[0] == 0x46508001u && head[1] == 528) {
    c->Fpsr = head[2];
    c->Fpcr = head[3];
    memcpy(c->V, uc.reserved + sizeof(head), sizeof(c->V));
  }
}
#endif

uint64_t Bit(int sig) { return uint64_t{1} << (sig - 1); }
bool Valid(int sig) { return sig >= 1 && sig < kNsig; }

struct ThreadState {
  std::atomic<uint64_t> mask{0};
  gesher::signals::Pending<BionicSiginfo> pending;
  HANDLE lifetime = nullptr;
  HANDLE retirement_wait = nullptr;
  uint32_t tid = 0;  // gettid(): the Windows thread ID, unique while the thread lives
  ~ThreadState() { if (lifetime != nullptr) CloseHandle(lifetime); }
  std::atomic<bool> any_pending{false};
  // Only this thread reads or changes it (sigaltstack, delivery).
  gesher::signals::AltStack alt_stack;
  // Signals this thread takes while it waits (sigsuspend, pause, sigwait, a
  // sleep); 0 when it does not wait. Under State::mutex.
  uint64_t waiting_for = 0;
  // The shim's own signal thread, not one of the program's.
  bool internal = false;
  // Interrupts this thread's futex and address waits (futex_interrupt.h) when
  // another thread directs a signal at it.
  gesher_futex_interrupt futex_cell = GESHER_FUTEX_INTERRUPT_INIT;
  // Another thread has directed a signal at this one: its address waits then
  // recheck once a second, for a wake that came just before they blocked.
  std::atomic<bool> directed_target{false};
};

struct PosixTimer;
struct State {
  std::mutex mutex;
  // The timer list, deadlines, pending counts and deletion state share this
  // lock with signal delivery. IDs are never reused within a process.
  PosixTimer* posix_timers = nullptr;
  int64_t next_posix_timer_id = 1;
  // ITIMER_REAL and the process-pending SIGALRM share this lock.
  PTP_TIMER real_timer = nullptr;
  int64_t real_deadline = 0;
  int64_t real_interval = 0;
  bool real_armed = false;
  std::condition_variable sent;
  BionicSigaction actions[kNsig] = {};
  gesher::signals::Pending<BionicSiginfo> process_pending;
  // By thread ID (gettid, pthread_gettid_np). An entry whose thread has
  // exited may linger until its retirement callback runs; LiveThreadLocked
  // never returns one, so a reused ID gets a fresh state.
  std::unordered_map<uint32_t, ThreadState*> threads;
};

State& S() {
  static State* s = new State();
  return *s;
}

thread_local ThreadState* t_state = nullptr;
// Whether a handler ran since DeliverAfterInterrupt began, and whether one of
// them lacks SA_RESTART (the interrupted call then fails with EINTR).
thread_local bool t_handler_ran = false;
thread_local bool t_handler_no_restart = false;

// Actual kernel-thread exit retires this exact identity without requiring a
// later unrelated signal operation. The one-shot callback owns final deletion;
// no observer can delete a state while its wait callback is queued.
void CALLBACK RetireThread(void* context, BOOLEAN) {
  auto* thread = static_cast<ThreadState*>(context);
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    auto found = S().threads.find(thread->tid);
    if (found != S().threads.end() && found->second == thread) S().threads.erase(found);
  }
  // Nonblocking unregister is required inside this wait's own callback.
  // WT_EXECUTEONLYONCE guarantees no second callback can retain the context.
  UnregisterWaitEx(thread->retirement_wait, nullptr);
  delete thread;
}

// Called under S().mutex. That same mutex prevents an already-signaled
// lifetime from retiring its context before publication is complete.
ThreadState* CreateThreadState(uint32_t tid, HANDLE lifetime) {
  auto* thread = new (std::nothrow) ThreadState();
  if (thread == nullptr) { CloseHandle(lifetime); return nullptr; }
  thread->tid = tid;
  thread->lifetime = lifetime;
  // A forked child has no thread pool (gesher/fork.h): its few threads'
  // states are kept until it exits.
  if (!gesher::InForkedChild() &&
      !RegisterWaitForSingleObject(&thread->retirement_wait, lifetime, RetireThread,
                                   thread, INFINITE, WT_EXECUTEONLYONCE)) {
    delete thread;
    return nullptr;
  }
  S().threads.insert_or_assign(tid, thread);
  return thread;
}

// Under S().mutex: the state of the live thread `tid`, or nullptr. A state
// left by an exited thread whose ID Windows has since reused is unlinked
// here; its retirement callback still deletes it.
ThreadState* LiveThreadLocked(uint32_t tid) {
  auto found = S().threads.find(tid);
  if (found == S().threads.end()) return nullptr;
  if (WaitForSingleObject(found->second->lifetime, 0) == WAIT_TIMEOUT) return found->second;
  S().threads.erase(found);
  return nullptr;
}

// Under S().mutex: the calling thread's state, made on first use.
ThreadState* SelfLocked() {
  if (t_state == nullptr) {
    const uint32_t tid = GetCurrentThreadId();
    if (ThreadState* found = LiveThreadLocked(tid)) {
      t_state = found;
    } else {
      HANDLE lifetime = nullptr;
      if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &lifetime,
                           THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0)) return nullptr;
      t_state = CreateThreadState(tid, lifetime);
    }
  }
  return t_state;
}

ThreadState* Self() {
  if (t_state == nullptr) {
    std::lock_guard<std::mutex> lock(S().mutex);
    SelfLocked();
  }
  return t_state;
}

void Pop(gesher::signals::Pending<BionicSiginfo>& queue, int sig, BionicSiginfo* info) {
  if (!queue.Pop(sig, info) && info != nullptr) info->signo = sig;
}

bool DefaultIgnores(int sig) { return sig == 17 || sig == 18 || sig == 23 || sig == 28; }
bool DefaultStops(int sig) { return sig == 19 || sig == 20 || sig == 21 || sig == 22; }
bool DefaultDumpsCore(int sig) {
  return sig == 3 || sig == 4 || sig == 5 || sig == 6 || sig == 7 || sig == 8 || sig == 11 ||
         sig == 24 || sig == 25 || sig == 31;
}

const char* const kNames[kNsig] = {
    nullptr, "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS", "FPE", "KILL", "USR1", "SEGV",
    "USR2", "PIPE", "ALRM", "TERM", "STKFLT", "CHLD", "CONT", "STOP", "TSTP", "TTIN", "TTOU",
    "URG", "XCPU", "XFSZ", "VTALRM", "PROF", "WINCH", "IO", "PWR", "SYS"};
const char* const kDescriptions[kNsig] = {
    nullptr, "Hangup", "Interrupt", "Quit", "Illegal instruction", "Trace/breakpoint trap",
    "Aborted", "Bus error", "Floating point exception", "Killed", "User signal 1",
    "Segmentation fault", "User signal 2", "Broken pipe", "Alarm clock", "Terminated",
    "Stack fault", "Child exited", "Continue", "Stopped (signal)", "Stopped",
    "Stopped (tty input)", "Stopped (tty output)", "Urgent I/O condition", "CPU time limit exceeded",
    "File size limit exceeded", "Virtual timer expired", "Profiling timer expired",
    "Window size changed", "I/O possible", "Power failure", "Bad system call"};

// Where a guest (arm64) thread was when it raised a fatal signal or called
// abort(): gesher_arm64.dll prints its registers and backtrace, as debuggerd
// would. Nothing on an x86-64 thread or without the DLL.
void PrintGuestState() {
  HMODULE dll = GetModuleHandleA("gesher_arm64.dll");
  if (dll == nullptr) return;
  auto print = reinterpret_cast<void (*)()>(
      reinterpret_cast<void*>(GetProcAddress(dll, "gesher_arm64_print_guest_state")));
  if (print != nullptr) print();
}

#if defined(__x86_64__)
// gesher_arm64.dll's view of the calling thread's guest (ARM64) registers.
// `gesher_arm64_guest_context(sc)` fills the kernel's arm64 struct sigcontext
// at `sc` (fault_address .. __reserved, with an FPSIMD record) with the
// registers of the guest code that is running on this thread or called the
// host function it is in, and returns nonzero; it returns 0 on a thread with
// no guest code under way (nothing written; `sc` may be nullptr to ask).
// `gesher_arm64_interrupt_thread(tid)` makes thread `tid`'s running guest code
// stop at its next block boundary and take its pending signals there, as the
// kernel interrupts a thread running user code; 0 if it runs none.
// `gesher_arm64_guest_fp(restore, state)` saves (0) or restores (1) the FPCR
// and FPSR of that guest code, which Linux restores at sigreturn.
// `gesher_arm64_guest_sp(sp)` reports the stack pointer of the guest code
// that called into the host on this thread (0: none), and
// `gesher_arm64_signal_stack(enter, low, high, saved)` runs the next guest
// code entered on this thread on the alternate stack [low, high) (enter 1)
// or puts back what `saved` kept (enter 0): SA_ONSTACK for a guest handler.
using GuestContextFn = int (*)(void* sigcontext);
using GuestInterruptFn = int (*)(uint32_t tid);
using GuestFpFn = int (*)(int restore, uint32_t* state);
using GuestSpFn = int (*)(uint64_t* sp);
using GuestSignalStackFn = int (*)(int enter, uint64_t low, uint64_t high, uint64_t* saved);
// An export of the loaded translator, looked up once (a missing one too: an
// older DLL); nullptr while no translator is loaded.
template <typename Fn>
struct TranslatorExportCache {
  std::atomic<bool> resolved{false};
  std::atomic<Fn> fn{nullptr};
};
template <typename Fn>
Fn TranslatorExport(TranslatorExportCache<Fn>* cache, const char* name) {
  if (cache->resolved.load(std::memory_order_acquire)) {
    return cache->fn.load(std::memory_order_relaxed);
  }
  if (!gesher::arm64::Available()) return nullptr;
  HMODULE dll = GetModuleHandleA("gesher_arm64.dll");
  Fn fn = dll != nullptr ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(dll, name)))
                         : nullptr;
  cache->fn.store(fn, std::memory_order_relaxed);
  cache->resolved.store(true, std::memory_order_release);
  return fn;
}
TranslatorExportCache<GuestContextFn> g_guest_context;
TranslatorExportCache<GuestInterruptFn> g_guest_interrupt;
TranslatorExportCache<GuestFpFn> g_guest_fp;
TranslatorExportCache<GuestSpFn> g_guest_sp;
TranslatorExportCache<GuestSignalStackFn> g_guest_signal_stack;

bool IsGuestHandler(const BionicSigaction& act) {
  return act.handler != kSigDfl && act.handler != kSigIgn &&
         gesher::arm64::IsGuestCode(reinterpret_cast<const void*>(act.handler));
}
bool GuestContextAvailable() {
  GuestContextFn fn = TranslatorExport(&g_guest_context, "gesher_arm64_guest_context");
  return fn != nullptr && fn(nullptr) != 0;
}
bool GuestFp(int restore, uint32_t* state) {
  GuestFpFn fn = TranslatorExport(&g_guest_fp, "gesher_arm64_guest_fp");
  return fn != nullptr && fn(restore, state) != 0;
}
void InterruptGuestThread(uint32_t tid) {
  GuestInterruptFn fn = TranslatorExport(&g_guest_interrupt, "gesher_arm64_interrupt_thread");
  if (fn != nullptr) fn(tid);
}
bool GuestSp(uint64_t* sp) {
  GuestSpFn fn = TranslatorExport(&g_guest_sp, "gesher_arm64_guest_sp");
  return fn != nullptr && fn(sp) != 0;
}
#else
void InterruptGuestThread(uint32_t) {}
#endif

// Whether this thread runs on its alternate signal stack: its own stack
// pointer, or the translated guest code's that called into the host.
bool OnAltStack(const gesher::signals::AltStack& alt) {
  if (alt.On(reinterpret_cast<uintptr_t>(__builtin_frame_address(0)))) return true;
#if defined(__x86_64__)
  uint64_t guest_sp = 0;
  if (GuestSp(&guest_sp) && alt.On(guest_sp)) return true;
#endif
  return false;
}

// MINSIGSTKSZ of the calling code's ABI: arm64's 5120 for a native ARM64
// build or translated ARM64 code, x86-64's 2048 otherwise.
size_t MinSigstksz() {
#if defined(__x86_64__)
  uint64_t guest_sp = 0;
  return GuestSp(&guest_sp) ? 5120 : 2048;
#else
  return 5120;
#endif
}

[[noreturn]] void Terminate(int sig) {
  std::fprintf(stderr, "gesher bionic: signal %d (SIG%s) with its default action: terminating\n",
               sig, sig < 32 && kNames[sig] ? kNames[sig] : "RT");
  if (DefaultDumpsCore(sig)) PrintGuestState();
  // A forked child ends as Linux ends a process a signal kills: no stdio
  // flush (its buffers are copies of the parent's), no exit work, and an exit
  // code its parent reads as that signal (ADR 0092). Elsewhere stdio is
  // flushed while the other threads still run: after the walk below one of
  // them, stopped for good, could hold a stream's lock.
  const bool forked = gesher::InForkedChild();
  if (!forked) {
    std::fflush(stdout);
    std::fflush(stderr);
  }
  const DWORD status = forked ? gesher::ForkSignalExitCode(sig) : gesher::SignalExitCode(sig);
  // The kernel walks every thread's robust futex list as the signal ends it.
  gesher::RobustListProcessExit(status);
  if (forked) TerminateProcess(GetCurrentProcess(), status);
  if (DefaultDumpsCore(sig) && !gesher::UsesForkExitCodes()) std::abort();
  ExitProcess(status);
}

// Queueing and synchronous sigwait do not request a handler frame. Validate
// this boundary only when an action would actually run. A disabled alternate
// stack does not select an alternate-stack delivery path.
bool ActionSupported(ThreadState* self, int sig, const BionicSigaction& act) {
  if (act.handler == kSigIgn) return true;
  if (act.handler == kSigDfl) return !DefaultStops(sig);
#if defined(__x86_64__)
  // A translated ARM64 SA_SIGINFO handler gets an ARM64 frame with the
  // guest's registers (the host CONTEXT is not that machine state). Only the
  // receiving thread knows whether it has guest code under way: a sender
  // queues the signal, and a thread with none leaves it pending.
  if ((act.sa_flags & kSaSiginfo) != 0 && self == t_state && IsGuestHandler(act) &&
      !GuestContextAvailable()) {
    return false;
  }
#else
  (void)self;
#endif
  // SA_ONSTACK is delivered on the alternate stack (Dispatch).
  return true;
}

// Claim the disposition together with the pending record under the state
// lock. A concurrent sigaction must not turn a successfully claimed ordinary
// handler into an unsupported frame after its record has been consumed.
bool ClaimActionLocked(ThreadState* self, int sig, BionicSigaction* act) {
  *act = S().actions[sig];
  if (!ActionSupported(self, sig, *act)) return false;
  if (act->handler != kSigDfl && act->handler != kSigIgn &&
      (static_cast<uint32_t>(act->sa_flags) & kSaResethand) != 0) {
    S().actions[sig] = {};
  }
  return true;
}

// A host handler's frame and call. On the alternate stack it runs there
// (gesher_call_on_stack), with its siginfo and ucontext, as Linux builds the
// frame; the machine context is the one captured where the thread took the
// signal.
struct HostFrame {
  ThreadState* self;
  int sig;
  const BionicSiginfo* info;
  const BionicSigaction* act;
  uint64_t handler_mask;
  uint64_t return_mask;
  const BionicStack* uc_stack;  // in: the saved alternate stack
  BionicStack* applied_stack;   // out: the frame's uc_stack after the handler
#if defined(__x86_64__) || defined(__aarch64__)
  const CONTEXT* context;  // SA_SIGINFO only
#endif
  // A synchronous fault (GesherBionicFaultHook): its CONTEXT takes the
  // frame's registers back, and the frame's uc_sigmask is the mask the thread
  // returns to.
  const gesher_fault* fault = nullptr;
  uint64_t applied_mask = 0;
};

void RunHostHandler(void* raw) {
  HostFrame& f = *static_cast<HostFrame*>(raw);
  const BionicSigaction& act = *f.act;
  if ((act.sa_flags & kSaSiginfo) != 0) {
    BionicUcontext frame{};
    BionicUcontext* uc = &frame;
    uc->uc_stack = *f.uc_stack;
    uc->uc_sigmask = f.return_mask;
    FillMachineContext(*f.context, uc);
    if (f.fault != nullptr) FillFaultContext(*f.fault, uc);
    BionicSiginfo copy = *f.info;
    f.self->mask = f.handler_mask;
    reinterpret_cast<void(BIONIC_SYSV*)(int, BionicSiginfo*, void*)>(act.handler)(f.sig, &copy, uc);
    *f.applied_stack = uc->uc_stack;
    if (f.fault != nullptr) {
      ApplyMachineContext(*uc, static_cast<CONTEXT*>(f.fault->context));
      f.applied_mask = uc->uc_sigmask;
    }
  } else {
    f.self->mask = f.handler_mask;
    reinterpret_cast<void(BIONIC_SYSV*)(int)>(act.handler)(f.sig);
    *f.applied_stack = *f.uc_stack;
  }
}

// `return_mask` is the mask the thread goes back to after the handler (for
// sigsuspend, the mask from before the call), reported as uc_sigmask.
void Dispatch(ThreadState* self, int sig, const BionicSiginfo& info, const BionicSigaction& act,
              const uint64_t* return_mask = nullptr) {
  if (act.handler == kSigIgn) return;
  if (act.handler == kSigDfl) {
    if (DefaultIgnores(sig)) return;
    Terminate(sig);
  }
  gesher::elf::SetupThreadTls();  // the handler is loaded code
  // Whether the call this handler interrupts restarts is decided by this
  // handler's SA_RESTART, as when Linux sets up its frame; calls interrupted
  // inside the handler (its own waits) decide their own and do not leak here.
  t_handler_ran = true;
  if ((act.sa_flags & kSaRestart) == 0) t_handler_no_restart = true;
  const bool restart_ran = t_handler_ran, restart_no_restart = t_handler_no_restart;
  uint64_t saved = self->mask;
  const uint64_t handler_mask =
      saved | act.sa_mask | ((act.sa_flags & kSaNodefer) != 0 ? 0 : Bit(sig));
  const uint64_t uc_sigmask = return_mask != nullptr ? *return_mask : saved;
  // Where the frame goes (gesher/signal_stack.h): the alternate stack for
  // SA_ONSTACK unless the interrupted code already runs on it; its uc_stack
  // is the stack as it was (SS_AUTODISARM disarms it meanwhile).
  gesher_signal_stack_fixup();
  const bool on = OnAltStack(self->alt_stack);
  const uintptr_t top = self->alt_stack.DeliveryTop((act.sa_flags & kSaOnstack) != 0, on);
  gesher::signals::SavedAltStack saved_stack;
  BionicStack uc_stack{};
  saved_stack.Save(&self->alt_stack, &uc_stack);
  BionicStack applied_stack = uc_stack;
#if defined(__x86_64__)
  // The interrupted guest code gets its FPCR/FPSR back, whatever the handler
  // set (fesetround...), as sigreturn restores them on Linux.
  uint32_t guest_fp[2];
  const bool guest = IsGuestHandler(act);
  const bool guest_fp_saved = guest && GuestFp(0, guest_fp);
  if (guest) {
    // The guest handler's own frames go on the alternate stack: the
    // translator enters it with its stack pointer there.
    uint64_t translator_saved[3];
    GuestSignalStackFn signal_stack =
        top != 0 ? TranslatorExport(&g_guest_signal_stack, "gesher_arm64_signal_stack") : nullptr;
    const bool switched =
        signal_stack != nullptr &&
        signal_stack(1, saved_stack.stack.sp, top, translator_saved) != 0;
    if ((act.sa_flags & kSaSiginfo) != 0) {
      // The claim checked that this thread has guest registers to report.
      A64Ucontext frame{};
      frame.uc_stack = uc_stack;
      frame.uc_sigmask = uc_sigmask;
      GuestContextFn fill = TranslatorExport(&g_guest_context, "gesher_arm64_guest_context");
      if (fill != nullptr) fill(&frame.fault_address);
      BionicSiginfo copy = info;
      self->mask = handler_mask;
      reinterpret_cast<void(BIONIC_SYSV*)(int, BionicSiginfo*, void*)>(act.handler)(sig, &copy,
                                                                                      &frame);
      applied_stack = frame.uc_stack;
    } else {
      self->mask = handler_mask;
      reinterpret_cast<void(BIONIC_SYSV*)(int)>(act.handler)(sig);
    }
    if (switched) signal_stack(0, 0, 0, translator_saved);
    self->mask = saved;
    saved_stack.Restore(&self->alt_stack,
                        switched ? self->alt_stack.On(top - 1) : OnAltStack(self->alt_stack),
                        &applied_stack,
                        MinSigstksz());
    t_handler_ran = restart_ran;
    t_handler_no_restart = restart_no_restart;
    if (guest_fp_saved) GuestFp(1, guest_fp);
    return;
  }
#endif
  HostFrame frame{self, sig, &info, &act, handler_mask, uc_sigmask, &uc_stack, &applied_stack,
                  nullptr};
  CONTEXT context;
  if ((act.sa_flags & kSaSiginfo) != 0) {
    RtlCaptureContext(&context);
    frame.context = &context;
  }
  if (top != 0) {
    gesher_call_on_stack(reinterpret_cast<void*>(saved_stack.stack.sp), reinterpret_cast<void*>(top),
                         RunHostHandler, &frame);
  } else {
    RunHostHandler(&frame);
  }
  self->mask = saved;
  saved_stack.Restore(&self->alt_stack,
                      top != 0 ? self->alt_stack.On(top - 1) : OnAltStack(self->alt_stack),
                      &applied_stack,
                      MinSigstksz());
  t_handler_ran = restart_ran;
  t_handler_no_restart = restart_no_restart;
#if defined(__x86_64__)
  if (guest_fp_saved) GuestFp(1, guest_fp);
#endif
}

int Run(ThreadState* self, int sig, const BionicSiginfo& info) {
  BionicSigaction act;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    if (!ClaimActionLocked(self, sig, &act)) return kENOSYS;
  }
  Dispatch(self, sig, info, act);
  return 0;
}

// S().mutex for a fault handler. Another thread holds it only briefly. This
// thread may hold it itself (a fault inside the shim's own bookkeeping, which
// does not touch caller memory under it): that would never end, so after
// about a second nothing is delivered and the fault goes on to Windows.
// That relies on try_lock by the thread that owns the mutex returning false.
// The C++ standard leaves it undefined; libc++'s std::mutex on Windows is an
// SRW lock, whose TryAcquireSRWLockExclusive fails for any holder, the owner
// included, without blocking or corrupting the lock.
bool LockForFault() {
  for (int attempt = 0; attempt < 1100; ++attempt) {
    if (S().mutex.try_lock()) return true;
    if (attempt < 1000) {
      SwitchToThread();
    } else {
      Sleep(1);
    }
  }
  return false;
}

// A synchronous fault gesher-base's own handlers did not take
// (gesher/fault_hook.h): the handler a loaded .so installed for its signal
// runs on the faulting thread, with the fault's siginfo (si_code, si_addr)
// and a ucontext holding the faulting code's registers, and what it leaves in
// that ucontext (pc, registers, flags, floating point, uc_sigmask) is where
// and how the faulting code continues, as after Linux's sigreturn. As the
// kernel forces a synchronous fault's signal (force_sig_fault), one that is
// blocked or ignored is not delivered: the fault then ends the process as the
// default action does (fault_signals.cc: ART's crash report and the signal's
// exit status, or Windows' handling). SA_ONSTACK runs the handler on the
// thread's alternate stack, the only stack a native stack overflow can be
// delivered on; SA_RESETHAND and SA_NODEFER apply. A fault raised in a
// Windows module (gesher_fault_in_windows_module) is left to Windows' own
// handling. A translated ARM64 handler is not run for a fault in host code.
// C linkage, so its type matches the gesher_fault_hook pointer exactly.
extern "C" int GesherBionicFaultHook(gesher_fault* fault) {
  const int sig = fault->signo;
  if (!Valid(sig)) return 0;
  // Cheap first, without the lock: no handler installed at all. (Read again
  // under the lock below.)
  const uintptr_t installed =
      reinterpret_cast<volatile const uintptr_t&>(S().actions[sig].handler);
  if (installed == kSigDfl || installed == kSigIgn) return 0;
  if (gesher_fault_in_windows_module(fault) != 0) return 0;
  CONTEXT* context = static_cast<CONTEXT*>(fault->context);
  // The lock is only ever taken by trying (LockForFault): this thread may
  // already hold it.
  if (!LockForFault()) return 0;
  BionicSigaction act;
  ThreadState* self = nullptr;
  bool on = false;
  {
    std::lock_guard<std::mutex> lock(S().mutex, std::adopt_lock);
    // An overflowing thread has no stack to set up a state on: only a thread
    // that set an alternate stack (and with it its state) can take it.
    self = fault->native_overflow != 0 ? t_state : SelfLocked();
    if (self == nullptr || self->internal) return 0;
    on = self->alt_stack.On(fault->sp);
    act = S().actions[sig];
    if (act.handler == kSigDfl || act.handler == kSigIgn) return 0;
    if ((self->mask.load(std::memory_order_relaxed) & Bit(sig)) != 0) return 0;
#if defined(__x86_64__)
    if (IsGuestHandler(act)) return 0;
#endif
    if (fault->native_overflow != 0 &&
        self->alt_stack.DeliveryTop((act.sa_flags & kSaOnstack) != 0, on) == 0) {
      return 0;
    }
    if ((static_cast<uint32_t>(act.sa_flags) & kSaResethand) != 0) S().actions[sig] = {};
  }
  if (fault->before_handler != nullptr) fault->before_handler(fault);
  gesher::elf::SetupThreadTls();  // the handler is loaded code
  BionicSiginfo info{};
  info.signo = sig;
  info.code = fault->code;
  // si_addr: the first field of the union, where a sent signal has si_pid.
  const uint64_t addr = reinterpret_cast<uint64_t>(fault->addr);
  static_assert(offsetof(BionicSiginfo, pid) == 16 && sizeof(addr) == 8);
  memcpy(&info.pid, &addr, sizeof(addr));
  const uint64_t saved = self->mask;
  const uint64_t handler_mask =
      saved | act.sa_mask | ((act.sa_flags & kSaNodefer) != 0 ? 0 : Bit(sig));
  const uintptr_t top = self->alt_stack.DeliveryTop((act.sa_flags & kSaOnstack) != 0, on);
  gesher::signals::SavedAltStack saved_stack;
  BionicStack uc_stack{};
  saved_stack.Save(&self->alt_stack, &uc_stack);
  BionicStack applied_stack = uc_stack;
  HostFrame frame{self, sig, &info, &act, handler_mask, saved, &uc_stack, &applied_stack, context};
  frame.fault = fault;
  frame.applied_mask = saved;
  if (top != 0) {
    gesher_call_on_stack(reinterpret_cast<void*>(saved_stack.stack.sp), reinterpret_cast<void*>(top),
                         RunHostHandler, &frame);
  } else {
    RunHostHandler(&frame);
  }
  self->mask = frame.applied_mask & ~(Bit(kSigkill) | Bit(kSigstop));
  saved_stack.Restore(&self->alt_stack,
                      top != 0 ? self->alt_stack.On(top - 1) : self->alt_stack.On(fault->sp),
                      &applied_stack, MinSigstksz());
  return 1;
}

void RearmRealTimerLocked();
void PosixTimerDequeued(const BionicSiginfo& info);

void PopProcessPending(int sig, BionicSiginfo* info) {
  BionicSiginfo local{};
  if (info == nullptr) info = &local;
  Pop(S().process_pending, sig, info);
  if (info->code == kSiTimer) {
    PosixTimerDequeued(*info);
  }
  if (sig == kSigalrm) {
    // ITIMER_REAL is independent of the POSIX timers using SIGALRM, but a
    // standard signal has one pending record: its expiry may have merged into a
    // timer record. Rearming is idempotent, so every SIGALRM dequeue forwards it.
    RearmRealTimerLocked();
  }
}

// Takes one pending signal this thread does not block (its own first, then
// the process's). Returns 0 if there is none.
// A pending signal whose action this thread cannot run now stays pending (and
// makes the result -ENOSYS once nothing else is deliverable); it does not hold
// back the higher-numbered signals behind it.
int TakeDeliverableLocked(ThreadState* self, uint64_t unblocked, BionicSiginfo* info,
                          BionicSigaction* act) {
  bool unsupported = false;
  uint64_t own = self->pending.Mask() & unblocked;
  uint64_t shared = S().process_pending.Mask() & unblocked;
  while (own != 0 || shared != 0) {
    const bool thread_directed = own != 0;
    uint64_t& eligible = thread_directed ? own : shared;
    const int sig = gesher::signals::NextPendingSignal(eligible);
    eligible &= ~Bit(sig);
    if (thread_directed) {
      if (!ClaimActionLocked(self, sig, act)) { unsupported = true; continue; }
      Pop(self->pending, sig, info);
      self->any_pending.store(self->pending.Mask() != 0, std::memory_order_relaxed);
      return sig;
    }
    if (!thread_directed) {
      if (!ClaimActionLocked(self, sig, act)) { unsupported = true; continue; }
      PopProcessPending(sig, info);
      return sig;
    }
  }
  self->any_pending.store(self->pending.Mask() != 0, std::memory_order_relaxed);
  return unsupported ? -kENOSYS : 0;
}

int TakeDeliverable(ThreadState* self, BionicSiginfo* info, BionicSigaction* act) {
  std::lock_guard<std::mutex> lock(S().mutex);
  return TakeDeliverableLocked(self, ~self->mask.load(std::memory_order_relaxed), info, act);
}

std::atomic<bool> g_process_pending{false};
// Set once any signal was queued for another thread: a thread that has no
// state of its own yet then looks for one at its delivery points.
std::atomic<bool> g_directed_pending{false};

int DeliverAll(ThreadState* self) {
  BionicSiginfo info;
  BionicSigaction act;
  int sig;
  while ((sig = TakeDeliverable(self, &info, &act)) > 0) Dispatch(self, sig, info, act);
  std::lock_guard<std::mutex> lock(S().mutex);
  g_process_pending.store(S().process_pending.Mask() != 0, std::memory_order_relaxed);
  return sig < 0 ? -sig : 0;
}

BionicSiginfo MakeInfo(int sig, int code, uint64_t value) {
  BionicSiginfo info{};
  info.signo = sig;
  info.code = code;
  info.pid = static_cast<int32_t>(GetCurrentProcessId());
  info.uid = static_cast<uint32_t>(getuid());
  info.value = value;
  return info;
}

// Generates `sig` from this thread, for itself (raise, pthread_kill of
// itself) or for the process (kill, sigqueue): runs it now unless the thread
// blocks it; then it is pending for the thread or the process, where another
// thread's sigwait or a lowered mask finds it.
int SendFromSelf(int sig, int code, uint64_t value, bool to_process) {
  if (sig == 0) return 0;
  if (!Valid(sig)) return errno = kEINVAL, -1;
  ThreadState* self = Self();
  if (self == nullptr) return errno = kEAGAIN, -1;
  BionicSiginfo info = MakeInfo(sig, code, value);
  if ((self->mask & Bit(sig)) != 0) {
    std::lock_guard<std::mutex> lock(S().mutex);
    auto& queue = to_process ? S().process_pending : self->pending;
    if (!queue.Push(sig, code, info)) return errno = kEAGAIN, -1;
    if (to_process) g_process_pending.store(true, std::memory_order_release);
    else self->any_pending.store(true, std::memory_order_release);
    S().sent.notify_all();
    return 0;
  }
  int error = Run(self, sig, info);
  if (error != 0) return errno = error, -1;
  DeliverAll(self);
  return 0;
}

// --- the entry points ----------------------------------------------------------

int BIONIC_SYSV CurrentSigrtmin() { return kSigrtMin; }
int BIONIC_SYSV CurrentSigrtmax() { return kNsig - 1; }

int BIONIC_SYSV Sigaction(int sig, const BionicSigaction* act, BionicSigaction* old) {
  if (!Valid(sig) || (act != nullptr && (sig == kSigkill || sig == kSigstop))) {
    return errno = kEINVAL, -1;
  }
  // The caller's structures are read and written outside the lock: a bad
  // pointer faults (and may reach this thread's own fault handler, which
  // takes the lock) without the lock held.
  BionicSigaction requested{};
  if (act != nullptr) requested = *act;
  BionicSigaction previous{};
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    previous = S().actions[sig];
    if (act != nullptr) {
      S().actions[sig] = requested;
      S().actions[sig].sa_mask &= ~(Bit(kSigkill) | Bit(kSigstop));
      if (requested.handler == kSigIgn || (requested.handler == kSigDfl && DefaultIgnores(sig))) {
        S().process_pending.Discard(sig);
        for (auto& entry : S().threads) {
          entry.second->pending.Discard(sig);
          entry.second->any_pending.store(entry.second->pending.Mask() != 0,
                                         std::memory_order_relaxed);
        }
        g_process_pending.store(S().process_pending.Mask() != 0, std::memory_order_relaxed);
      }
    }
  }
  if (old != nullptr) *old = previous;
  return 0;
}

uintptr_t BIONIC_SYSV Signal(int sig, uintptr_t handler) {
  BionicSigaction act{}, old{};
  act.handler = handler;
  act.sa_flags = 0x10000000;  // SA_RESTART
  if (Sigaction(sig, &act, &old) != 0) return ~uintptr_t{0};  // SIG_ERR
  return old.handler;
}

int BIONIC_SYSV Sigemptyset(uint64_t* set) {
  if (set == nullptr) return errno = kEINVAL, -1;
  *set = 0;
  return 0;
}
int BIONIC_SYSV Sigfillset(uint64_t* set) {
  if (set == nullptr) return errno = kEINVAL, -1;
  *set = ~uint64_t{0};
  return 0;
}
int BIONIC_SYSV Sigaddset(uint64_t* set, int sig) {
  if (set == nullptr || !Valid(sig)) return errno = kEINVAL, -1;
  *set |= Bit(sig);
  return 0;
}
int BIONIC_SYSV Sigdelset(uint64_t* set, int sig) {
  if (set == nullptr || !Valid(sig)) return errno = kEINVAL, -1;
  *set &= ~Bit(sig);
  return 0;
}
int BIONIC_SYSV Sigismember(const uint64_t* set, int sig) {
  if (set == nullptr || !Valid(sig)) return errno = kEINVAL, -1;
  return (*set & Bit(sig)) != 0 ? 1 : 0;
}

// Android 16 Bionic's filter_reserved_signals, applied to a requested set
// before pthread_sigmask/sigprocmask and sigsuspend use it: signal 32 belongs
// to POSIX timers and stays blocked; runtime signals 33..41 must not become
// blocked through the public mask functions. For SIG_UNBLOCK the roles swap.
// sigsuspend filters its mask with SIG_SETMASK semantics.
uint64_t FilterReservedSignals(uint64_t set, int how) {
  if (how == kSigUnblock) {
    set &= ~Bit(32);
    for (int sig = 33; sig < kSigrtMin; ++sig) set |= Bit(sig);
  } else {
    set |= Bit(32);
    for (int sig = 33; sig < kSigrtMin; ++sig) set &= ~Bit(sig);
  }
  return set;
}

int BIONIC_SYSV PthreadSigmask(int how, const uint64_t* set, uint64_t* old) {
  ThreadState* self = Self();
  if (self == nullptr) return kEAGAIN;
  uint64_t current = self->mask;
  if (set == nullptr) {
    if (old != nullptr) *old = current;
    return 0;
  }
  if (set != nullptr) {
    if (how != kSigBlock && how != kSigUnblock && how != kSigSetmask) return kEINVAL;
    // Filtering the request, not the resulting mask: filtering the result
    // would change pre-existing reserved bits even for SIG_BLOCK/UNBLOCK.
    uint64_t requested = FilterReservedSignals(*set, how);
    uint64_t next;
    switch (how) {
      case kSigBlock: next = current | requested; break;
      case kSigUnblock: next = current & ~requested; break;
      case kSigSetmask: next = requested; break;
      default: return kEINVAL;
    }
    // Refuse an unsupported delivery before changing the requested mask or
    // consuming a record. The blocked record remains available to sigwait.
    next &= ~(Bit(kSigkill) | Bit(kSigstop));
    std::lock_guard<std::mutex> lock(S().mutex);
    uint64_t deliverable = (self->pending.Mask() | S().process_pending.Mask()) & ~next;
    for (int sig = 1; sig < kNsig; ++sig) {
      if ((deliverable & Bit(sig)) != 0 && !ActionSupported(self, sig, S().actions[sig])) {
        return kENOSYS;
      }
    }
    self->mask = next;
  }
  if (old != nullptr) *old = current;
  int error = DeliverAll(self);
  if (error != 0) {
    self->mask = current;
    return error;
  }
  return 0;
}
int BIONIC_SYSV Sigprocmask(int how, const uint64_t* set, uint64_t* old) {
  int rc = PthreadSigmask(how, set, old);
  return rc == 0 ? 0 : (errno = rc, -1);
}

int BIONIC_SYSV Raise(int sig) { return SendFromSelf(sig, kSiTkill, 0, false); }

bool IsSelfPid(int pid) {
  return pid == 0 || pid == static_cast<int>(GetCurrentProcessId());
}

// Another process (a child, any Gesher process): process_bionic.cc, over
// gesher-base's signal mailboxes; the target's handlers run there.
int BIONIC_SYSV Kill(int pid, int sig) {
  if (sig != 0 && !Valid(sig)) return errno = kEINVAL, -1;
  // A broadcast/group request must not become a local RT send merely
  // because the legacy group-leader mapping resolves to this process.
  if (sig >= 32 && !IsSelfPid(pid)) return errno = kENOSYS, -1;
  if (pid == INT32_MIN) return errno = kESRCH, -1;
  int target = pid < -1 ? -pid : pid;  // a process group is its leader here
  if (!IsSelfPid(target)) {
    return KillOtherProcess(target, sig);
  }
  return SendFromSelf(sig, kSiUser, 0, true);
}
int BIONIC_SYSV Killpg(int pgrp, int sig) {
  if (pgrp < 0) return errno = kEINVAL, -1;
  return Kill(pgrp, sig);
}
int BIONIC_SYSV Sigqueue(int pid, int sig, uint64_t value) {
  if (sig != 0 && !Valid(sig)) return errno = kEINVAL, -1;
  if (!IsSelfPid(pid)) {
    if (sig == 0) return KillOtherProcess(pid, sig);
    return errno = kENOSYS, -1;
  }
  return SendFromSelf(sig, kSiQueue, value, true);
}

// Makes valid signal `sig` pending for another live thread `tid` of this
// process (pthread_kill, tgkill, tkill), as the kernel does for a
// thread-directed signal. Takes ownership of `lifetime`, a handle of that
// thread. The thread runs the handler at its next delivery point; if it is
// running translated guest code, that code is stopped at its next block
// boundary to take it. Returns 0 or the error number.
int SendToOtherThread(uint32_t tid, HANDLE lifetime, int sig) {
  bool blocked = false;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    if (WaitForSingleObject(lifetime, 0) != WAIT_TIMEOUT) {
      CloseHandle(lifetime);
      return kESRCH;
    }
    ThreadState* slot = LiveThreadLocked(tid);
    if (slot == nullptr) {
      slot = CreateThreadState(tid, lifetime);
      if (slot == nullptr) return kEAGAIN;
    } else {
      CloseHandle(lifetime);
    }
    const auto& action = S().actions[sig];
    if ((slot->mask & Bit(sig)) == 0 && !ActionSupported(slot, sig, action)) return kENOSYS;
    if ((slot->mask & Bit(sig)) == 0 &&
        (action.handler == kSigIgn || (action.handler == kSigDfl && DefaultIgnores(sig)))) return 0;
    if (!slot->pending.Push(sig, kSiTkill, MakeInfo(sig, kSiTkill, 0))) return kEAGAIN;
    slot->any_pending.store(true, std::memory_order_release);
    g_directed_pending.store(true, std::memory_order_seq_cst);
    S().sent.notify_all();
    // A blocked signal waits for the target to unblock it, which delivers it.
    blocked = (slot->mask & Bit(sig)) != 0;
    if (!blocked) {
      // A futex or address wait of the target ends to take it, as on Linux.
      // The state (and its cell) is not freed while this lock is held.
      slot->directed_target.store(true, std::memory_order_seq_cst);
      gesher_futex_interrupt_request(&slot->futex_cell);
    }
  }
  if (!blocked) InterruptGuestThread(tid);
  return 0;
}

int BIONIC_SYSV PthreadKill(uint64_t thread, int sig) {
  if (sig != 0 && !Valid(sig)) return kEINVAL;
  if (thread == PthreadSelfId()) return SendFromSelf(sig, kSiTkill, 0, false) == 0 ? 0 : errno;
  void* lifetime = nullptr;
  int result = PthreadSignalTarget(thread, &lifetime);
  if (result != 0) return result;
  if (sig == 0) { CloseHandle(lifetime); return 0; }
  return SendToOtherThread(GetThreadId(lifetime), lifetime, sig);
}

// tgkill(2)/tkill(2): a thread-directed signal by thread ID (gettid). `tgid`
// is the thread group (process) the thread must belong to, or 0 for tkill.
// As Linux: an exited or unknown thread, or one of another thread group, is
// ESRCH; an invalid signal EINVAL; 0 only checks that the thread exists.
// A thread of another process is checked through the same mailbox kill()
// uses; a signal for one of its threads cannot be directed there (that
// transport is process-directed) and is ENOSYS, as remote RT kill is.
int RegisteredSignalTarget(uint32_t tid, HANDLE* handle) {
  std::lock_guard<std::mutex> lock(S().mutex);
  ThreadState* target = LiveThreadLocked(tid);
  if (target == nullptr) return kESRCH;
  // Self and SendToOtherThread publish only proven local thread objects.
  // Retain that exact lifetime under the registry lock. SYNCHRONIZE suffices;
  // reopening by TID can be denied by a protected thread's object DACL.
  HANDLE retained = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), target->lifetime, GetCurrentProcess(), &retained,
                       SYNCHRONIZE, FALSE, 0)) return kEAGAIN;
  *handle = retained;
  return 0;
}
int SendToThread(int tgid, int tid, int sig) {
  const DWORD self_pid = GetCurrentProcessId();
  const DWORD win_tid = gesher::WinTidFromLinuxTid(tid);
  if (win_tid == 0) return errno = kESRCH, -1;
  if (win_tid == GetCurrentThreadId()) {
    if (tgid != 0 && static_cast<DWORD>(tgid) != self_pid) return errno = kESRCH, -1;
    if (sig != 0 && !Valid(sig)) return errno = kEINVAL, -1;
    return SendFromSelf(sig, kSiTkill, 0, false);
  }
  HANDLE thread = nullptr;
  int local = RegisteredSignalTarget(static_cast<uint32_t>(win_tid), &thread);
  if (local == kESRCH) local = PthreadSignalTargetByTid(static_cast<uint32_t>(win_tid), &thread);
  if (local != kESRCH) {
    if (local != 0) return errno = local, -1;
    if ((tgid != 0 && static_cast<DWORD>(tgid) != self_pid) ||
        WaitForSingleObject(thread, 0) != WAIT_TIMEOUT) {
      CloseHandle(thread);
      return errno = kESRCH, -1;
    }
    if (sig != 0 && !Valid(sig)) { CloseHandle(thread); return errno = kEINVAL, -1; }
    if (sig == 0) { CloseHandle(thread); return 0; }
    int error = SendToOtherThread(static_cast<uint32_t>(win_tid), thread, sig);
    return error == 0 ? 0 : (errno = error, -1);
  }
  thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, win_tid);
  const bool can_wait = thread != nullptr;
  if (thread == nullptr) {
    // Unregistered targets retain the ordinary owner/permission checks. An
    // access denial alone does not establish that a thread is external.
    if (GetLastError() != ERROR_ACCESS_DENIED) return errno = kESRCH, -1;
    thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, win_tid);
    if (thread == nullptr) return errno = kEPERM, -1;
  }
  DWORD exit_code = 0;
  const DWORD owner = GetProcessIdOfThread(thread);
  if (owner == 0 || !GetExitCodeThread(thread, &exit_code) || exit_code != STILL_ACTIVE ||
      (can_wait && WaitForSingleObject(thread, 0) != WAIT_TIMEOUT) ||
      (tgid != 0 && static_cast<DWORD>(tgid) != owner)) {
    CloseHandle(thread);
    return errno = kESRCH, -1;
  }
  if (sig != 0 && !Valid(sig)) {
    CloseHandle(thread);
    return errno = kEINVAL, -1;
  }
  if (owner != self_pid) {
    CloseHandle(thread);
    int checked = KillOtherProcess(static_cast<int>(owner), 0);
    if (checked != 0) return checked;
    if (sig == 0) return can_wait ? 0 : (errno = kEPERM, -1);
    return errno = kENOSYS, -1;
  }
  // QUERY alone cannot distinguish an exited thread whose exit code is 259
  // from a live thread. It also cannot support the queue's retirement wait.
  if (!can_wait) { CloseHandle(thread); return errno = kEPERM, -1; }
  if (sig == 0) {
    CloseHandle(thread);
    return 0;
  }
  int error = SendToOtherThread(static_cast<uint32_t>(win_tid), thread, sig);
  return error == 0 ? 0 : (errno = error, -1);
}

int BIONIC_SYSV Tgkill(int tgid, int tid, int sig) {
  if (tgid <= 0 || tid <= 0) return errno = kEINVAL, -1;
  return SendToThread(tgid, tid, sig);
}
int BIONIC_SYSV Tkill(int tid, int sig) {
  if (tid <= 0) return errno = kEINVAL, -1;
  return SendToThread(0, tid, sig);
}

// gesher_arm64.dll calls this (resolved as "__gesher_deliver_signals") when it
// stopped guest code for a signal queued by SendToOtherThread.
void BIONIC_SYSV DeliverSignalsToGuestThread() { DeliverPendingSignals(); }

int BIONIC_SYSV Sigpending(uint64_t* set) {
  ThreadState* self = Self();
  if (self == nullptr) return errno = kEAGAIN, -1;
  std::lock_guard<std::mutex> lock(S().mutex);
  *set = (self->pending.Mask() | S().process_pending.Mask()) & self->mask;
  return 0;
}

// Waits until a signal in `want` is pending for this thread or the process.
// Takes it and returns it, or 0 at the deadline.
int TakeWaiting(ThreadState* self, uint64_t want, BionicSiginfo* info,
                const std::chrono::steady_clock::time_point* deadline,
                BionicSigaction* act = nullptr) {
  std::unique_lock<std::mutex> lock(S().mutex);
  // Unblocked signals whose action this thread could not run when it looked
  // (an SA_ONSTACK handler with an alternate stack, a translated SA_SIGINFO
  // handler without guest code under way, a default stop). They stay pending
  // for a delivery point that can run them and no longer end this wait.
  uint64_t refused = 0;
  for (;;) {
    const uint64_t own = self->pending.Mask() & want;
    const uint64_t shared = S().process_pending.Mask() & want;
    if (own != 0 || shared != 0) {
      const int sig = gesher::signals::NextPendingSignal(own != 0 ? own : shared);
      if (own != 0) {
        if (act != nullptr && !ClaimActionLocked(self, sig, act)) {
          self->waiting_for = 0;
          return -kENOSYS;
        }
        Pop(self->pending, sig, info);
        self->any_pending.store(self->pending.Mask() != 0, std::memory_order_relaxed);
        self->waiting_for = 0;
        return sig;
      }
      if (shared != 0) {
        if (act != nullptr && !ClaimActionLocked(self, sig, act)) {
          self->waiting_for = 0;
          return -kENOSYS;
        }
        PopProcessPending(sig, info);
        self->waiting_for = 0;
        return sig;
      }
    }
    if (deadline != nullptr && std::chrono::steady_clock::now() >= *deadline) {
      self->waiting_for = 0;
      return 0;
    }
    // An ordinary signal which this thread did not block can interrupt a
    // sigwait, while a selected record takes priority. Claim the action and
    // record together, then release the lock before invoking the handler.
    uint64_t unblocked =
        act == nullptr ? ~self->mask.load(std::memory_order_relaxed) & ~refused : 0;
    if (((self->pending.Mask() | S().process_pending.Mask()) & unblocked) != 0) {
      BionicSiginfo interruption;
      BionicSigaction handler;
      const int sig = TakeDeliverableLocked(self, unblocked, &interruption, &handler);
      if (sig < 0) {
        // Nothing was taken: every record pending in that set was refused.
        refused |= (self->pending.Mask() | S().process_pending.Mask()) & unblocked;
        unblocked &= ~refused;
      }
      if (sig > 0) {
        g_process_pending.store(S().process_pending.Mask() != 0, std::memory_order_relaxed);
        if (handler.handler == kSigIgn || (handler.handler == kSigDfl && DefaultIgnores(sig))) {
          continue;
        }
        self->waiting_for = 0;
        lock.unlock();
        Dispatch(self, sig, interruption, handler);
        return -kEINTR;
      }
    }
    self->waiting_for = want | unblocked;
    if (deadline == nullptr) S().sent.wait(lock);
    else S().sent.wait_until(lock, *deadline);
  }
}

// Android 16 sigtimedwait64 (and sigwait64/sigwaitinfo64 through it) passes
// the set through filter_reserved_signals(set, SIG_SETMASK): signal 32 is
// added and 33..SIGRTMIN-1 are removed. rt_sigtimedwait then drops SIGKILL and
// SIGSTOP and fails with EFAULT for a null set before reading the timeout.
uint64_t WaitSet(uint64_t set) {
  return FilterReservedSignals(set, kSigSetmask) & ~(Bit(kSigkill) | Bit(kSigstop));
}

int BIONIC_SYSV Sigwait(const uint64_t* set, int* sig) {
  if (set == nullptr) return kEFAULT;
  ThreadState* self = Self();
  if (self == nullptr) return kEAGAIN;
  int s;
  do {
    s = TakeWaiting(self, WaitSet(*set), nullptr, nullptr);
  } while (s == -kEINTR);
  if (s < 0) return -s;
  *sig = s;
  return 0;
}
int BIONIC_SYSV Sigwaitinfo(const uint64_t* set, BionicSiginfo* info) {
  if (set == nullptr) return errno = kEFAULT, -1;
  ThreadState* self = Self();
  if (self == nullptr) return errno = kEAGAIN, -1;
  int sig = TakeWaiting(self, WaitSet(*set), info, nullptr);
  return sig < 0 ? (errno = -sig, -1) : sig;
}
int BIONIC_SYSV Sigtimedwait(const uint64_t* set, BionicSiginfo* info, const LinuxTimespec* ts) {
  if (set == nullptr) return errno = kEFAULT, -1;
  if (ts == nullptr) return Sigwaitinfo(set, info);
  if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000) return errno = kEINVAL, -1;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(ts->tv_sec) +
                  std::chrono::nanoseconds(ts->tv_nsec);
  ThreadState* self = Self();
  if (self == nullptr) return errno = kEAGAIN, -1;
  int sig = TakeWaiting(self, WaitSet(*set), info, &deadline);
  if (sig > 0) return sig;
  return errno = sig < 0 ? -sig : kEAGAIN, -1;
}

// sigsuspend: with `mask` in place, waits for a signal it lets through, runs
// it and returns -1/EINTR with the old mask back. Like rt_sigsuspend, a null
// mask fails with EFAULT.
int BIONIC_SYSV Sigsuspend(const uint64_t* mask) {
  if (mask == nullptr) return errno = kEFAULT, -1;
  ThreadState* self = Self();
  if (self == nullptr) return errno = kEAGAIN, -1;
  uint64_t saved = self->mask;
  self->mask = FilterReservedSignals(*mask, kSigSetmask) & ~(Bit(kSigkill) | Bit(kSigstop));
  BionicSiginfo info;
  for (;;) {
    BionicSigaction act;
    int sig = TakeWaiting(self, ~self->mask, &info, nullptr, &act);
    if (sig < 0) {
      self->mask = saved;
      return errno = -sig, -1;
    }
    if (act.handler == kSigIgn || (act.handler == kSigDfl && DefaultIgnores(sig))) continue;
    Dispatch(self, sig, info, act, &saved);
    break;
  }
  self->mask = saved;
  DeliverAll(self);
  return errno = kEINTR, -1;
}
// Android 16 pause() is sigsuspend64 with an empty set, so it waits with only
// the reserved timer signal blocked, not with the caller's current mask.
int BIONIC_SYSV Pause() {
  const uint64_t mask = 0;
  return Sigsuspend(&mask);
}

// Linux's contract (gesher/signal_stack.h): SS_ONSTACK while the caller runs
// on the stack and EPERM for a change then, SS_DISABLE, EINVAL for other
// flags, ENOMEM below MINSIGSTKSZ; the old value is written on success.
int BIONIC_SYSV Sigaltstack(const BionicStack* ss, BionicStack* old) {
  ThreadState* self = Self();
  if (self == nullptr) return errno = kEAGAIN, -1;
  gesher_signal_stack_fixup();
  const bool on = OnAltStack(self->alt_stack);
  BionicStack previous{};
  self->alt_stack.Report(on, &previous);
  if (ss != nullptr) {
    auto next = self->alt_stack;
    const int error = next.Set(on, *ss, MinSigstksz());
    if (error != 0) return errno = error, -1;
    if (next.size != 0 && self->alt_stack.size == 0) {
      // As for host sigaltstack, Windows must first dispatch an overflow on
      // the exhausted native stack before we can switch to the supplied one.
      // Preserve a larger existing guarantee; this does not resize the guest's
      // alternate stack, and a failed reservation leaves its registration intact.
      ULONG guarantee = 32 * 1024;
      if (!SetThreadStackGuarantee(&guarantee)) return errno = kENOMEM, -1;
    }
    self->alt_stack = next;
  }
  if (old != nullptr) *old = previous;
  return 0;
}

const char* BIONIC_SYSV Strsignal(int sig) {
  if (sig >= 1 && sig < 32 && kDescriptions[sig] != nullptr) return kDescriptions[sig];
  static thread_local char buf[32];
  std::snprintf(buf, sizeof(buf), sig >= 34 && sig < kNsig ? "Real-time signal %d" : "Unknown signal %d",
                sig >= 34 ? sig - 34 : sig);
  return buf;
}
void BIONIC_SYSV Psignal(int sig, const char* s) {
  if (s != nullptr && *s != 0) {
    std::fprintf(stderr, "%s: %s\n", s, Strsignal(sig));
  } else {
    std::fprintf(stderr, "%s\n", Strsignal(sig));
  }
}

// abort(): bionic unblocks SIGABRT and raises it, so a handler the .so
// installed (a crash reporter) runs; if it returns, the process aborts.
[[noreturn]] void BIONIC_SYSV Abort() {
  ThreadState* self = Self();
  if (self == nullptr) Terminate(kSigabrt);
  self->mask &= ~Bit(kSigabrt);
  uintptr_t handler;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    handler = S().actions[kSigabrt].handler;
  }
  if (handler != kSigDfl && handler != kSigIgn) Run(self, kSigabrt, MakeInfo(kSigabrt, kSiTkill, 0));
  Terminate(kSigabrt);
}

// --- process interval timer ------------------------------------------------------

struct AlarmTimeval {
  int64_t sec;
  int64_t usec;
};
struct AlarmItimerval {
  AlarmTimeval interval;
  AlarmTimeval value;
};
static_assert(sizeof(AlarmItimerval) == 32);  // Bionic LP64 itimerval, both ABIs

constexpr int64_t kAlarmNanos = 1000000000;
constexpr int64_t kAlarmMax = std::numeric_limits<int64_t>::max();

bool ValidAlarmTime(AlarmTimeval value) {
  return value.sec >= 0 && value.usec >= 0 && value.usec < 1000000;
}

int64_t AlarmNanos(AlarmTimeval value) {
  const auto nanos = static_cast<__int128>(value.sec) * kAlarmNanos + value.usec * 1000;
  return static_cast<int64_t>(std::min(nanos, static_cast<__int128>(kAlarmMax)));
}

AlarmTimeval AlarmTime(int64_t nanos) {
  return {nanos / kAlarmNanos, nanos % kAlarmNanos / 1000};
}

AlarmItimerval SnapshotRealTimerLocked(int64_t now) {
  const auto& state = S();
  // Keep a positive remaining value until a due expiration actually commits.
  const int64_t left = state.real_armed ? std::max<int64_t>(1000, state.real_deadline - now) : 0;
  return {AlarmTime(state.real_interval), AlarmTime(left)};
}

void ArmRealTimerLocked(int64_t now) {
  const int64_t left = std::max<int64_t>(1, S().real_deadline - now);
  const int64_t ticks = left / 100 + (left % 100 != 0);
  const uint64_t relative = static_cast<uint64_t>(-ticks);
  FILETIME due{static_cast<DWORD>(relative), static_cast<DWORD>(relative >> 32)};
  SetThreadpoolTimer(S().real_timer, &due, 0, 0);
}

void RearmRealTimerLocked() {
  auto& state = S();
  if (state.real_armed || state.real_interval == 0) return;
  const auto now = gesher::MonotonicNanos();
  // Skip missed periods while preserving the original phase. A delayed
  // callback or signal consumer must never generate a burst of old alarms.
  const int64_t elapsed = std::max<int64_t>(0, now - state.real_deadline);
  const int64_t remaining = state.real_interval - elapsed % state.real_interval;
  if (now == kAlarmMax) return;
  state.real_deadline = now + std::min(remaining, kAlarmMax - now);
  state.real_armed = true;
  ArmRealTimerLocked(now);
}

enum class AlarmDelivery { Ignore, Pending, Worker };

AlarmDelivery AlarmDeliveryLocked(int sig = kSigalrm) {
  bool have_thread = false, unblocked = false, waiter = false;
  for (const auto& entry : S().threads) {
    ThreadState* thread = entry.second;
    if (thread->internal || WaitForSingleObject(thread->lifetime, 0) != WAIT_TIMEOUT) continue;
    have_thread = true;
    unblocked |= (thread->mask & Bit(sig)) == 0;
    waiter |= (thread->waiting_for & Bit(sig)) != 0;
  }
  // An explicit waiter or a fully blocked signal must be able to collect the
  // record, including when its default action would terminate the process.
  if (have_thread && !unblocked) return AlarmDelivery::Pending;
  const BionicSigaction& action = S().actions[sig];
  if (action.handler == kSigIgn || (action.handler == kSigDfl && DefaultIgnores(sig))) return AlarmDelivery::Ignore;
  if (waiter || (action.sa_flags & (kSaSiginfo | kSaOnstack)) != 0) {
    return AlarmDelivery::Pending;
  }
  return AlarmDelivery::Worker;
}

void WakeAlarmWorker();

void CALLBACK RealTimerExpired(PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) {
  bool wake_worker;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    auto& state = S();
    if (!state.real_armed) return;
    const auto now = gesher::MonotonicNanos();
    // A callback queued just before replacement may see the new deadline.
    if (now < state.real_deadline) {
      ArmRealTimerLocked(now);
      return;
    }
    state.real_armed = false;
    const auto delivery = AlarmDeliveryLocked();
    if (delivery == AlarmDelivery::Ignore) return;
    BionicSiginfo info{};
    info.signo = kSigalrm;
    info.code = kSiKernel;
    state.process_pending.Push(kSigalrm, info.code, info);
    g_process_pending.store(true, std::memory_order_release);
    state.sent.notify_all();
    wake_worker = delivery == AlarmDelivery::Worker;
  }
  // The existing worker takes its queue lock before attempting signal-state
  // recovery. Do not submit while holding the signal-state lock.
  if (wake_worker) WakeAlarmWorker();
}

int BIONIC_SYSV Getitimer(int which, AlarmItimerval* value) {
  if (which < 0 || which > 2) return errno = kEINVAL, -1;
  if (value == nullptr) return errno = kEFAULT, -1;
  if (which != 0) return errno = kENOSYS, -1;  // CPU-time timers
  std::lock_guard<std::mutex> lock(S().mutex);
  *value = SnapshotRealTimerLocked(gesher::MonotonicNanos());
  return 0;
}

int BIONIC_SYSV Setitimer(int which, const AlarmItimerval* value, AlarmItimerval* old) {
  if (which < 0 || which > 2) return errno = kEINVAL, -1;
  // Linux accepts a null replacement as disarm. Read first for aliased
  // arguments and do not write the previous value if validation fails.
  const AlarmItimerval requested = value != nullptr ? *value : AlarmItimerval{};
  if (!ValidAlarmTime(requested.value) || !ValidAlarmTime(requested.interval))
    return errno = kEINVAL, -1;
  if (which != 0) return errno = kENOSYS, -1;
  const int64_t duration = AlarmNanos(requested.value);
  if (duration != 0 && gesher::InForkedChild()) return errno = kENOSYS, -1;

  std::lock_guard<std::mutex> lock(S().mutex);
  auto& state = S();
  if (duration != 0 && state.real_timer == nullptr) {
    state.real_timer = CreateThreadpoolTimer(RealTimerExpired, nullptr, nullptr);
    if (state.real_timer == nullptr) return errno = kEAGAIN, -1;
    // The process-wide timer owner lives until process exit, like S().
  }
  const auto now = gesher::MonotonicNanos();
  if (old != nullptr) *old = SnapshotRealTimerLocked(now);
  state.real_armed = duration != 0;
  if (!state.real_armed) {
    state.real_deadline = 0;
    state.real_interval = 0;
    if (state.real_timer != nullptr) SetThreadpoolTimer(state.real_timer, nullptr, 0, 0);
  } else {
    state.real_deadline = now + std::min(duration, kAlarmMax - now);
    state.real_interval = AlarmNanos(requested.interval);
    ArmRealTimerLocked(now);
  }
  return 0;
}

int64_t BIONIC_SYSV AlarmSyscall(unsigned seconds) {
  const AlarmItimerval requested{{}, {seconds, 0}};
  AlarmItimerval old{};
  if (Setitimer(0, &requested, &old) != 0) return -1;
  // Linux rounds a positive subsecond timer up to one, otherwise to the
  // nearest second. Saturation matters if setitimer armed a larger value.
  const auto remaining = old.value.sec +
      (old.value.usec >= 500000 || (old.value.sec == 0 && old.value.usec > 0));
  return std::min<int64_t>(remaining, std::numeric_limits<unsigned>::max());
}

unsigned BIONIC_SYSV Alarm(unsigned seconds) {
  const int64_t result = AlarmSyscall(seconds);
  if (result < 0) {
    // alarm() has no error return: 0 here also means "no earlier alarm". Say
    // once that this one was not armed, so a silent watchdog can be diagnosed.
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true)) {
      std::fprintf(stderr, "gesher signal: alarm(%u) was not armed (errno %d)\n", seconds, errno);
    }
    return 0;
  }
  return static_cast<unsigned>(result);
}


// --- POSIX per-process timers -------------------------------------------------
// Android LP64 timer_t is an opaque pointer-sized value; Linux sigevent has a
// 64-byte layout, with the callback and its attributes at offsets 16 and 24.
// These are guest ABI types, not the host CRT's time or signal types.
struct PosixSigevent {
  uint64_t value;
  int32_t signo;
  int32_t notify;
  uintptr_t function;
  const bionic_pthread_attr_t* attributes;
  uint8_t padding[32];
};
static_assert(sizeof(PosixSigevent) == 64);
static_assert(offsetof(PosixSigevent, function) == 16);
using PosixTimerSpec = gesher::TimerFdSpec;
using PosixTimerTime = gesher::TimerFdTime;
constexpr int kTimerSignal = 0, kTimerNone = 1, kTimerThread = 2, kTimerThreadId = 4;
constexpr int kTimerRealtime = 0, kTimerMonotonic = 1, kTimerBoottime = 7;
constexpr int kTimerAbstime = 1;
constexpr int64_t kTimerEpoch = 116444736000000000LL;
constexpr int kTimerMaxOverrun = std::numeric_limits<int>::max();

struct PosixTimer {
  PosixTimer* next_timer = nullptr;
  int id = 0;
  int clock = 0;
  int notify = kTimerSignal;
  int sig = kSigalrm;
  uint64_t value = 0;
  void (BIONIC_SYSV* function)(uint64_t) = nullptr;
  uint64_t inherited_mask = 0;
  std::atomic<unsigned> references{1};
  PTP_TIMER native = nullptr;
  gesher::ResumeSubscription resume;
  bool deleted = false;
  bool absolute_realtime = false;
  int64_t deadline = 0;
  int64_t interval = 0;
  uint64_t thread_pending = 0;
  int last_overrun = 0;
};

PosixTimer* FindPosixTimer(uintptr_t id) {
  for (auto* timer = S().posix_timers; timer != nullptr; timer = timer->next_timer)
    if (static_cast<uintptr_t>(timer->id) == id) return timer;
  return nullptr;
}

void ReleasePosixTimer(PosixTimer* timer) {
  if (timer->references.fetch_sub(1, std::memory_order_acq_rel) == 1) delete timer;
}

bool TimerTimeValid(PosixTimerTime value) {
  return value.tv_sec >= 0 && value.tv_nsec >= 0 && value.tv_nsec < kAlarmNanos;
}

int64_t TimerNanos(PosixTimerTime value) {
  return static_cast<int64_t>(std::min(static_cast<__int128>(kAlarmMax),
      static_cast<__int128>(value.tv_sec) * kAlarmNanos + value.tv_nsec));
}

PosixTimerTime TimerTime(int64_t value) {
  return {value / kAlarmNanos, value % kAlarmNanos};
}

int64_t TimerNow(const PosixTimer& timer) {
  if (timer.absolute_realtime) {
    FILETIME time{};
    GetSystemTimePreciseAsFileTime(&time);
    const uint64_t ticks = (static_cast<uint64_t>(time.dwHighDateTime) << 32) |
                           time.dwLowDateTime;
    const __int128 nanos = (static_cast<__int128>(ticks) - kTimerEpoch) * 100;
    return static_cast<int64_t>(std::clamp(nanos, -static_cast<__int128>(kAlarmMax),
                                        static_cast<__int128>(kAlarmMax)));
  }
  return timer.clock == kTimerBoottime ? gesher::BoottimeNanos() : gesher::MonotonicNanos();
}

// Compute the next period from the original deadline, not callback latency.
int64_t TimerNext(int64_t deadline, int64_t interval, int64_t now) {
  if (deadline == 0 || now < deadline) return deadline;
  if (interval == 0 || now == kAlarmMax) return 0;
  const __int128 elapsed = static_cast<__int128>(now) - deadline;
  const __int128 next = static_cast<__int128>(now) + interval - elapsed % interval;
  return static_cast<int64_t>(std::min(next, static_cast<__int128>(kAlarmMax)));
}

PosixTimerSpec TimerSnapshot(const PosixTimer& timer) {
  const int64_t now = TimerNow(timer);
  const int64_t next = TimerNext(timer.deadline, timer.interval, now);
  const __int128 left = next == 0 ? 0 : static_cast<__int128>(next) - now;
  const int64_t remaining = static_cast<int64_t>(
      std::clamp(left, static_cast<__int128>(0), static_cast<__int128>(kAlarmMax)));
  return {TimerTime(timer.interval), TimerTime(remaining)};
}

void ArmPosixTimer(PosixTimer& timer) {
  if (timer.deleted || timer.deadline == 0 || timer.notify == kTimerNone) return;
  int64_t ticks;
  if (timer.absolute_realtime) {
    // Absolute Windows FILETIME follows adjustments to the wall clock.
    ticks = kTimerEpoch + timer.deadline / 100 + (timer.deadline % 100 != 0);
  } else {
    const __int128 left = static_cast<__int128>(timer.deadline) - TimerNow(timer);
    ticks = -static_cast<int64_t>(std::max(static_cast<__int128>(1), (left + 99) / 100));
  }
  const uint64_t bits = static_cast<uint64_t>(ticks);
  FILETIME due{static_cast<DWORD>(bits), static_cast<DWORD>(bits >> 32)};
  SetThreadpoolTimer(timer.native, &due, 0, 0);
}

int TimerOverruns(uint64_t count) {
  return static_cast<int>(std::min(count, static_cast<uint64_t>(kTimerMaxOverrun)));
}

bool TimerRecord(const BionicSiginfo& info, int id) {
  // SI_TIMER overlays si_pid/si_uid with si_timerid/si_overrun in Linux LP64.
  return info.code == kSiTimer && info.pid == id;
}

void PosixTimerDequeued(const BionicSiginfo& info) {
  if (auto* timer = FindPosixTimer(static_cast<uintptr_t>(info.pid)))
    timer->last_overrun = TimerOverruns(info.uid);
}

void ExpirePosixTimer(PosixTimer& timer) {
  bool wake_worker = false;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    if (timer.deleted || timer.deadline == 0 || timer.notify == kTimerNone) return;
    const auto now = TimerNow(timer);
    if (now < timer.deadline) {
      ArmPosixTimer(timer);  // An old callback or a clock adjustment.
      return;
    }
    uint64_t count = 1;
    if (timer.interval != 0) {
      const __int128 periods = (static_cast<__int128>(now) - timer.deadline) / timer.interval;
      count += static_cast<uint64_t>(std::min(periods, static_cast<__int128>(kTimerMaxOverrun)));
    }
    timer.deadline = TimerNext(timer.deadline, timer.interval, now);
    if (timer.notify == kTimerThread) {
      timer.thread_pending = std::min(timer.thread_pending + count,
                                     static_cast<uint64_t>(kTimerMaxOverrun) + 1);
      S().sent.notify_all();
    } else {
      const auto delivery = AlarmDeliveryLocked(timer.sig);
      if (delivery != AlarmDelivery::Ignore) {
        auto& pending = S().process_pending;
        auto* record = pending.Find(timer.sig, [&](const BionicSiginfo& info) {
          return TimerRecord(info, timer.id);
        });
        if (record != nullptr) {
          record->uid = TimerOverruns(static_cast<uint64_t>(record->uid) + count);
        } else {
          BionicSiginfo info{};
          info.signo = timer.sig;
          info.code = kSiTimer;
          info.pid = timer.id;
          info.uid = TimerOverruns(count - 1);
          info.value = timer.value;
          // Unlike ordinary kill(), a lost SI_TIMER record must not turn into
          // a fabricated SI_USER notification. Queue exhaustion is diagnosed.
          if (!pending.Push(timer.sig, info.code, info, true)) {
            std::fprintf(stderr, "gesher signal: POSIX timer %d notification queue full\n", timer.id);
          }
        }
        g_process_pending.store(pending.Mask() != 0, std::memory_order_release);
        S().sent.notify_all();
        wake_worker = delivery == AlarmDelivery::Worker;
      }
    }
    ArmPosixTimer(timer);
  }
  // The worker's queue lock precedes the signal-state lock.
  if (wake_worker) WakeAlarmWorker();
}

void CALLBACK PosixTimerExpired(PTP_CALLBACK_INSTANCE, PVOID context, PTP_TIMER) {
  ExpirePosixTimer(*static_cast<PosixTimer*>(context));
}

void PosixTimerResumed(void* context) {
  ExpirePosixTimer(*static_cast<PosixTimer*>(context));
}

void* BIONIC_SYSV PosixTimerThread(void* context) {
  auto* timer = static_cast<PosixTimer*>(context);
  ThreadState* self = Self();
  if (self != nullptr) self->mask = timer->inherited_mask;
  // Android Bionic uses a detached dedicated thread for SIGEV_THREAD. Never
  // execute guest callbacks on the Windows timer pool or under S().mutex.
  for (;;) {
    {
      std::unique_lock<std::mutex> lock(S().mutex);
      S().sent.wait(lock, [&] { return timer->deleted || timer->thread_pending != 0; });
      if (timer->deleted) break;
      timer->last_overrun = TimerOverruns(timer->thread_pending - 1);
      timer->thread_pending = 0;
    }
    timer->function(timer->value);
  }
  ReleasePosixTimer(timer);
  return nullptr;
}

// Called only after unlinking/marking deleted, or before publishing an ID.
// Joining pool/resume callbacks while holding S().mutex would deadlock.
void StopPosixTimer(PosixTimer* timer) {
  timer->resume.Reset();
  if (timer->native != nullptr) {
    SetThreadpoolTimer(timer->native, nullptr, 0, 0);
    WaitForThreadpoolTimerCallbacks(timer->native, TRUE);
    CloseThreadpoolTimer(timer->native);
  }
  ReleasePosixTimer(timer);
}

int BIONIC_SYSV PosixTimerCreate(int clock, const PosixSigevent* event, uintptr_t* id) {
  if (id == nullptr) return errno = kEFAULT, -1;
  if (clock != kTimerRealtime && clock != kTimerMonotonic && clock != kTimerBoottime) {
    // CPU and wakeup-alarm clocks require a distinct backend; do not fake them.
    return errno = (clock < 0 || clock == 2 || clock == 3 || clock == 8 || clock == 9)
        ? kENOSYS : kEINVAL, -1;
  }
  if (gesher::InForkedChild()) return errno = kENOSYS, -1;
  const int notify = event != nullptr ? event->notify : kTimerSignal;
  const int sig = event != nullptr ? event->signo : kSigalrm;
  if (notify == kTimerThreadId) return errno = kENOSYS, -1;
  if (notify != kTimerSignal && notify != kTimerNone && notify != kTimerThread)
    return errno = kEINVAL, -1;
  if (notify == kTimerSignal && !Valid(sig)) return errno = kEINVAL, -1;
  if (notify == kTimerThread && event->function == 0) return errno = kEINVAL, -1;
  ThreadState* self = Self();
  if (self == nullptr) return errno = kEAGAIN, -1;

  auto* timer = new (std::nothrow) PosixTimer();
  if (timer == nullptr) return errno = kENOMEM, -1;
  timer->clock = clock;
  timer->notify = notify;
  timer->sig = sig;
  timer->inherited_mask = self->mask.load();
  if (notify == kTimerThread) {
    auto* function = reinterpret_cast<void*>(event->function);
    if (gesher::arm64::IsGuestCode(function)) function = gesher::arm64::HostEntry(function);
    if (function == nullptr) { delete timer; return errno = kEAGAIN, -1; }
    timer->function = reinterpret_cast<void(BIONIC_SYSV*)(uint64_t)>(function);
  }
  if (notify != kTimerNone) {
    timer->native = CreateThreadpoolTimer(PosixTimerExpired, timer, nullptr);
    if (timer->native == nullptr) { delete timer; return errno = kEAGAIN, -1; }
    if (clock == kTimerBoottime) {
      const int error = timer->resume.Start(PosixTimerResumed, timer);
      if (error != 0) { StopPosixTimer(timer); return errno = error, -1; }
    }
  }
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    if (S().next_posix_timer_id <= kTimerMaxOverrun)
      timer->id = static_cast<int>(S().next_posix_timer_id++);
  }
  if (timer->id == 0) { StopPosixTimer(timer); return errno = kEAGAIN, -1; }
  timer->value = event != nullptr ? event->value : static_cast<uint64_t>(timer->id);
  if (notify == kTimerThread) {
    bionic_pthread_attr_t attr{};
    if (event->attributes != nullptr) attr = *event->attributes;
    attr.flags |= 1;  // Bionic PTHREAD_ATTR_FLAG_DETACHED.
    timer->references.fetch_add(1, std::memory_order_relaxed);
    bionic_pthread_t thread = 0;
    const int error = gesher_bionic_pthread_create(&thread, &attr, PosixTimerThread, timer);
    if (error != 0) {
      ReleasePosixTimer(timer);
      StopPosixTimer(timer);
      return errno = error, -1;
    }
  }
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    timer->next_timer = S().posix_timers;
    S().posix_timers = timer;
    *id = static_cast<uintptr_t>(timer->id);
  }
  return 0;
}

int BIONIC_SYSV PosixTimerSettime(uintptr_t id, int flags, const PosixTimerSpec* value,
                                  PosixTimerSpec* old) {
  if (value == nullptr) return errno = kEFAULT, -1;
  const auto requested = *value;  // old and new may alias.
  if ((flags & ~kTimerAbstime) != 0 || !TimerTimeValid(requested.it_value) ||
      !TimerTimeValid(requested.it_interval)) return errno = kEINVAL, -1;
  std::lock_guard<std::mutex> lock(S().mutex);
  auto* timer = FindPosixTimer(id);
  if (timer == nullptr) return errno = kEINVAL, -1;
  if (old != nullptr) *old = TimerSnapshot(*timer);
  if (timer->native != nullptr) SetThreadpoolTimer(timer->native, nullptr, 0, 0);
  timer->absolute_realtime = timer->clock == kTimerRealtime && (flags & kTimerAbstime) != 0;
  timer->interval = TimerNanos(requested.it_interval);
  const int64_t duration = TimerNanos(requested.it_value);
  timer->deadline = duration;
  if (duration != 0 && (flags & kTimerAbstime) == 0) {
    const __int128 target = static_cast<__int128>(TimerNow(*timer)) + duration;
    timer->deadline = static_cast<int64_t>(std::min(target, static_cast<__int128>(kAlarmMax)));
  }
  ArmPosixTimer(*timer);
  return 0;
}

int BIONIC_SYSV PosixTimerGettime(uintptr_t id, PosixTimerSpec* value) {
  if (value == nullptr) return errno = kEFAULT, -1;
  std::lock_guard<std::mutex> lock(S().mutex);
  auto* timer = FindPosixTimer(id);
  if (timer == nullptr) return errno = kEINVAL, -1;
  *value = TimerSnapshot(*timer);
  return 0;
}

int BIONIC_SYSV PosixTimerGetoverrun(uintptr_t id) {
  std::lock_guard<std::mutex> lock(S().mutex);
  auto* timer = FindPosixTimer(id);
  if (timer == nullptr) return errno = kEINVAL, -1;
  return timer->last_overrun;
}

int BIONIC_SYSV PosixTimerDelete(uintptr_t id) {
  PosixTimer* timer;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    PosixTimer** link = &S().posix_timers;
    while (*link != nullptr && static_cast<uintptr_t>((*link)->id) != id)
      link = &(*link)->next_timer;
    if (*link == nullptr) return errno = kEINVAL, -1;
    timer = *link;
    *link = timer->next_timer;
    timer->deleted = true;
    if (timer->notify == kTimerSignal) {
      S().process_pending.RemoveIf(timer->sig, [&](const BionicSiginfo& info) {
        return TimerRecord(info, timer->id);
      });
      // A removed record may also have carried a merged ITIMER_REAL expiry.
      if (timer->sig == kSigalrm) RearmRealTimerLocked();
      g_process_pending.store(S().process_pending.Mask() != 0, std::memory_order_release);
    }
    S().sent.notify_all();  // A SIGEV_THREAD callback may delete its own timer.
  }
  StopPosixTimer(timer);
  return 0;
}

// sys_siglist / sys_signame (bionic exports both, 65 entries).
const char* g_sys_siglist[kNsig];
const char* g_sys_signame[kNsig];

// --- signals from outside the program's threads ----------------------------------
//
// Another process's kill() reaches this one through gesher-base's mailbox
// (compat/posix/src/process.cc), on a thread-pool thread; a child's exit
// raises SIGCHLD from a wait callback. Linux delivers such a process-directed
// signal to any thread that does not block it. Here: if every program thread
// blocks it, it stays pending for the process (sigwait, a lowered mask take
// it); else a thread waiting for it (sigsuspend, pause, a sleep) takes it and
// returns EINTR; else the handler runs on the shim's signal thread, at once,
// even while the program's threads are busy.

std::atomic<bool> g_authoritative{false};
std::mutex g_queue_mutex;
std::condition_variable g_queue_cv;
struct Queued {
  int sig;
  BionicSiginfo info;
};
std::vector<Queued>* g_queue = nullptr;  // under g_queue_mutex
bool g_signal_thread_started = false;
bool g_alarm_worker_wake = false;

// Under g_queue_mutex. If a native worker cannot be created/registered, its
// already accepted ordinary external signals remain available at application
// delivery points instead of being stranded behind a nonexistent worker.
void RequeueExternalSignalsLocked() {
  std::lock_guard<std::mutex> lock(S().mutex);
  for (const auto& queued : *g_queue)
    S().process_pending.Push(queued.sig, queued.info.code, queued.info);
  g_queue->clear();
  g_signal_thread_started = false;
  g_alarm_worker_wake = false;
  g_process_pending.store(S().process_pending.Mask() != 0, std::memory_order_release);
  S().sent.notify_all();
}

DWORD WINAPI SignalThread(void*) {
  ThreadState* self = Self();
  if (self == nullptr) {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    RequeueExternalSignalsLocked();
    return 1;
  }
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    self->internal = true;
  }
  for (;;) {
    Queued q;
    {
      std::unique_lock<std::mutex> lock(g_queue_mutex);
      g_queue_cv.wait(lock, [] { return !g_queue->empty() || g_alarm_worker_wake; });
      if (g_queue->empty()) {
        g_alarm_worker_wake = false;
        q = {};
      } else {
        q = g_queue->front();
        g_queue->erase(g_queue->begin());
      }
    }
    self->mask = 0;
    if (q.sig == 0) {
      // Timers share the existing signal worker. Only dequeue a timer
      // record (or the existing ITIMER_REAL alarm), never steal an unrelated
      // queued signal. Recheck masks/disposition for every delivery.
      for (;;) {
        BionicSiginfo info{};
        BionicSigaction action{};
        int selected = 0;
        {
          std::lock_guard<std::mutex> lock(S().mutex);
          for (int sig = 1; sig < kNsig; ++sig) {
            if ((S().process_pending.Mask() & Bit(sig)) == 0) continue;
            const auto* record = S().process_pending.Peek(sig);
            if (sig != kSigalrm && (record == nullptr || record->code != kSiTimer)) continue;
            if (AlarmDeliveryLocked(sig) != AlarmDelivery::Worker ||
                !ClaimActionLocked(self, sig, &action)) continue;
            selected = sig;
            PopProcessPending(sig, &info);
            g_process_pending.store(S().process_pending.Mask() != 0, std::memory_order_release);
            break;
          }
        }
        if (selected == 0) break;
        Dispatch(self, selected, info, action);
      }
      continue;
    }
    if (Run(self, q.sig, q.info) != 0) {
      // A concurrent disposition change may now require an unsupported
      // frame. Preserve this external record for synchronous waiting.
      std::lock_guard<std::mutex> lock(S().mutex);
      S().process_pending.Push(q.sig, q.info.code, q.info);
      g_process_pending.store(true, std::memory_order_release);
      S().sent.notify_all();
    }
  }
}

void WakeSignalThreadLocked() {
  if (!g_signal_thread_started) {
    HANDLE t = CreateThread(nullptr, 1u << 20, SignalThread, nullptr, 0, nullptr);
    if (t == nullptr) {
      RequeueExternalSignalsLocked();
      return;
    }
    CloseHandle(t);
    g_signal_thread_started = true;
  }
  g_queue_cv.notify_all();
}

void RunOnSignalThread(int sig, const BionicSiginfo& info) {
  std::lock_guard<std::mutex> lock(g_queue_mutex);
  if (g_queue == nullptr) g_queue = new std::vector<Queued>();
  g_queue->push_back({sig, info});
  WakeSignalThreadLocked();
}

void WakeAlarmWorker() {
  std::lock_guard<std::mutex> lock(g_queue_mutex);
  if (g_queue == nullptr) g_queue = new std::vector<Queued>();
  g_alarm_worker_wake = true;
  WakeSignalThreadLocked();
}

[[noreturn]] void TerminateBySignal(int sig) {
  if (gesher::InForkedChild()) TerminateProcess(GetCurrentProcess(), gesher::ForkSignalExitCode(sig));
  std::fflush(stdout);
  std::fflush(stderr);
  ExitProcess(gesher::SignalExitCode(sig));
}

// gesher-base's hook: called with every signal another process sends. C
// linkage, so its type matches the gesher_signal_hook pointer exactly.
extern "C" int GesherBaseHook(int sig, int sender) {
  return DeliverExternalSignal(sig, sender, kSiUser, 0, g_authoritative.load()) ? 1 : 0;
}

}  // namespace

// --- waits a directed signal interrupts (shim_internal.h) -----------------------

gesher_futex_interrupt* AttachSignalInterrupt() {
  ThreadState* self = Self();
  if (self == nullptr) return nullptr;
  gesher_futex_interrupt_attach(&self->futex_cell);
  return &self->futex_cell;
}

void DetachSignalInterrupt() { gesher_futex_interrupt_attach(nullptr); }

int DeliverAfterInterrupt() {
  // A handler's own interrupted wait nests in an outer delivery: its result
  // is its own, and the outer delivery's flags come back unchanged.
  const bool outer_ran = t_handler_ran, outer_no_restart = t_handler_no_restart;
  t_handler_ran = false;
  t_handler_no_restart = false;
  DeliverPendingSignals();
  const int result = !t_handler_ran ? kNoHandler
                     : t_handler_no_restart ? kHandlersWithoutRestart : kHandlersRestart;
  t_handler_ran = outer_ran;
  t_handler_no_restart = outer_no_restart;
  return result;
}

bool InterruptibleAddressWait(volatile void* address, const void* compare, size_t size,
                              DWORD ms) {
  ThreadState* self = Self();
  if (self == nullptr) return WaitOnAddress(address, const_cast<void*>(compare), size, ms) ||
                              GetLastError() != ERROR_TIMEOUT;
  gesher_futex_interrupt* cell = &self->futex_cell;
  AcquireSRWLockExclusive(&cell->lock);
  cell->address = address;
  ReleaseSRWLockExclusive(&cell->lock);
  const ULONGLONG start = GetTickCount64();
  bool woke = false;
  for (;;) {
    if (cell->requested != 0) { woke = true; break; }
    DWORD left = ms;
    if (ms != INFINITE) {
      const ULONGLONG elapsed = GetTickCount64() - start;
      left = elapsed >= ms ? 0 : static_cast<DWORD>(ms - elapsed);
    }
    // A request between the check above and the wait below wakes no one:
    // once another thread has directed a signal at this one, a blocked wait
    // rechecks every second instead of sleeping on such a lost wake.
    const bool sliced = left > 1000 && self->directed_target.load(std::memory_order_seq_cst);
    const DWORD slice = sliced ? 1000 : left;
    if (WaitOnAddress(address, const_cast<void*>(compare), size, slice) ||
        GetLastError() != ERROR_TIMEOUT) {
      woke = true;
      break;
    }
    if (!sliced) break;  // the caller's timeout
    if (std::memcmp(const_cast<const void*>(address), compare, size) != 0) { woke = true; break; }
  }
  AcquireSRWLockExclusive(&cell->lock);
  cell->address = nullptr;
  ReleaseSRWLockExclusive(&cell->lock);
  // As a futex wait a handler interrupted: the caller rechecks its word. A
  // signal whose request a real wake overtook is delivered here too.
  if (InterlockedExchange(&cell->requested, 0) != 0) woke = true;
  if (DeliverAfterInterrupt() != kNoHandler) woke = true;
  return woke;
}

bool DeliverExternalSignal(int sig, int sender_pid, int code, int status, bool owned) {
  if (!Valid(sig)) return false;
  BionicSigaction act;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    act = S().actions[sig];
  }
  if (act.handler == kSigDfl && !owned) return false;  // gesher-base's (ART's) signal
  if (act.handler == kSigIgn) return true;
  if (act.handler == kSigDfl) {
    // Stop signals have no effect here (SIGSTOP itself never comes this way).
    if (DefaultIgnores(sig) || sig == 20 || sig == 21 || sig == 22) return true;
    TerminateBySignal(sig);
  }
  BionicSiginfo info = MakeInfo(sig, code, static_cast<uint64_t>(static_cast<uint32_t>(status)));
  info.pid = sender_pid;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    bool any_thread = false, all_block = true, waiter = false;
    for (auto& entry : S().threads) {
      ThreadState* t = entry.second;
      if (t->internal) continue;
      any_thread = true;
      if ((t->mask & Bit(sig)) == 0) all_block = false;
      if ((t->waiting_for & Bit(sig)) != 0) waiter = true;
    }
    if ((any_thread && all_block) || waiter || (act.sa_flags & (kSaSiginfo | kSaOnstack)) != 0) {
      // This legacy external path supplies SI_USER / SIGCHLD. Actions that
      // require an application frame stay pending instead of receiving a
      // fabricated frame on the shim-owned signal thread.
      if (!S().process_pending.Push(sig, code, info)) return false;
      g_process_pending.store(true, std::memory_order_release);
      S().sent.notify_all();
      return true;
    }
  }
  RunOnSignalThread(sig, info);
  return true;
}

// --- fork (ADR 0092) -------------------------------------------------------------

// The child has only the forking thread, no signal thread, and (as on Linux)
// no pending signals. (Its locks are in the fork set.)
void SignalForkChild() {
  ThreadState* self = t_state;
  for (auto it = S().threads.begin(); it != S().threads.end();) {
    if (it->second == self) {
      ++it;
    } else {
      it = S().threads.erase(it);  // never deleted: nothing of it runs in the child
    }
  }
  if (self != nullptr) {
    if (self->lifetime != nullptr) CloseHandle(self->lifetime);
    self->lifetime = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self->lifetime,
                    THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0);
    self->retirement_wait = nullptr;  // the parent's thread pool's
    self->pending.Clear();
    self->any_pending.store(false, std::memory_order_relaxed);
    self->waiting_for = 0;
    // Its futex interrupt cell: another thread requesting an interrupt may
    // have held its lock at the clone, and no request is pending in the child
    // (no signal is). This thread is in fork, not in a wait.
    self->futex_cell = GESHER_FUTEX_INTERRUPT_INIT;
  }
  S().process_pending.Clear();
  g_process_pending.store(false, std::memory_order_relaxed);
  if (g_queue != nullptr) g_queue->clear();
  g_signal_thread_started = false;
  g_alarm_worker_wake = false;
  // POSIX timers are not inherited across fork. Do not touch copied parent
  // threadpool or resume registrations; the child does not own those handles.
  S().posix_timers = nullptr;
  S().real_timer = nullptr;  // The parent's thread pool does not run in the child.
  S().real_deadline = 0;
  S().real_interval = 0;
  S().real_armed = false;
}

bool SignalsAuthoritative() { return g_authoritative.load(); }

bool ChildrenAutoReaped() {
  constexpr int kSaNocldwait = 1;
  std::lock_guard<std::mutex> lock(S().mutex);
  const BionicSigaction& act = S().actions[17];
  return act.handler == kSigIgn || (act.sa_flags & kSaNocldwait) != 0;
}

void InstallSignalHook(bool authoritative) {
  if (authoritative) g_authoritative.store(true);
  gesher_signal_hook = &GesherBaseHook;
  gesher_fault_hook = &GesherBionicFaultHook;
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace {
// A wait shorter than a millisecond, on this thread's high-resolution waitable
// timer (Windows 10 1803 and later): it sleeps, where a zero-millisecond
// condition-variable wait returns at once. Without such a timer, the thread
// gives up the rest of its time slice instead.
//
// The timer belongs to the process that created it. A forked child
// (RtlCloneUserProcess) copies this thread-local value but not the handle,
// which is not inheritable: the same number may later name another object of
// the child's (another thread's timer), so the child creates its own and
// leaves the copied number alone. The wait is bounded too: the timer is due in
// under a millisecond.
void SleepBelowMillisecond(std::chrono::steady_clock::duration left) {
  struct Timer {
    HANDLE handle = nullptr;
    DWORD process = 0;
    bool closed = false;  // after this thread's destructor (a later thread-exit callback)
    ~Timer() {
      if (handle != nullptr && process == GetCurrentProcessId()) CloseHandle(handle);
      handle = nullptr;
      closed = true;
    }
  };
  thread_local Timer timer;
  const DWORD self = GetCurrentProcessId();
  if (!timer.closed && (timer.handle == nullptr || timer.process != self)) {
    timer.handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    timer.process = self;
  }
  const int64_t hundreds =
      std::chrono::duration_cast<std::chrono::nanoseconds>(left).count() / 100;
  LARGE_INTEGER due;
  due.QuadPart = -std::max<int64_t>(hundreds, 1);  // relative, in 100 ns units
  if (timer.handle != nullptr && SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE)) {
    WaitForSingleObject(timer.handle, 2);
  } else {
    SwitchToThread();
  }
}
}  // namespace

namespace {
bool SleepWithObservation(uint32_t ms, uint32_t* left_ms,
                          void (*observe)(void*), void* context, int* error,
                          int64_t boottime_deadline = -1,
                          const std::atomic<uint64_t>* generation = nullptr,
                          uint64_t observed = 0) {
  if (error != nullptr) *error = 0;
  ThreadState* self = Self();
  if (self == nullptr) {
    if (error != nullptr) *error = kEAGAIN;
    return false;
  }
  // Preserve the older wait entry's delivery behavior. The observed entry
  // must see an already-pending signal as an interruption too, before any
  // handler runs; otherwise nanosleep would silently consume it and sleep.
  if (observe == nullptr) {
    int result = DeliverAll(self);
    if (result != 0) {
      if (error != nullptr) *error = result;
      return false;
    }
  }
  auto start = std::chrono::steady_clock::now();
  auto deadline = start + std::chrono::milliseconds(ms);
  bool interrupted = false;
  int interrupted_signal = 0;
  BionicSiginfo interrupted_info{};
  BionicSigaction interrupted_action{};
  {
    std::unique_lock<std::mutex> lock(S().mutex);
    for (;;) {
      uint64_t deliverable = (self->pending.Mask() | S().process_pending.Mask()) & ~self->mask;
      if (observe != nullptr && deliverable != 0) {
        // Ignored signals do not interrupt nanosleep. Discard these pending
        // instances while holding the same lock as the action/queue state.
        for (int sig = 1; sig < kNsig; ++sig) {
          if ((deliverable & Bit(sig)) == 0) continue;
          uintptr_t handler = S().actions[sig].handler;
          if (handler == kSigIgn || (handler == kSigDfl && DefaultIgnores(sig))) {
            self->pending.Discard(sig);
            S().process_pending.Discard(sig);
            deliverable &= ~Bit(sig);
          }
        }
        self->any_pending.store(self->pending.Mask() != 0, std::memory_order_relaxed);
        g_process_pending.store(S().process_pending.Mask() != 0, std::memory_order_relaxed);
      }
      if (deliverable != 0) {
        if (observe != nullptr) {
          // Claim the waking signal before unlocking. Another waiting thread
          // may otherwise consume a process signal before our handler runs.
          for (int sig = 1; sig < kNsig; ++sig) {
            if ((deliverable & Bit(sig)) == 0) continue;
            if (!ClaimActionLocked(self, sig, &interrupted_action)) {
              self->waiting_for = 0;
              if (error != nullptr) *error = kENOSYS;
              return false;
            }
            interrupted_signal = sig;
            if ((self->pending.Mask() & Bit(sig)) != 0) {
              Pop(self->pending, sig, &interrupted_info);
            } else {
              PopProcessPending(sig, &interrupted_info);
            }
            self->any_pending.store(self->pending.Mask() != 0, std::memory_order_relaxed);
            g_process_pending.store(S().process_pending.Mask() != 0, std::memory_order_relaxed);
            break;
          }
        }
        interrupted = true;
        break;
      }
      if (generation != nullptr && generation->load(std::memory_order_acquire) != observed) break;
      self->waiting_for = ~self->mask;
      if (generation != nullptr && ms == 0) {
        S().sent.wait(lock);
      } else if (boottime_deadline >= 0) {
        const int64_t now = gesher::BoottimeNanos();
        if (now >= boottime_deadline) break;
        const int64_t left = boottime_deadline - now;
        const int64_t millis = std::min<int64_t>(left / 1000000 + (left % 1000000 != 0),
                                               0x7ffffffe);
        // The resume callback takes this same mutex before notifying. A resume
        // between this clock check and wait cannot be lost; an earlier resume
        // is already reflected by the deadline predicate above.
        S().sent.wait_for(lock, std::chrono::milliseconds(millis));
      } else {
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left <= std::chrono::steady_clock::duration::zero()) break;
        if (left < std::chrono::milliseconds(1)) {
          // The condition variable waits whole milliseconds, rounded down:
          // the last one before the deadline would be a busy loop of zero
          // waits (a usleep loop then takes a whole CPU). It is slept on a
          // high-resolution timer, without the lock. Past the deadline it
          // ends as a timed-out wait does (a signal sent meanwhile is then
          // delivered after a completed sleep); before it, the loop checks
          // the signals and the deadline again.
          lock.unlock();
          SleepBelowMillisecond(left);
          lock.lock();
          if (std::chrono::steady_clock::now() >= deadline) break;
          continue;
        }
        if (S().sent.wait_until(lock, deadline) == std::cv_status::timeout) break;
      }
    }
    self->waiting_for = 0;
  }
  if (left_ms != nullptr) {
    auto now = std::chrono::steady_clock::now();
    *left_ms = now >= deadline ? 0
                               : static_cast<uint32_t>(
                                     std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
  }
  if (interrupted) {
    if (observe != nullptr) observe(context);
    if (interrupted_signal != 0) Dispatch(self, interrupted_signal, interrupted_info,
                                         interrupted_action);
    int result = DeliverAll(self);
    if (interrupted_signal == 0 && result != 0 && error != nullptr) *error = result;
  }
  return interrupted;
}
}  // namespace

bool InterruptibleSleep(uint32_t ms, uint32_t* left_ms, int* error = nullptr) {
  return SleepWithObservation(ms, left_ms, nullptr, nullptr, error);
}

bool InterruptibleSleepObserved(uint32_t ms, void (*observe)(void*), void* context,
                                int* error = nullptr) {
  return SleepWithObservation(ms, nullptr, observe, context, error);
}

int InterruptibleBoottimeSleepObserved(int64_t deadline, void (*observe)(void*), void* context) {
  gesher::ResumeSubscription resume;
  const int error = resume.Start([](void*) {
    std::lock_guard<std::mutex> lock(S().mutex);
    S().sent.notify_all();
  }, nullptr);
  if (error != 0) return error;
  // SleepWithObservation drops the signal-state lock before this subscription
  // is destroyed, so joining a resume callback cannot deadlock its notifier.
  int delivery_error = 0;
  bool interrupted = SleepWithObservation(0, nullptr, observe, context, &delivery_error, deadline);
  return delivery_error != 0 ? delivery_error : interrupted ? kEINTR : 0;
}

void DeliverPendingSignals() {
  ThreadState* self = t_state;
  if (self == nullptr) {
    // A sender may have made this thread's state (and queued for it) before
    // the thread itself ever used one: bind it then.
    if (!g_process_pending.load(std::memory_order_relaxed) &&
        !g_directed_pending.load(std::memory_order_acquire)) return;
    self = Self();
    if (self == nullptr) return;
  } else if (!self->any_pending.load(std::memory_order_acquire) &&
             !g_process_pending.load(std::memory_order_relaxed)) {
    return;
  }
  DeliverAll(self);
}

// A blocking wait's slice (wait4): EINTR if a signal handler without
// SA_RESTART ran during it, as Linux interrupts the wait; with SA_RESTART, or
// when no handler ran, the wait goes on. The same SA_RESTART record as the
// futex waits' (DeliverAfterInterrupt): Dispatch sets it, and an outer
// delivery's record comes back unchanged.
int InterruptibleWaitPoint(uint32_t ms, const std::atomic<uint64_t>& generation,
                           uint64_t observed) {
  const bool outer_ran = t_handler_ran, outer_no_restart = t_handler_no_restart;
  t_handler_ran = false;
  t_handler_no_restart = false;
  int error = 0;
  SleepWithObservation(ms, nullptr, [](void*) {}, nullptr, &error, -1, &generation, observed);
  const bool interrupt = t_handler_ran && t_handler_no_restart;
  t_handler_ran = outer_ran;
  t_handler_no_restart = outer_no_restart;
  if (error != 0) return error;
  return interrupt ? kEINTR : 0;
}

void NotifyInterruptibleWaiters() {
  // Pair with the check before arming the condition in SleepWithObservation.
  std::lock_guard<std::mutex> lock(S().mutex);
  S().sent.notify_all();
}

void RegisterSignal(SymbolTable& t) {
#define E(name, fn) t[name] = reinterpret_cast<void*>(&fn)
  E("__libc_current_sigrtmin", CurrentSigrtmin);
  E("__libc_current_sigrtmax", CurrentSigrtmax);
  E("sigaction", Sigaction);
  E("sigaction64", Sigaction);
  E("signal", Signal);
  E("bsd_signal", Signal);
  E("sysv_signal", Signal);
  E("sigemptyset", Sigemptyset);
  E("sigemptyset64", Sigemptyset);
  E("sigfillset", Sigfillset);
  E("sigfillset64", Sigfillset);
  E("sigaddset", Sigaddset);
  E("sigaddset64", Sigaddset);
  E("sigdelset", Sigdelset);
  E("sigdelset64", Sigdelset);
  E("sigismember", Sigismember);
  E("sigismember64", Sigismember);
  E("sigprocmask", Sigprocmask);
  E("sigprocmask64", Sigprocmask);
  E("pthread_sigmask", PthreadSigmask);
  E("pthread_sigmask64", PthreadSigmask);
  E("raise", Raise);
  E("kill", Kill);
  E("killpg", Killpg);
  E("sigqueue", Sigqueue);
  E("pthread_kill", PthreadKill);
  E("tgkill", Tgkill);
  E("tkill", Tkill);
  E("__gesher_deliver_signals", DeliverSignalsToGuestThread);
  E("sigpending", Sigpending);
  E("sigpending64", Sigpending);
  E("sigwait", Sigwait);
  E("sigwait64", Sigwait);
  E("sigwaitinfo", Sigwaitinfo);
  E("sigwaitinfo64", Sigwaitinfo);
  E("sigtimedwait", Sigtimedwait);
  E("sigtimedwait64", Sigtimedwait);
  E("sigsuspend", Sigsuspend);
  E("sigsuspend64", Sigsuspend);
  E("pause", Pause);
  E("sigaltstack", Sigaltstack);
  E("strsignal", Strsignal);
  E("psignal", Psignal);
  E("abort", Abort);
  E("alarm", Alarm);
  E("__gesher_alarm_syscall", AlarmSyscall);
  E("getitimer", Getitimer);
  E("setitimer", Setitimer);
  E("timer_create", PosixTimerCreate);
  E("timer_settime", PosixTimerSettime);
  E("timer_gettime", PosixTimerGettime);
  E("timer_getoverrun", PosixTimerGetoverrun);
  E("timer_delete", PosixTimerDelete);
#undef E
  for (int i = 1; i < kNsig; ++i) {
    g_sys_siglist[i] = i < 32 ? kDescriptions[i] : "Real-time signal";
    g_sys_signame[i] = i < 32 ? kNames[i] : "RT";
  }
  t["sys_siglist"] = g_sys_siglist;
  t["sys_signame"] = g_sys_signame;
}

}  // namespace gesher::bionic

// fork (gesher/fork.h): the signal queue and state in a forked child.
GESHER_FORK_LOCK(gesher::kForkOrderProcess, std::mutex, gesher::bionic::g_queue_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderProcess, std::mutex, gesher::bionic::S().mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLeaf, std::condition_variable, gesher::bionic::S().sent);
GESHER_FORK_LOCK(gesher::kForkOrderLeaf, std::condition_variable, gesher::bionic::g_queue_cv);
