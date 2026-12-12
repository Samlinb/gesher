// gesher-base: synchronous signals from Windows exceptions, and stack growth
// for stack probes.
//
// ART's compiled code and nterp rely on faults (docs/decisions/0033):
//   - implicit null checks: a load through a null reference faults, and
//     ART's SIGSEGV handler turns the fault into a NullPointerException;
//   - implicit stack overflow checks: each method's entry reads the stack
//     ART_STACK_OVERFLOW_GAP bytes below rsp (`testq %rax, -gap(%rsp)`); at
//     the bottom of the stack that read hits ART's protected pages, and the
//     handler throws StackOverflowError.
//
// A vectored exception handler, first in the chain, does three things:
//
// 1. Stack growth. Windows commits a thread's stack page by page through a
//    guard page below the committed part; a read further down than the guard
//    page (a stack probe) is an access violation on reserved memory. When the
//    faulting address is in the current thread's stack reservation, above
//    its committed part, and reserved only, the pages down to it are
//    committed, a guard page is put below them, TEB.StackLimit follows, and
//    the instruction is retried. ART's protected pages at the bottom of the
//    stack are committed (no access) by mprotect (mman.cc), so a probe that
//    reaches them is not mistaken for growth; nothing below them is grown.
//    Likewise, an access that raced madvise(MADV_DONTNEED) of private pages
//    (decommitted and committed again, mman.cc) is retried once they are
//    back, as Linux would have read zeros there.
//
// 2. Signals. Each exception becomes the signal the same machine event raises
//    on Linux (Classify): an access violation SIGSEGV (SEGV_MAPERR for an
//    address with no committed page, SEGV_ACCERR for a protected one, si_addr
//    the faulting data address); an illegal instruction SIGILL (x86-64
//    ILL_ILLOPN, arm64 ILL_ILLOPC; a BRK on arm64 SIGTRAP); a privileged
//    instruction on x86-64 SIGSEGV with SI_KERNEL (#GP); integer divide by
//    zero and overflow SIGFPE FPE_INTDIV; floating-point exceptions SIGFPE
//    with the code MXCSR names; int3 and BRK SIGTRAP (x86-64: SI_KERNEL, the
//    pc after the int3); single step SIGTRAP TRAP_TRACE; misalignment SIGBUS
//    BUS_ADRALN; an unreadable page of a mapped file SIGBUS BUS_ADRERR. On
//    x86-64 the ucontext also carries the trap number and the page-fault
//    error code (REG_TRAPNO, REG_ERR, REG_CR2), as crash reporters and
//    runtimes read them. The signal goes to the handler installed with
//    sigaction (libsigchain's, in ART processes), with a Linux siginfo_t and
//    a ucontext_t made from the CONTEXT. Whatever the handler changes in the
//    ucontext goes back into the CONTEXT, and execution continues there, as
//    after sigreturn. The default action of SIGSEGV, SIGBUS, SIGILL and SIGFPE
//    is a gesher-base handler that only records that nobody took the fault.
//    (libsigchain forwards faults it does not handle to the action it found
//    when it claimed the signal; ART's own fatal handler does not sit there,
//    ART patch 0813.) A fault no handler here took is offered to the loaded
//    (bionic) code's own handler (gesher/fault_hook.h), as libsigchain on
//    Android passes it to the application's. If that takes none either, a
//    process with a crash reporter (ART's report, gesher_set_fault_reporter)
//    reports it and ends with the signal's exit status, as debuggerd and the
//    kernel do; without one the exception goes on to Windows' own handling
//    (SEH, the crash reporter). A fault whose signal the thread blocks is
//    not delivered (force_sig_fault). Exceptions Windows code raises and
//    handles itself (breakpoints, single steps, in-page errors, misalignment,
//    floating-point and privileged-instruction exceptions) are left to
//    Windows altogether when raised in a Windows module, and no fault raised
//    in one reaches a loaded .so's handler or the reporter.
//
// 3. Stack overflow (docs/decisions/0036). Windows' own stack growth (a
//    guard page that moves down as it is touched) cannot be stopped above
//    ART's protected region: each guard page fault makes the next page down
//    a guard page, committed or not, and when the guard reaches the stack
//    guarantee at the bottom the kernel commits what is left and raises
//    EXCEPTION_STACK_OVERFLOW instead, on whatever touched it - for compiled
//    code and nterp, the stack probe. That exception is delivered as SIGSEGV
//    at its address, like the access violation it stands for, so ART's
//    handler throws StackOverflowError. ART's protected region sits right
//    above the guarantee (pthread_attr_getguardsize reports it), so the probe
//    that raises it is the one that would have hit the region; afterwards the
//    whole stack is committed, ART protects its region again, and the next
//    overflow on the thread is an access violation there. The handler runs
//    below the probing frame, ART_STACK_OVERFLOW_GAP (32 KiB) above the
//    region: no alternate stack is needed.
//    Native code that overflows (a push, a call) leaves no stack to run a
//    handler on: it is delivered only to an SA_ONSTACK handler while the
//    thread has an alternate signal stack, as on Linux, and otherwise goes
//    to Windows' own handling.
//
// 4. Alternate signal stacks (sigaltstack, gesher/signal_stack.h). A handler
//    with SA_ONSTACK runs on the thread's alternate stack, with its siginfo
//    and ucontext there, as the kernel builds the frame, unless the faulting
//    code already ran on it. Windows dispatches the exception on the faulting
//    stack; this handler switches before it builds the frame. While the
//    handler runs, the thread's TEB stack limits span both stacks
//    (gesher_call_on_stack), so frame-based exception dispatch from inside
//    it (SEH, C++ exceptions, the crash report of a second fault) works.
//    A delivered native overflow puts a guard page back (RearmStackGuard),
//    so the thread's next overflow is delivered too.

#include <gesher/fault_hook.h>
#include <gesher/fork.h>
#include <gesher/robust_futex.h>
#include <gesher/signal_stack.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <windows.h>
#include <psapi.h>

#include <pthread.h>

#include <atomic>
#include <cwchar>
#include <initializer_list>

#include "internal.h"

namespace {

constexpr uintptr_t kPage = 4096;

thread_local bool t_unhandled = false;

// The deliveries running on this thread, outermost first: where each one's
// frame is (a cookie in Deliver, below which its handler runs) and the bottom
// of the stack that frame is on. A handler that leaves by siglongjmp, as
// handlers of synchronous faults often do, never returns to Deliver to pop
// its entry, so each fault first drops the entries whose frames it is not
// running inside (Depth): a fault inside a handler has its stack pointer
// below that handler's frame, on the same stack, with the frame still
// intact. A count kept by Deliver alone would remember every delivery left
// by a jump: after two, no fault on the thread would be delivered again.
struct ActiveDelivery {
  uintptr_t frame;
  uintptr_t low;
};
constexpr int kMaxDepth = 2;
constexpr uintptr_t kFrameCookie = static_cast<uintptr_t>(0x9e3779b97f4a7c15ull);
thread_local ActiveDelivery t_active[kMaxDepth];
thread_local int t_depth = 0;

bool Running(const ActiveDelivery& delivery, uintptr_t sp) {
  if (sp < delivery.low || sp >= delivery.frame) return false;
  // Read without trusting the frame to be mapped still: a jump may have left
  // an alternate stack that was freed since.
  uintptr_t cookie = 0;
  SIZE_T read = 0;
  return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(delivery.frame),
                           &cookie, sizeof(cookie), &read) &&
         read == sizeof(cookie) && cookie == (delivery.frame ^ kFrameCookie);
}

// How many deliveries the code interrupted at `sp` runs inside.
int Depth(uintptr_t sp) {
  while (t_depth > 0 && !Running(t_active[t_depth - 1], sp)) --t_depth;
  return t_depth;
}

// The bottom of the stack the frame at `at` (of the delivery at `depth`) is
// on: the alternate stack the delivery started with (SS_AUTODISARM may have
// disarmed it since; checked first, as it may be an array on the thread's own
// stack), the stack of the delivery it is nested in (it ran there, below that
// frame, unswitched: with SS_AUTODISARM the alternate stack is disarmed by
// then), the thread's own, or else the allocation the frame is in. Never
// unknown: a delivery counted while its stack is in use by anything below
// its frame would keep counting after a jump left it.
uintptr_t StackLow(uintptr_t at, const gesher::signals::AltStack& alt, int depth) {
  if (alt.size != 0 && at > alt.sp && at - alt.sp <= alt.size) return alt.sp;
  if (depth > 0) {
    const ActiveDelivery& outer = t_active[depth - 1];
    if (at >= outer.low && at < outer.frame) return outer.low;
  }
  uintptr_t low = 0, high = 0;
  gesher::signals::OwnStackRange(&low, &high);
  if (at >= low && at < high) return low;
  MEMORY_BASIC_INFORMATION mbi;
  if (VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi)) != 0) {
    return reinterpret_cast<uintptr_t>(mbi.AllocationBase);
  }
  return at & ~(kPage - 1);
}

// GESHER_TRACE_SIGNALS=1: the first 200 exceptions this handler sees, and what
// became of them, on stderr.
LONG g_traced = 0;
LONG g_sentinel_traced = 0;
bool Tracing() {
  static const bool on = getenv("GESHER_TRACE_SIGNALS") != nullptr;
  return on;
}
void TraceStackWords(const CONTEXT* context) {
  // A system-DLL RIP/PC does not identify its caller. Read a bounded snapshot
  // without dereferencing suspect stack pointers or unwinding corrupted state.
  // These are candidate code addresses in stack words, not proven frames.
  DWORD64 words[64]{};
  SIZE_T bytes = 0;
#if defined(__x86_64__)
  const void* sp = reinterpret_cast<const void*>(context->Rsp);
#elif defined(__aarch64__)
  const void* sp = reinterpret_cast<const void*>(context->Sp);
#else
  const void* sp = nullptr;
#endif
  if (sp != nullptr) {
    ReadProcessMemory(GetCurrentProcess(), sp, words, sizeof(words), &bytes);
  }
  DWORD64 printed[8]{};
  size_t count = 0;
  for (size_t index = 0; index < bytes / sizeof(words[0]) && count < 8; ++index) {
    DWORD64 pc = words[index];
    bool duplicate = false;
    for (size_t previous = 0; previous < count; ++previous) duplicate |= printed[previous] == pc;
    MEMORY_BASIC_INFORMATION memory{};
    if (duplicate || VirtualQuery(reinterpret_cast<void*>(pc), &memory, sizeof(memory)) == 0 ||
        memory.State != MEM_COMMIT ||
        (memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                           PAGE_EXECUTE_WRITECOPY)) == 0) continue;
    printed[count++] = pc;
    HMODULE module = nullptr;
    char name[MAX_PATH] = "?";
    DWORD64 base = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCSTR>(pc), &module) &&
        GetModuleFileNameA(module, name, sizeof(name)) != 0) base = reinterpret_cast<DWORD64>(module);
    const char* file = strrchr(name, '\\');
    fprintf(stderr, "gesher-signal: stack word +0x%llx code %s+0x%llx (0x%llx)\n",
            static_cast<unsigned long long>(index * sizeof(words[0])), file ? file + 1 : name,
            static_cast<unsigned long long>(pc - base), static_cast<unsigned long long>(pc));
  }
}

void Trace(const EXCEPTION_RECORD* rec, const CONTEXT* c, const char* what, bool sentinel = false) {
  static const bool sentinel_on = getenv("GESHER_TRACE_INVALID_SENTINEL") != nullptr;
  if (!(Tracing() || (sentinel && sentinel_on)) ||
      InterlockedIncrement(sentinel ? &g_sentinel_traced : &g_traced) > (sentinel ? 8 : 200)) return;
  ULONG_PTR fault = rec->NumberParameters >= 2 ? rec->ExceptionInformation[1] : 0;
  HMODULE module = nullptr;
  char name[MAX_PATH] = "?";
  uintptr_t base = 0;
#if defined(__x86_64__)
  uintptr_t pc = c->Rip;
#elif defined(__aarch64__)
  uintptr_t pc = c->Pc;
#else
  uintptr_t pc = 0;
#endif
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCSTR>(pc), &module) &&
      GetModuleFileNameA(module, name, sizeof(name)) != 0) {
    base = reinterpret_cast<uintptr_t>(module);
  }
  const char* file = strrchr(name, '\\');
#if defined(__x86_64__)
  fprintf(stderr,
          "gesher-signal: thread %lu code 0x%08lx address 0x%llx rip %s+0x%llx (0x%llx) rsp 0x%llx: %s\n",
          GetCurrentThreadId(), rec->ExceptionCode, static_cast<unsigned long long>(fault),
          file != nullptr ? file + 1 : name, static_cast<unsigned long long>(c->Rip - base),
          static_cast<unsigned long long>(c->Rip), static_cast<unsigned long long>(c->Rsp), what);
  if (sentinel) {
    const char* access = rec->NumberParameters >= 2 && rec->ExceptionInformation[0] == 0 ? "read" :
                         rec->NumberParameters >= 2 && rec->ExceptionInformation[0] == 1 ? "write" :
                         rec->NumberParameters >= 2 && rec->ExceptionInformation[0] == 8 ? "execute" : "unknown";
    fprintf(stderr,
            "gesher-signal: access=%s rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx rbp=%016llx\n"
            "gesher-signal: rsi=%016llx rdi=%016llx r8=%016llx r9=%016llx r10=%016llx r11=%016llx\n",
            access, c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rbp, c->Rsi, c->Rdi, c->R8, c->R9, c->R10, c->R11);
    TraceStackWords(c);
    fflush(stderr);
  }
#elif defined(__aarch64__)
  fprintf(stderr,
          "gesher-signal: thread %lu code 0x%08lx address 0x%llx pc %s+0x%llx (0x%llx) sp 0x%llx: %s\n",
          GetCurrentThreadId(), rec->ExceptionCode, static_cast<unsigned long long>(fault),
          file != nullptr ? file + 1 : name, static_cast<unsigned long long>(c->Pc - base),
          static_cast<unsigned long long>(c->Pc), static_cast<unsigned long long>(c->Sp), what);
  if (sentinel) {
    const char* access = rec->NumberParameters >= 2 && rec->ExceptionInformation[0] == 0 ? "read" :
                         rec->NumberParameters >= 2 && rec->ExceptionInformation[0] == 1 ? "write" :
                         rec->NumberParameters >= 2 && rec->ExceptionInformation[0] == 8 ? "execute" : "unknown";
    fprintf(stderr,
            "gesher-signal: access=%s x0=%016llx x1=%016llx x2=%016llx x3=%016llx fp=%016llx lr=%016llx\n",
            access, c->X[0], c->X[1], c->X[2], c->X[3], c->Fp, c->Lr);
    TraceStackWords(c);
    fflush(stderr);
  }
#endif
}

void Unhandled(int, siginfo_t*, void*) { t_unhandled = true; }

bool GrowStack(uintptr_t addr) {
  NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
  ULONG_PTR low = 0;
  ULONG_PTR high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  const uintptr_t limit = reinterpret_cast<uintptr_t>(tib->StackLimit);
  if (addr < low || addr >= limit) return false;
  // Leave the bottom of the stack ungrown: what Windows keeps (the stack
  // guarantee) and the page above it, where ART puts its protected region for
  // implicit stack overflow checks (its compiled code and nterp probe the
  // stack GAP bytes ahead, ADR 0033). A probe that skips over the region
  // faults there, and ART throws StackOverflowError.
  if (addr - low < gesher::StackBottomReserve() + kPage) return false;
  const uintptr_t page = addr & ~(kPage - 1);
  MEMORY_BASIC_INFORMATION mbi;
  if (VirtualQuery(reinterpret_cast<void*>(page), &mbi, sizeof(mbi)) == 0 ||
      mbi.State != MEM_RESERVE) {
    return false;  // committed: ART's protected pages, or not the stack's
  }
  // [page, limit): reserved pages and the old guard page just below limit.
  if (VirtualAlloc(reinterpret_cast<void*>(page), limit - page, MEM_COMMIT, PAGE_READWRITE) ==
      nullptr) {
    return false;
  }
  DWORD old;
  VirtualProtect(reinterpret_cast<void*>(page), limit - page, PAGE_READWRITE, &old);
  // A new guard page below, so that Windows keeps growing the stack as usual.
  if (page - kPage >= low &&
      VirtualQuery(reinterpret_cast<void*>(page - kPage), &mbi, sizeof(mbi)) != 0 &&
      mbi.State == MEM_RESERVE) {
    VirtualAlloc(reinterpret_cast<void*>(page - kPage), kPage, MEM_COMMIT,
                 PAGE_READWRITE | PAGE_GUARD);
  }
  tib->StackLimit = reinterpret_cast<void*>(page);
  return true;
}

#if defined(__x86_64__)
void ToUcontext(const CONTEXT* c, const siginfo_t& si, uint64_t err, uint64_t trapno,
                ucontext_t* uc) {
  greg_t* g = uc->uc_mcontext.gregs;
  g[REG_R8] = c->R8;
  g[REG_R9] = c->R9;
  g[REG_R10] = c->R10;
  g[REG_R11] = c->R11;
  g[REG_R12] = c->R12;
  g[REG_R13] = c->R13;
  g[REG_R14] = c->R14;
  g[REG_R15] = c->R15;
  g[REG_RDI] = c->Rdi;
  g[REG_RSI] = c->Rsi;
  g[REG_RBP] = c->Rbp;
  g[REG_RBX] = c->Rbx;
  g[REG_RDX] = c->Rdx;
  g[REG_RAX] = c->Rax;
  g[REG_RCX] = c->Rcx;
  g[REG_RSP] = c->Rsp;
  g[REG_RIP] = c->Rip;
  g[REG_EFL] = c->EFlags;
  g[REG_CSGSFS] = static_cast<greg_t>(c->SegCs) | (static_cast<greg_t>(c->SegGs) << 16) |
                  (static_cast<greg_t>(c->SegFs) << 32);
  // What the kernel's trap frame records: the exception vector and its error
  // code, and for a page fault (SIGSEGV, or SIGBUS from a mapped file) CR2.
  g[REG_ERR] = static_cast<greg_t>(err);
  g[REG_TRAPNO] = static_cast<greg_t>(trapno);
  if (trapno == 14) g[REG_CR2] = reinterpret_cast<greg_t>(si.si_addr);
  // CONTEXT.FltSave is an FXSAVE image, as _libc_fpstate is.
  static_assert(sizeof(uc->__fpregs_mem) == sizeof(c->FltSave), "FXSAVE layout");
  memcpy(&uc->__fpregs_mem, &c->FltSave, sizeof(uc->__fpregs_mem));
  uc->uc_mcontext.fpregs = &uc->__fpregs_mem;
}

void FromUcontext(const ucontext_t* uc, CONTEXT* c) {
  const greg_t* g = uc->uc_mcontext.gregs;
  c->R8 = g[REG_R8];
  c->R9 = g[REG_R9];
  c->R10 = g[REG_R10];
  c->R11 = g[REG_R11];
  c->R12 = g[REG_R12];
  c->R13 = g[REG_R13];
  c->R14 = g[REG_R14];
  c->R15 = g[REG_R15];
  c->Rdi = g[REG_RDI];
  c->Rsi = g[REG_RSI];
  c->Rbp = g[REG_RBP];
  c->Rbx = g[REG_RBX];
  c->Rdx = g[REG_RDX];
  c->Rax = g[REG_RAX];
  c->Rcx = g[REG_RCX];
  c->Rsp = g[REG_RSP];
  c->Rip = g[REG_RIP];
  // Only the flags Linux lets user code change at sigreturn (FIX_EFLAGS: AC,
  // OF, DF, TF, SF, ZF, AF, PF, CF, RF).
  constexpr DWORD kUserFlags = 0x50dd5;
  c->EFlags = (c->EFlags & ~kUserFlags) | (static_cast<DWORD>(g[REG_EFL]) & kUserFlags);
  if (uc->uc_mcontext.fpregs != nullptr) {
    memcpy(&c->FltSave, uc->uc_mcontext.fpregs, sizeof(c->FltSave));
    c->MxCsr = uc->uc_mcontext.fpregs->mxcsr;
  }
}
#elif defined(__aarch64__)
void ToUcontext(const CONTEXT* c, const siginfo_t& si, uint64_t, uint64_t, ucontext_t* uc) {
  for (int i = 0; i < 29; ++i) uc->uc_mcontext.regs[i] = c->X[i];
  uc->uc_mcontext.regs[29] = c->Fp;
  uc->uc_mcontext.regs[30] = c->Lr;
  uc->uc_mcontext.sp = c->Sp;
  uc->uc_mcontext.pc = c->Pc;
  uc->uc_mcontext.pstate = c->Cpsr;
  // ART's ARM64 stack overflow handler compares this address with its probe.
  if (si.si_signo == SIGSEGV || si.si_signo == SIGBUS) {
    uc->uc_mcontext.fault_address = reinterpret_cast<uintptr_t>(si.si_addr);
  }
  uc->uc_mcontext.fpregs = &uc->__fpregs_mem;
  uc->__fpregs_mem.fpcr = c->Fpcr;
  uc->__fpregs_mem.fpsr = c->Fpsr;
  memcpy(uc->__fpregs_mem.vregs, c->V, sizeof(c->V));
}

void FromUcontext(const ucontext_t* uc, CONTEXT* c) {
  for (int i = 0; i < 29; ++i) c->X[i] = uc->uc_mcontext.regs[i];
  c->Fp = uc->uc_mcontext.regs[29];
  c->Lr = uc->uc_mcontext.regs[30];
  c->Sp = uc->uc_mcontext.sp;
  c->Pc = uc->uc_mcontext.pc;
  c->Cpsr = static_cast<DWORD>(uc->uc_mcontext.pstate);
  if (uc->uc_mcontext.fpregs != nullptr) {
    c->Fpcr = uc->uc_mcontext.fpregs->fpcr;
    c->Fpsr = uc->uc_mcontext.fpregs->fpsr;
    memcpy(c->V, uc->uc_mcontext.fpregs->vregs, sizeof(c->V));
  }
}
#endif

uintptr_t InterruptedSp(const CONTEXT* c) {
#if defined(__x86_64__)
  return c->Rsp;
#elif defined(__aarch64__)
  return c->Sp;
#else
  return 0;
#endif
}

// One fault for its handler. Its frame (siginfo, ucontext) is where the
// handler runs: on the alternate stack when the dispatcher switched to it.
struct Delivery {
  EXCEPTION_POINTERS* info;
  struct sigaction act;
  int signo;
  int code;
  void* addr;
  uint64_t err;
  uint64_t trapno;
  LONG result;
};

__attribute__((noinline)) void Deliver(Delivery* d) {
  const EXCEPTION_RECORD* rec = d->info->ExceptionRecord;
  const struct sigaction& act = d->act;
  const int signo = d->signo;
  siginfo_t si;
  memset(&si, 0, sizeof(si));
  si.si_signo = signo;
  si.si_code = d->code;
  si.si_addr = d->addr;
  ucontext_t uc;
  memset(&uc, 0, sizeof(uc));
  ToUcontext(d->info->ContextRecord, si, d->err, d->trapno, &uc);
  gesher::signals::SavedAltStack saved_stack;
  saved_stack.Save(&gesher::signals::ThreadAltStack(), &uc.uc_stack);
  pthread_sigmask(SIG_SETMASK, nullptr, &uc.uc_sigmask);
  sigset_t mask = uc.uc_sigmask | act.sa_mask;
  if ((act.sa_flags & SA_NODEFER) == 0) sigaddset(&mask, signo);
  pthread_sigmask(SIG_SETMASK, &mask, nullptr);
  const bool saved_unhandled = t_unhandled;
  t_unhandled = false;
  // Dispatch dropped the deliveries this fault is not inside (Depth).
  volatile uintptr_t cookie = 0;
  const uintptr_t frame = reinterpret_cast<uintptr_t>(&cookie);
  cookie = frame ^ kFrameCookie;
  const int depth = t_depth;
  t_active[depth] = {frame, StackLow(frame, saved_stack.stack, depth)};
  t_depth = depth + 1;
  // ART's fatal handler can exit without returning to our ordinary trace or
  // Windows' crash reporter. Capture this observed shutdown fault first; it
  // remains env-gated, separately bounded, and does not change disposition.
  if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
      reinterpret_cast<uintptr_t>(d->addr) == ~uintptr_t{0}) {
    Trace(rec, d->info->ContextRecord, "invalid sentinel before signal handler", true);
  }
  if ((act.sa_flags & SA_SIGINFO) != 0) {
    act.sa_sigaction(signo, &si, &uc);
  } else {
    act.sa_handler(signo);
  }
  t_depth = depth;
  cookie = 0;
  const bool unhandled = t_unhandled;
  t_unhandled = saved_unhandled;
  pthread_sigmask(SIG_SETMASK, &uc.uc_sigmask, nullptr);
  // sigreturn: the frame's uc_stack is applied again.
  saved_stack.Restore(&gesher::signals::ThreadAltStack(),
                      gesher::signals::ThreadAltStack().On(reinterpret_cast<uintptr_t>(&si)),
                      &uc.uc_stack, MINSIGSTKSZ);
  if (unhandled) {
    Trace(rec, d->info->ContextRecord, "not taken by the handler");
    d->result = EXCEPTION_CONTINUE_SEARCH;
    return;
  }
  Trace(rec, d->info->ContextRecord, "taken by the handler");
  FromUcontext(&uc, d->info->ContextRecord);
  d->result = EXCEPTION_CONTINUE_EXECUTION;
}

// After EXCEPTION_STACK_OVERFLOW Windows leaves the bottom of the stack
// committed without a guard page, so a second overflow would find no stack
// at all to report on. A guard page goes back in, as _resetstkoflw puts one:
// on the page above the one the faulting code's stack pointer is in, clear of
// the exception dispatch running below it. Returning up through it later is
// ordinary stack growth that moves it down below the stack pointer, so the
// thread's next overflow raises EXCEPTION_STACK_OVERFLOW again. (A handler
// that returns to the faulting code without changing its context overflows
// again, as on Linux.)
void RearmStackGuard(uintptr_t sp) {
  const uintptr_t page = (sp & ~(kPage - 1)) + kPage;
  NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
  if (page + kPage >= reinterpret_cast<uintptr_t>(tib->StackBase)) return;
  DWORD old;
  if (VirtualProtect(reinterpret_cast<void*>(page), kPage, PAGE_READWRITE | PAGE_GUARD, &old)) {
    tib->StackLimit = reinterpret_cast<void*>(page + kPage);
  }
}

// A Windows exception as the Linux signal the same machine event raises, with
// the si_code, si_addr and (x86-64) trap number and error code the kernel
// reports for it (arch/x86/kernel/traps.c, arch/x86/mm/fault.c,
// arch/arm64/kernel/traps.c, arch/arm64/mm/fault.c).
struct Fault {
  int signo = 0;
  int code = 0;
  void* addr = nullptr;
  uint64_t err = 0;
  uint64_t trapno = 0;
  bool native_overflow = false;
  // x86-64 int3: Windows reports the breakpoint's own address as the pc,
  // Linux the instruction after it.
  int pc_advance = 0;
  // An exception Windows code commonly raises and handles itself with SEH
  // (breakpoints, single steps, in-page errors on file views, misalignment,
  // floating-point and privileged-instruction exceptions): raised in a
  // Windows module (InWindowsModule) it is left to Windows altogether. Access
  // violations, illegal instructions, integer division and stack overflow
  // always reach the handlers, as before: ART's (implicit checks, the GC's
  // protected pages) must see them wherever the pc is.
  bool windows_owned = false;
};

uintptr_t Pc(const CONTEXT* c) {
#if defined(__x86_64__)
  return c->Rip;
#elif defined(__aarch64__)
  return c->Pc;
#else
  return 0;
#endif
}

void AdvancePc(CONTEXT* c, int by) {
#if defined(__x86_64__)
  c->Rip += by;
#elif defined(__aarch64__)
  c->Pc += by;
#else
  (void)c;
  (void)by;
#endif
}

bool ReadCode(uintptr_t at, void* out, size_t size) {
  SIZE_T read = 0;
  return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(at), out, size,
                           &read) &&
         read == size;
}

bool Committed(uintptr_t addr) {
  MEMORY_BASIC_INFORMATION mbi;
  return VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) != 0 &&
         mbi.State == MEM_COMMIT;
}

// x86's page-fault error code: protection violation (the page is present),
// write, user mode, instruction fetch. EXCEPTION_RECORD's access is 0 read,
// 1 write, 8 execute.
uint64_t PageFaultError(ULONG_PTR access, bool present) {
  return (present ? 1u : 0u) | (access == 1 ? 2u : 0u) | 4u | (access == 8 ? 16u : 0u);
}

#ifndef TRAP_HWBKPT
#define TRAP_HWBKPT 4
#endif
#ifndef STATUS_FLOAT_MULTIPLE_FAULTS
#define STATUS_FLOAT_MULTIPLE_FAULTS ((DWORD)0xC00002B4L)
#endif
#ifndef STATUS_FLOAT_MULTIPLE_TRAPS
#define STATUS_FLOAT_MULTIPLE_TRAPS ((DWORD)0xC00002B5L)
#endif
#ifndef STATUS_ASSERTION_FAILURE
#define STATUS_ASSERTION_FAILURE ((DWORD)0xC0000420L)
#endif

// Linux's si_code for the unmasked floating-point exceptions `raised` (x87
// status word or MXCSR bits: IE, DE, ZE, OE, UE, PE), invalid operation first
// (fpu__exception_code); 0 for none.
[[maybe_unused]] int RaisedFloatCode(DWORD raised) {
  if ((raised & 0x01) != 0) return FPE_FLTINV;
  if ((raised & 0x04) != 0) return FPE_FLTDIV;
  if ((raised & 0x08) != 0) return FPE_FLTOVF;
  if ((raised & 0x12) != 0) return FPE_FLTUND;
  if ((raised & 0x20) != 0) return FPE_FLTRES;
  return 0;
}

// A floating-point exception's si_code and trap number, as Linux derives
// them: an unmasked SSE exception raised in MXCSR is #XM (19), else an x87
// one in the FPU status word #MF (16). Windows' own exception code names the
// exception when neither register does; with nothing to go on (a "multiple"
// exception with no raised bits), false: no signal.
bool FloatCode(DWORD exception, const CONTEXT* c, int* code, uint64_t* trapno) {
#if defined(__x86_64__)
  const DWORD mxcsr = c->MxCsr;
  if (int sse = RaisedFloatCode(mxcsr & ~(mxcsr >> 7) & 0x3f); sse != 0) {
    *code = sse;
    *trapno = 19;
    return true;
  }
  const DWORD x87 = c->FltSave.StatusWord & ~c->FltSave.ControlWord & 0x3f;
  *trapno = 16;
  if (int fpu = RaisedFloatCode(x87); fpu != 0) {
    *code = fpu;
    return true;
  }
#else
  (void)c;
  *trapno = 0;
#endif
  switch (exception) {
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_STACK_CHECK:
      *code = FPE_FLTINV;
      return true;
    case EXCEPTION_FLT_DIVIDE_BY_ZERO: *code = FPE_FLTDIV; return true;
    case EXCEPTION_FLT_OVERFLOW: *code = FPE_FLTOVF; return true;
    case EXCEPTION_FLT_UNDERFLOW:
    case EXCEPTION_FLT_DENORMAL_OPERAND:
      *code = FPE_FLTUND;
      return true;
    case EXCEPTION_FLT_INEXACT_RESULT: *code = FPE_FLTRES; return true;
    default: return false;
  }
}

// The Windows directory as the kernel names mapped files
// (\Device\HarddiskVolumeN\Windows), from ntdll's own image: taken once
// at startup (gesher_install_fault_signals), so the fault path below needs no
// loader call. Empty if it cannot be read: then no module counts as Windows'.
wchar_t g_windows_device_dir[MAX_PATH];
size_t g_windows_device_dir_length = 0;

void InitWindowsDeviceDir() {
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  wchar_t path[MAX_PATH];
  const DWORD length =
      ntdll != nullptr ? GetMappedFileNameW(GetCurrentProcess(), ntdll, path, MAX_PATH) : 0;
  if (length == 0 || length >= MAX_PATH) return;
  // <dir>\System32\ntdll.dll: drop the last two components.
  wchar_t* cut = wcsrchr(path, L'\\');
  if (cut == nullptr) return;
  *cut = 0;
  cut = wcsrchr(path, L'\\');
  if (cut == nullptr) return;
  *cut = 0;
  wcscpy(g_windows_device_dir, path);
  g_windows_device_dir_length = wcslen(path);
}

// Whether `pc` is in a module of Windows itself (under the Windows
// directory), other than the C runtime. Windows' own code may handle an
// exception it raises with its own SEH (a __try around a probe of a pointer
// or a file view it was handed, a debugger's int3): such a fault stays with
// Windows' handling. The C runtime's string and memory functions, which
// libc calls pass the program's pointers to, have no such handlers: a fault
// in them is the program's own, as one in bionic's would be.
// Only the memory manager is asked (VirtualQuery, GetMappedFileNameW: both
// NtQueryVirtualMemory), never the loader: a fault can be raised while the
// faulting thread holds the loader's locks (inside DllMain, a TLS callback,
// GetModuleHandleEx itself), and a loader call here would then deadlock.
bool InWindowsModule(uintptr_t pc) {
  if (g_windows_device_dir_length == 0) return false;
  MEMORY_BASIC_INFORMATION mbi;
  if (VirtualQuery(reinterpret_cast<void*>(pc), &mbi, sizeof(mbi)) == 0 ||
      mbi.Type != MEM_IMAGE) {
    return false;  // not an image: loaded ELF code, JIT code
  }
  wchar_t path[MAX_PATH];
  const DWORD length =
      GetMappedFileNameW(GetCurrentProcess(), reinterpret_cast<void*>(pc), path, MAX_PATH);
  const size_t dir = g_windows_device_dir_length;
  if (length == 0 || length >= MAX_PATH || length <= dir || path[dir] != L'\\' ||
      CompareStringOrdinal(path, static_cast<int>(dir), g_windows_device_dir,
                           static_cast<int>(dir), TRUE) != CSTR_EQUAL) {
    return false;
  }
  const wchar_t* name = wcsrchr(path, L'\\') + 1;
  for (const wchar_t* crt : {L"ucrtbase.dll", L"msvcrt.dll"}) {
    if (CompareStringOrdinal(name, -1, crt, -1, TRUE) == CSTR_EQUAL) return false;
  }
  return true;
}

#if defined(__aarch64__)
// BRK #imm16 (C6.2.38): what Linux raises SIGTRAP for, whatever Windows makes
// of an immediate it does not reserve.
bool IsBrk(uintptr_t pc) {
  uint32_t insn = 0;
  return ReadCode(pc, &insn, sizeof(insn)) && (insn & 0xffe0001fu) == 0xd4200000u;
}
#endif

// Which signal, if any, an exception is. Stack growth and the madvise race are
// handled before (no signal), so an access violation here is a real fault.
bool Classify(EXCEPTION_POINTERS* info, Fault* f) {
  const EXCEPTION_RECORD* rec = info->ExceptionRecord;
  const CONTEXT* c = info->ContextRecord;
  const uintptr_t pc = Pc(c);
  f->addr = rec->ExceptionAddress;
  switch (rec->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION: {
      if (rec->NumberParameters < 2) return false;
      const uintptr_t at = rec->ExceptionInformation[1];
      const bool present = Committed(at);
      f->signo = SIGSEGV;
      f->addr = reinterpret_cast<void*>(at);
      f->code = present ? SEGV_ACCERR : SEGV_MAPERR;
      f->trapno = 14;
      f->err = PageFaultError(rec->ExceptionInformation[0], present);
      return true;
    }
    case EXCEPTION_STACK_OVERFLOW:
      // The last guard page at the bottom of the stack was touched (3. above):
      // an access violation at that address for ART's handler. For a probe
      // well below the stack pointer, as compiled code and nterp make; native
      // code that overflows (a push, a call) only for an SA_ONSTACK handler
      // with an alternate stack (below), as the few pages left are all the
      // stack there is otherwise: Windows' own handling and the crash report.
      if (rec->NumberParameters < 2) return false;
      f->native_overflow = InterruptedSp(c) < rec->ExceptionInformation[1] ||
                           InterruptedSp(c) - rec->ExceptionInformation[1] <= kPage;
      f->signo = SIGSEGV;
      f->code = SEGV_ACCERR;
      f->addr = reinterpret_cast<void*>(rec->ExceptionInformation[1]);
      f->trapno = 14;
      f->err = PageFaultError(rec->ExceptionInformation[0], true);
      return true;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
#if defined(__aarch64__)
      if (IsBrk(pc)) {
        f->signo = SIGTRAP;
        f->code = TRAP_BRKPT;
        f->addr = reinterpret_cast<void*>(pc);
        return true;
      }
      f->signo = SIGILL;
      f->code = ILL_ILLOPC;  // do_el0_undef
#else
      f->signo = SIGILL;
      f->code = ILL_ILLOPN;  // #UD: exc_invalid_op
      f->trapno = 6;
#endif
      return true;
    case EXCEPTION_PRIV_INSTRUCTION:
      f->windows_owned = true;
#if defined(__x86_64__)
      // A privileged instruction is #GP on x86: SIGSEGV, SI_KERNEL, no address.
      f->signo = SIGSEGV;
      f->code = SI_KERNEL;
      f->addr = nullptr;
      f->trapno = 13;
#else
      f->signo = SIGILL;
      f->code = ILL_ILLOPC;
#endif
      return true;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
      // x86 raises #DE for both a zero divisor and a quotient that does not
      // fit (INT_MIN / -1); Linux reports both as FPE_INTDIV.
      f->signo = SIGFPE;
      f->code = FPE_INTDIV;
      f->trapno = 0;
      return true;
    case EXCEPTION_FLT_DENORMAL_OPERAND:
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    case EXCEPTION_FLT_INEXACT_RESULT:
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_OVERFLOW:
    case EXCEPTION_FLT_STACK_CHECK:
    case EXCEPTION_FLT_UNDERFLOW:
    case STATUS_FLOAT_MULTIPLE_FAULTS:
    case STATUS_FLOAT_MULTIPLE_TRAPS:
      f->windows_owned = true;
      f->signo = SIGFPE;
      return FloatCode(rec->ExceptionCode, c, &f->code, &f->trapno);
    case EXCEPTION_BREAKPOINT:
    case STATUS_ASSERTION_FAILURE:
      f->windows_owned = true;
#if defined(__x86_64__)
      if (rec->ExceptionCode != EXCEPTION_BREAKPOINT) return false;
      // int3 (CC) or int $3 (CD 03): SIGTRAP with SI_KERNEL and no address,
      // the pc after the instruction. Windows backs the pc up by one byte:
      // onto the CC, or onto the 03 of CD 03.
      {
        uint8_t bytes[2] = {0, 0};
        if (ReadCode(pc, &bytes[1], 1)) {
          if (bytes[1] == 0xcc && reinterpret_cast<uintptr_t>(rec->ExceptionAddress) == pc) {
            f->pc_advance = 1;
          } else if (bytes[1] == 0x03 && ReadCode(pc - 1, &bytes[0], 1) && bytes[0] == 0xcd) {
            f->pc_advance = 1;
          } else if (bytes[1] == 0xcd && ReadCode(pc + 1, &bytes[0], 1) && bytes[0] == 0x03) {
            f->pc_advance = 2;
          }
        }
      }
      f->signo = SIGTRAP;
      f->code = SI_KERNEL;
      f->addr = nullptr;
      f->trapno = 3;
#else
      // BRK: SIGTRAP at the instruction, which the pc still points at.
      f->signo = SIGTRAP;
      f->code = TRAP_BRKPT;
      f->addr = reinterpret_cast<void*>(pc);
#endif
      return true;
    case EXCEPTION_SINGLE_STEP:
      f->windows_owned = true;
      f->signo = SIGTRAP;
      f->code = TRAP_TRACE;
      f->addr = reinterpret_cast<void*>(pc);
#if defined(__x86_64__)
      // DR6: a debug-register breakpoint (B0..B3) without single-step (BS).
      if ((c->ContextFlags & CONTEXT_DEBUG_REGISTERS) == CONTEXT_DEBUG_REGISTERS &&
          (c->Dr6 & 0xf) != 0 && (c->Dr6 & 0x4000) == 0) {
        f->code = TRAP_HWBKPT;
      }
      f->trapno = 1;
#endif
      return true;
    case EXCEPTION_DATATYPE_MISALIGNMENT:
      f->windows_owned = true;
      f->signo = SIGBUS;
      f->code = BUS_ADRALN;
      if (rec->NumberParameters >= 2) {
        f->addr = reinterpret_cast<void*>(rec->ExceptionInformation[1]);
      }
      f->trapno = 17;  // #AC
      return true;
    case EXCEPTION_IN_PAGE_ERROR:
      // The page of a mapped file could not be read: SIGBUS, BUS_ADRERR.
      f->windows_owned = true;
      if (rec->NumberParameters < 2) return false;
      f->signo = SIGBUS;
      f->code = BUS_ADRERR;
      f->addr = reinterpret_cast<void*>(rec->ExceptionInformation[1]);
      f->trapno = 14;
      f->err = PageFaultError(rec->ExceptionInformation[0], false);
      return true;
    default:
      return false;
  }
}

enum class Outcome {
  kTaken,     // a handler took it; the context holds where to continue
  kDeclined,  // no handler in gesher-base's table took it
  kRefused,   // not to be delivered at all (a fault in a nested handler)
  kBlocked,   // the thread blocks the signal: the default action
};

// The handler in gesher-base's own sigaction table (libsigchain's, in ART
// processes).
Outcome ToHostHandler(EXCEPTION_POINTERS* info, const Fault& f) {
  const EXCEPTION_RECORD* rec = info->ExceptionRecord;
  Delivery d;
  d.info = info;
  d.signo = f.signo;
  d.code = f.code;
  d.addr = f.addr;
  d.err = f.err;
  d.trapno = f.trapno;
  d.result = EXCEPTION_CONTINUE_SEARCH;
  struct sigaction& act = d.act;
  if (gesher_sigaction_raw(f.signo, nullptr, &act) != 0) return Outcome::kDeclined;
  if ((act.sa_flags & SA_SIGINFO) == 0 &&
      (act.sa_handler == SIG_DFL || act.sa_handler == SIG_IGN)) {
    return Outcome::kDeclined;
  }
  if ((act.sa_flags & SA_SIGINFO) != 0 && act.sa_sigaction == Unhandled) {
    Trace(rec, info->ContextRecord, "no handler");
    return Outcome::kDeclined;
  }
  // A fault in a handler that is handling a fault on this thread: once more
  // (libsigchain passes such a fault to the next handler), then give up.
  // Handlers left by a jump do not count.
  if (Depth(InterruptedSp(info->ContextRecord)) >= kMaxDepth) return Outcome::kRefused;
  // A synchronous fault whose signal the thread blocks is not delivered: the
  // kernel forces the default action (force_sig_fault). (libsigchain runs
  // ART's handlers with the signal unblocked, so a fault inside them is
  // still delivered.)
  {
    sigset_t blocked;
    sigemptyset(&blocked);
    pthread_sigmask(SIG_BLOCK, nullptr, &blocked);
    if (sigismember(&blocked, f.signo) == 1) return Outcome::kBlocked;
  }
  // Where the handler runs (4. above): the alternate stack for SA_ONSTACK,
  // unless the faulting code was already on it.
  gesher::signals::AltStack& alt = gesher::signals::ThreadAltStack();
  const uintptr_t top = alt.DeliveryTop((act.sa_flags & SA_ONSTACK) != 0,
                                        alt.On(InterruptedSp(info->ContextRecord)));
  if (f.native_overflow && top == 0) return Outcome::kDeclined;
  if ((static_cast<unsigned>(act.sa_flags) & SA_RESETHAND) != 0) {
    // Delivered once: the disposition is the default again, as Linux resets
    // it when it sets up the handler's frame.
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    gesher_sigaction_raw(f.signo, &dfl, nullptr);
  }
  if (f.native_overflow) RearmStackGuard(InterruptedSp(info->ContextRecord));
  if (top != 0) {
    gesher_call_on_stack(reinterpret_cast<void*>(alt.sp), reinterpret_cast<void*>(top),
                         [](void* raw) { Deliver(static_cast<Delivery*>(raw)); }, &d);
  } else {
    Deliver(&d);
  }
  return d.result == EXCEPTION_CONTINUE_EXECUTION ? Outcome::kTaken : Outcome::kDeclined;
}

void RearmForHook(const gesher_fault* fault) { RearmStackGuard(fault->sp); }

// The loaded code's own handler (gesher/fault_hook.h), once gesher-base's
// table has none for the fault or libsigchain declined it.
bool ToLoadedCode(EXCEPTION_POINTERS* info, const Fault& f) {
  int (*hook)(gesher_fault*) = gesher_fault_hook;
  if (hook == nullptr) return false;
  gesher_fault fault;
  fault.signo = f.signo;
  fault.code = f.code;
  fault.addr = f.addr;
  fault.context = info->ContextRecord;
  fault.sp = InterruptedSp(info->ContextRecord);
  fault.err = f.err;
  fault.trapno = f.trapno;
  fault.native_overflow = f.native_overflow ? 1 : 0;
  fault.before_handler = f.native_overflow ? RearmForHook : nullptr;
  const bool taken = hook(&fault) != 0;
  Trace(info->ExceptionRecord, info->ContextRecord,
        taken ? "taken by the loaded code's handler" : "no loaded code's handler");
  return taken;
}

std::atomic<void (*)(int, siginfo_t*, void*)> g_reporter{nullptr};

// A fault nobody took, in a process with a crash reporter
// (gesher_set_fault_reporter: ART's unexpected-signal report, which Android
// leaves to debuggerd after the application's handlers): the report, on the
// alternate stack, then the process ends as the signal's default action
// ends it. A fault raised in a Windows module is left to Windows' handling
// instead, which may be an SEH handler of its own (and otherwise reports the
// crash, crash.cc).
void ToReporter(EXCEPTION_POINTERS* info, const Fault& f) {
  void (*reporter)(int, siginfo_t*, void*) = g_reporter.load(std::memory_order_acquire);
  if (reporter == nullptr || InWindowsModule(Pc(info->ContextRecord))) return;
  Delivery d;
  d.info = info;
  d.signo = f.signo;
  d.code = f.code;
  d.addr = f.addr;
  d.err = f.err;
  d.trapno = f.trapno;
  d.result = EXCEPTION_CONTINUE_SEARCH;
  memset(&d.act, 0, sizeof(d.act));
  d.act.sa_sigaction = reporter;
  d.act.sa_flags = SA_SIGINFO | SA_ONSTACK;
  gesher::signals::AltStack& alt = gesher::signals::ThreadAltStack();
  const uintptr_t sp = InterruptedSp(info->ContextRecord);
  const uintptr_t top = alt.DeliveryTop(true, alt.On(sp));
  if (!(f.native_overflow && top == 0)) {
    if (f.native_overflow) RearmStackGuard(sp);
    Trace(info->ExceptionRecord, info->ContextRecord, "reported as fatal");
    if (top != 0) {
      gesher_call_on_stack(reinterpret_cast<void*>(alt.sp), reinterpret_cast<void*>(top),
                           [](void* raw) { Deliver(static_cast<Delivery*>(raw)); }, &d);
    } else {
      Deliver(&d);
    }
  }
  fflush(stdout);
  fflush(stderr);
  const DWORD status = gesher::SignalExitCode(f.signo);
  gesher::RobustListProcessExit(status);
  TerminateProcess(GetCurrentProcess(), status);
}

// Kept small: for a native stack overflow it runs on the few pages Windows
// leaves, before switching to the alternate stack.
LONG CALLBACK Dispatch(EXCEPTION_POINTERS* info) {
  // A handler left the alternate stack by a jump: the thread's own stack
  // limits first, which GrowStack reads.
  gesher_signal_stack_fixup();
  const EXCEPTION_RECORD* rec = info->ExceptionRecord;
  if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2) {
    if (GrowStack(rec->ExceptionInformation[1])) {
      Trace(rec, info->ContextRecord, "stack grown");
      return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (gesher::RetryAfterMadvise(rec->ExceptionInformation[1], rec->ExceptionInformation[0])) {
      Trace(rec, info->ContextRecord, "retried after madvise");
      return EXCEPTION_CONTINUE_EXECUTION;
    }
  }
  // An exception raised to be handled where it cannot continue (RaiseException
  // with EXCEPTION_NONCONTINUABLE) is no machine fault: Windows' handling.
  if ((rec->ExceptionFlags & EXCEPTION_NONCONTINUABLE) != 0) return EXCEPTION_CONTINUE_SEARCH;
  Fault f;
  if (!Classify(info, &f)) return EXCEPTION_CONTINUE_SEARCH;
  if (f.windows_owned && InWindowsModule(Pc(info->ContextRecord))) {
    Trace(rec, info->ContextRecord, "left to Windows (raised in a Windows module)");
    return EXCEPTION_CONTINUE_SEARCH;
  }
  // The handlers see the pc Linux reports; Windows gets its own back if none
  // takes the fault.
  if (f.pc_advance != 0) AdvancePc(info->ContextRecord, f.pc_advance);
  const Outcome outcome = ToHostHandler(info, f);
  if (outcome == Outcome::kTaken ||
      (outcome == Outcome::kDeclined && ToLoadedCode(info, f))) {
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  // Nobody took it: the crash report and the signal's exit status (returns
  // only when there is no reporter or Windows' own code raised it).
  if (outcome != Outcome::kRefused) ToReporter(info, f);
  if (f.pc_advance != 0) AdvancePc(info->ContextRecord, -f.pc_advance);
  return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

namespace gesher {

size_t StackBottomReserve() {
  // The lowest page, then the guarantee: SetThreadStackGuarantee with 0 only
  // reads it. 0 means the default, two pages on x64 (measured: the guard
  // page that raises EXCEPTION_STACK_OVERFLOW is the fourth from the bottom).
  ULONG guarantee = 0;
  if (!SetThreadStackGuarantee(&guarantee)) guarantee = 0;
  uintptr_t reserve = (static_cast<uintptr_t>(guarantee) + kPage - 1) & ~(kPage - 1);
  if (reserve < 2 * kPage) reserve = 2 * kPage;
  return kPage + reserve;
}

}  // namespace gesher

extern "C" int (*gesher_fault_hook)(gesher_fault* fault) = nullptr;

extern "C" int gesher_fault_in_windows_module(const gesher_fault* fault) {
  return InWindowsModule(Pc(static_cast<const CONTEXT*>(fault->context))) ? 1 : 0;
}

extern "C" void gesher_set_fault_reporter(void (*reporter)(int, siginfo_t*, void*)) {
  g_reporter.store(reporter, std::memory_order_release);
}

extern "C" void gesher_install_fault_signals(void) {
  static bool installed = false;
  if (installed) return;
  installed = true;
  InitWindowsDeviceDir();
  struct sigaction act;
  memset(&act, 0, sizeof(act));
  act.sa_sigaction = Unhandled;
  act.sa_flags = SA_SIGINFO;
  for (int signo : {SIGSEGV, SIGBUS, SIGILL, SIGFPE}) {
    struct sigaction old;
    if (gesher_sigaction_raw(signo, nullptr, &old) == 0 && (old.sa_flags & SA_SIGINFO) == 0 &&
        old.sa_handler == SIG_DFL) {
      gesher_sigaction_raw(signo, &act, nullptr);
    }
  }
  AddVectoredExceptionHandler(1, Dispatch);
}
