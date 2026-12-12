// SPDX-License-Identifier: Apache-2.0
// Faults and machine context (roadmap #56 N19): one public-API contract for
// Linux, the actual Windows POSIX layer (Windows exceptions through
// fault_signals.cc) and NDK ELF programs (the bionic shim's handlers, reached
// through gesher/fault_hook.h). Each case raises a real fault in a small
// assembly function and checks what the handler gets - the signal, si_code,
// si_addr, the faulting pc and an argument register in the ucontext (and on
// x86-64 the trap number and page-fault error code) - and that what the
// handler writes into the ucontext (pc, a result register, the stack, the
// SSE control register) is where and how the faulting code continues.
//
// Cases: maperr, accerr, null, ill, fpe, trap, fpregs, resethand, longjmp,
// bus, nodefer, sigmask, winmodule, nested. `fpe`, `fpregs` and `bus` are
// x86-64 only (ARM64 division and floating point do not trap): elsewhere
// they report "not applicable" and pass, as `winmodule` (Windows only) does.
// `bus` runs on Linux only: with EFLAGS.AC set, Windows' own exception
// dispatch does not return (measured: the process hangs before any vectored
// handler runs), so no SIGBUS can be delivered for #AC there.
// `nested` faults inside a handler that blocks the signal: the process must
// end as killed by SIGSEGV (Linux and gesher-exec: status 139; a native
// Windows program: STATUS_ACCESS_VIOLATION), so it never prints a summary.
#define _GNU_SOURCE 1
#undef _FORTIFY_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

#if !defined(__x86_64__) && !defined(__aarch64__)
#error "x86-64 and arm64 only"
#endif

#ifndef SI_KERNEL
#define SI_KERNEL 0x80
#endif

static int failures;
static void check(int okay, const char* label) {
  printf("%s %s\n", okay ? "PASS" : "FAIL", label);
  if (!okay) failures++;
}

// Leaving a handler by a jump, as siglongjmp does (altstack_contract.c): on
// Windows the CRT's longjmp with no SEH frame recorded, plus the saved mask.
#if defined(_WIN32)
typedef struct { jmp_buf env; sigset_t mask; } Jump;
#define JUMP_SAVE(j) ((void)pthread_sigmask(SIG_BLOCK, NULL, &(j)->mask))
#define JUMP_SET(j) _setjmp((j)->env, NULL)
#define JUMP_TO(j) (pthread_sigmask(SIG_SETMASK, &(j)->mask, NULL), longjmp((j)->env, 1))
#else
typedef struct { sigjmp_buf env; } Jump;
#define JUMP_SAVE(j) ((void)0)
#define JUMP_SET(j) sigsetjmp((j)->env, 1)
#define JUMP_TO(j) siglongjmp((j)->env, 1)
#endif

// --- the faulting code ------------------------------------------------------
// fc_X_insn is the faulting instruction, fc_X_resume the one after it. On
// x86-64 the functions take System V arguments everywhere (Windows too).
#if defined(__x86_64__)
#define FC_ABI __attribute__((sysv_abi))
__asm__(
    ".text\n"
    ".globl fc_load\n.globl fc_load_insn\n.globl fc_load_resume\n"
    ".p2align 4\n"
    "fc_load:\n"
    "fc_load_insn:\n  movq (%rdi), %rax\n"
    "fc_load_resume:\n  ret\n"
    ".globl fc_store\n.globl fc_store_insn\n.globl fc_store_resume\n"
    ".p2align 4\n"
    "fc_store:\n"
    "fc_store_insn:\n  movq %rsi, (%rdi)\n"
    "fc_store_resume:\n  ret\n"
    ".globl fc_ill\n.globl fc_ill_insn\n.globl fc_ill_resume\n"
    ".p2align 4\n"
    "fc_ill:\n  xorl %eax, %eax\n"
    "fc_ill_insn:\n  ud2\n"
    "fc_ill_resume:\n  ret\n"
    ".globl fc_div\n.globl fc_div_insn\n.globl fc_div_resume\n"
    ".p2align 4\n"
    "fc_div:\n  movq %rdi, %rax\n  cqto\n"
    "fc_div_insn:\n  idivq %rsi\n"
    "fc_div_resume:\n  ret\n"
    ".globl fc_trap\n.globl fc_trap_insn\n.globl fc_trap_resume\n"
    ".p2align 4\n"
    "fc_trap:\n  xorl %eax, %eax\n"
    "fc_trap_insn:\n  int3\n"
    "fc_trap_resume:\n  ret\n"
    ".globl fc_trap2\n.globl fc_trap2_insn\n.globl fc_trap2_resume\n"
    ".p2align 4\n"
    "fc_trap2:\n  xorl %eax, %eax\n"
    "fc_trap2_insn:\n  .byte 0xcd, 0x03\n"  // int $3
    "fc_trap2_resume:\n  ret\n"
    // A misaligned load with EFLAGS.AC set (#AC where the OS enables it).
    ".globl fc_align\n.globl fc_align_insn\n.globl fc_align_resume\n"
    ".p2align 4\n"
    "fc_align:\n  pushfq\n  orq $0x40000, (%rsp)\n  popfq\n"
    "fc_align_insn:\n  movq (%rdi), %rax\n"
    "fc_align_resume:\n  pushfq\n  andq $~0x40000, (%rsp)\n  popfq\n  ret\n"
    ".globl fc_fdiv\n.globl fc_fdiv_insn\n"
    ".p2align 4\n"
    "fc_fdiv:\n"
    "fc_fdiv_insn:\n  divsd %xmm1, %xmm0\n"
    "  ret\n"
    ".globl fc_npe_stub\n"
    ".p2align 4\n"
    "fc_npe_stub:\n  movl $0x77, %eax\n  ret\n");
FC_ABI int64_t fc_div(int64_t a, int64_t b);
FC_ABI int64_t fc_trap2(void);
FC_ABI int64_t fc_align(const volatile void* p);
extern char fc_trap2_insn[], fc_trap2_resume[], fc_align_insn[], fc_align_resume[];
FC_ABI double fc_fdiv(double a, double b);
extern char fc_div_insn[], fc_div_resume[], fc_fdiv_insn[];
#else
#define FC_ABI
__asm__(
    ".text\n"
    ".globl fc_load\n.globl fc_load_insn\n.globl fc_load_resume\n"
    ".p2align 2\n"
    "fc_load:\n"
    "fc_load_insn:\n  ldr x0, [x0]\n"
    "fc_load_resume:\n  ret\n"
    ".globl fc_store\n.globl fc_store_insn\n.globl fc_store_resume\n"
    ".p2align 2\n"
    "fc_store:\n"
    "fc_store_insn:\n  str x1, [x0]\n"
    "fc_store_resume:\n  ret\n"
    ".globl fc_ill\n.globl fc_ill_insn\n.globl fc_ill_resume\n"
    ".p2align 2\n"
    "fc_ill:\n  mov x0, #0\n"
    "fc_ill_insn:\n  .inst 0x00000000\n"  // UDF #0
    "fc_ill_resume:\n  ret\n"
    ".globl fc_trap\n.globl fc_trap_insn\n.globl fc_trap_resume\n"
    ".p2align 2\n"
    "fc_trap:\n  mov x0, #0\n"
    "fc_trap_insn:\n  brk #0\n"
    "fc_trap_resume:\n  ret\n"
    ".globl fc_npe_stub\n"
    ".p2align 2\n"
    "fc_npe_stub:\n  mov x0, #0x77\n  ret\n");
#endif
FC_ABI int64_t fc_load(const volatile int64_t* p);
FC_ABI void fc_store(volatile int64_t* p, int64_t v);
FC_ABI int64_t fc_ill(void);
FC_ABI int64_t fc_trap(void);
extern char fc_load_insn[], fc_load_resume[], fc_store_insn[], fc_store_resume[];
extern char fc_ill_insn[], fc_ill_resume[], fc_trap_insn[], fc_trap_resume[], fc_npe_stub[];

// --- the ucontext -------------------------------------------------------------
static uintptr_t get_pc(void* ctx) {
  ucontext_t* uc = (ucontext_t*)ctx;
#if defined(__x86_64__)
  return (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#else
  return (uintptr_t)uc->uc_mcontext.pc;
#endif
}
static void set_pc(void* ctx, uintptr_t pc) {
  ucontext_t* uc = (ucontext_t*)ctx;
#if defined(__x86_64__)
  uc->uc_mcontext.gregs[REG_RIP] = (greg_t)pc;
#else
  uc->uc_mcontext.pc = pc;
#endif
}
// The first argument register (rdi, x0).
static uintptr_t get_arg0(void* ctx) {
  ucontext_t* uc = (ucontext_t*)ctx;
#if defined(__x86_64__)
  return (uintptr_t)uc->uc_mcontext.gregs[REG_RDI];
#else
  return (uintptr_t)uc->uc_mcontext.regs[0];
#endif
}
// The result register (rax, x0).
static void set_result(void* ctx, int64_t value) {
  ucontext_t* uc = (ucontext_t*)ctx;
#if defined(__x86_64__)
  uc->uc_mcontext.gregs[REG_RAX] = (greg_t)value;
#else
  uc->uc_mcontext.regs[0] = (uint64_t)value;
#endif
}

// What the last handler saw.
typedef struct {
  int calls;
  int signo, code;
  uintptr_t addr, pc, arg0, fault_address;
  long long err, trapno;
  int blocked_self, blocked_extra;
} Seen;
static Seen seen;
static uintptr_t resume_at;  // where the handler continues, 0: leave the pc
static int64_t result_value;
static int npe_style;        // the null case: a call into fc_npe_stub

static void record(int sig, siginfo_t* info, void* ctx) {
  seen.calls++;
  seen.signo = sig;
  seen.code = info->si_code;
  seen.addr = (uintptr_t)info->si_addr;
  seen.pc = get_pc(ctx);
  seen.arg0 = get_arg0(ctx);
#if defined(__x86_64__)
  seen.err = ((ucontext_t*)ctx)->uc_mcontext.gregs[REG_ERR];
  seen.trapno = ((ucontext_t*)ctx)->uc_mcontext.gregs[REG_TRAPNO];
#else
  seen.fault_address = ((ucontext_t*)ctx)->uc_mcontext.fault_address;
#endif
  sigset_t now;
  sigemptyset(&now);
  pthread_sigmask(SIG_BLOCK, NULL, &now);
  seen.blocked_self = sigismember(&now, sig) == 1;
  seen.blocked_extra = sigismember(&now, SIGUSR1) == 1;
}

static void handler(int sig, siginfo_t* info, void* ctx) {
  record(sig, info, ctx);
  if (npe_style) {
    // As ART's implicit null check: a call of the throwing stub, returning to
    // the instruction after the faulting one.
    ucontext_t* uc = (ucontext_t*)ctx;
#if defined(__x86_64__)
    uc->uc_mcontext.gregs[REG_RSP] -= 8;
    *(uintptr_t*)uc->uc_mcontext.gregs[REG_RSP] = (uintptr_t)fc_load_resume;
#else
    uc->uc_mcontext.regs[30] = (uint64_t)(uintptr_t)fc_load_resume;
#endif
    set_pc(ctx, (uintptr_t)fc_npe_stub);
    return;
  }
  set_result(ctx, result_value);
  if (resume_at != 0) set_pc(ctx, resume_at);
}

static void install(int sig, int flags) {
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = handler;
  action.sa_flags = SA_SIGINFO | flags;
  sigemptyset(&action.sa_mask);
  sigaddset(&action.sa_mask, SIGUSR1);
  check(sigaction(sig, &action, NULL) == 0, "install the handler");
}

static void reset(uintptr_t resume, int64_t value) {
  memset(&seen, 0, sizeof(seen));
  resume_at = resume;
  result_value = value;
  npe_style = 0;
}

static void mask_restored(void) {
  sigset_t now;
  sigemptyset(&now);
  pthread_sigmask(SIG_BLOCK, NULL, &now);
  check(sigismember(&now, SIGSEGV) == 0 && sigismember(&now, SIGUSR1) == 0 &&
            sigismember(&now, SIGILL) == 0 && sigismember(&now, SIGTRAP) == 0,
        "the mask after the handler returned is the one before the fault");
}

static void common(int sig, const char* what) {
  char label[160];
  snprintf(label, sizeof(label), "%s: the handler ran once, for signal %d", what, sig);
  check(seen.calls == 1 && seen.signo == sig, label);
  snprintf(label, sizeof(label), "%s: the signal and sa_mask were blocked in the handler", what);
  check(seen.blocked_self && seen.blocked_extra, label);
}

static long page_size(void) { return sysconf(_SC_PAGESIZE); }

// --- maperr: a read of an unmapped page ---------------------------------------
static void maperr_case(void) {
  install(SIGSEGV, 0);
  int64_t* p = (int64_t*)mmap(NULL, (size_t)page_size(), PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check(p != MAP_FAILED, "map a page");
  check(munmap(p, (size_t)page_size()) == 0, "unmap it again");
  reset((uintptr_t)fc_load_resume, 0x5eed);
  int64_t value = fc_load(p);
  common(SIGSEGV, "maperr");
  printf("  si_code %d si_addr %p pc %p (insn %p) arg0 %p\n", seen.code, (void*)seen.addr,
         (void*)seen.pc, (void*)fc_load_insn, (void*)seen.arg0);
  check(seen.code == SEGV_MAPERR, "maperr: si_code is SEGV_MAPERR");
  check(seen.addr == (uintptr_t)p, "maperr: si_addr is the address read");
  check(seen.pc == (uintptr_t)fc_load_insn, "maperr: the ucontext's pc is the faulting load");
  check(seen.arg0 == (uintptr_t)p, "maperr: the ucontext holds the faulting code's registers");
#if defined(__x86_64__)
  printf("  err %lld trapno %lld\n", seen.err, seen.trapno);
  check(seen.trapno == 14 && (seen.err & 7) == 4,
        "maperr: REG_TRAPNO is a page fault, REG_ERR a user read of a page not present");
#else
  check(seen.fault_address == (uintptr_t)p, "maperr: mcontext fault_address is the address read");
#endif
  check(value == 0x5eed, "maperr: execution continued at the handler's pc with its result register");
  mask_restored();
}

// --- accerr: a write to a read-only page -------------------------------------
static void accerr_case(void) {
  install(SIGSEGV, 0);
  volatile int64_t* p = (volatile int64_t*)mmap(NULL, (size_t)page_size(), PROT_READ | PROT_WRITE,
                                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check(p != MAP_FAILED, "map a page");
  *p = 5;
  check(mprotect((void*)p, (size_t)page_size(), PROT_READ) == 0, "make it read-only");
  reset((uintptr_t)fc_store_resume, 0);
  fc_store(p, 42);
  common(SIGSEGV, "accerr");
  printf("  si_code %d si_addr %p pc %p (insn %p)\n", seen.code, (void*)seen.addr,
         (void*)seen.pc, (void*)fc_store_insn);
  check(seen.code == SEGV_ACCERR, "accerr: si_code is SEGV_ACCERR");
  check(seen.addr == (uintptr_t)p, "accerr: si_addr is the address written");
  check(seen.pc == (uintptr_t)fc_store_insn, "accerr: the ucontext's pc is the faulting store");
#if defined(__x86_64__)
  printf("  err %lld trapno %lld\n", seen.err, seen.trapno);
  check(seen.trapno == 14 && (seen.err & 7) == 7,
        "accerr: REG_ERR is a user write to a present page (protection)");
#endif
  check(*p == 5, "accerr: the store was skipped, the page keeps its value");
  check(mprotect((void*)p, (size_t)page_size(), PROT_READ | PROT_WRITE) == 0, "make it writable");
  fc_store(p, 42);
  check(*p == 42 && seen.calls == 1, "accerr: the store succeeds once the page is writable");
  munmap((void*)p, (size_t)page_size());
  mask_restored();
}

// --- null: ART's implicit null check -----------------------------------------
// A field load through a null reference faults at a small address; the
// handler makes the faulting code call a stub (ART's throw entry point), as if
// the load had been that call.
static void null_case(void) {
  install(SIGSEGV, 0);
  reset(0, 0);
  npe_style = 1;
  int64_t value = fc_load((const volatile int64_t*)16);
  common(SIGSEGV, "null");
  check(seen.code == SEGV_MAPERR && seen.addr == 16,
        "null: SEGV_MAPERR at the field's offset from null");
  check(seen.pc == (uintptr_t)fc_load_insn, "null: the ucontext's pc is the faulting load");
  check(value == 0x77,
        "null: the handler's pc, stack and return address made the code call the stub and return");
  mask_restored();
}

// --- ill: an undefined instruction -------------------------------------------
static void ill_case(void) {
  install(SIGILL, 0);
  reset((uintptr_t)fc_ill_resume, 0x1111);
  int64_t value = fc_ill();
  common(SIGILL, "ill");
  printf("  si_code %d si_addr %p pc %p (insn %p)\n", seen.code, (void*)seen.addr,
         (void*)seen.pc, (void*)fc_ill_insn);
#if defined(__x86_64__)
  check(seen.code == ILL_ILLOPN, "ill: si_code is ILL_ILLOPN (#UD)");
  check(seen.trapno == 6, "ill: REG_TRAPNO is #UD");
#else
  check(seen.code == ILL_ILLOPC, "ill: si_code is ILL_ILLOPC");
#endif
  check(seen.addr == (uintptr_t)fc_ill_insn, "ill: si_addr is the instruction");
  check(seen.pc == (uintptr_t)fc_ill_insn, "ill: the ucontext's pc is the instruction");
  check(value == 0x1111, "ill: execution continued after it with the handler's result");
  mask_restored();
}

// --- fpe: integer division by zero and overflow ------------------------------
static void fpe_case(void) {
#if defined(__x86_64__)
  install(SIGFPE, 0);
  reset((uintptr_t)fc_div_resume, -7);
  int64_t value = fc_div(7, 0);
  common(SIGFPE, "fpe");
  printf("  si_code %d si_addr %p pc %p (insn %p)\n", seen.code, (void*)seen.addr,
         (void*)seen.pc, (void*)fc_div_insn);
  check(seen.code == FPE_INTDIV, "fpe: division by zero is FPE_INTDIV");
  check(seen.addr == (uintptr_t)fc_div_insn && seen.pc == (uintptr_t)fc_div_insn,
        "fpe: si_addr and the pc are the division");
  check(seen.trapno == 0, "fpe: REG_TRAPNO is #DE");
  check(value == -7, "fpe: execution continued after it with the handler's result");
  reset((uintptr_t)fc_div_resume, -8);
  value = fc_div(INT64_MIN, -1);
  check(seen.calls == 1 && seen.code == FPE_INTDIV && value == -8,
        "fpe: a quotient that does not fit (INT64_MIN / -1) is FPE_INTDIV too");
  mask_restored();
#else
  check(1, "fpe: not applicable (ARM64 integer division does not trap)");
#endif
}

// --- trap: a breakpoint instruction ------------------------------------------
static void trap_case(void) {
  install(SIGTRAP, 0);
#if defined(__x86_64__)
  // Linux: SI_KERNEL, no address, the pc after the int3.
  reset(0, 0x33);
#else
  // Linux: TRAP_BRKPT at the BRK, which the pc still points at.
  reset((uintptr_t)fc_trap_resume, 0x33);
#endif
  int64_t value = fc_trap();
  common(SIGTRAP, "trap");
  printf("  si_code %d si_addr %p pc %p (insn %p)\n", seen.code, (void*)seen.addr,
         (void*)seen.pc, (void*)fc_trap_insn);
#if defined(__x86_64__)
  check(seen.code == SI_KERNEL, "trap: int3 is SIGTRAP with SI_KERNEL");
  check(seen.pc == (uintptr_t)fc_trap_resume, "trap: the ucontext's pc is after the int3");
  check(seen.trapno == 3, "trap: REG_TRAPNO is #BP");
#else
  check(seen.code == TRAP_BRKPT, "trap: BRK is SIGTRAP with TRAP_BRKPT");
  check(seen.addr == (uintptr_t)fc_trap_insn && seen.pc == (uintptr_t)fc_trap_insn,
        "trap: si_addr and the pc are the BRK");
#endif
  check(value == 0x33, "trap: execution continued after it with the handler's result");
#if defined(__x86_64__)
  // int $3 (CD 03): the same trap, the pc after both bytes.
  reset(0, 0x34);
  value = fc_trap2();
  printf("  int $3: si_code %d pc %p (insn %p)\n", seen.code, (void*)seen.pc,
         (void*)fc_trap2_insn);
  check(seen.calls == 1 && seen.code == SI_KERNEL && seen.pc == (uintptr_t)fc_trap2_resume,
        "trap: int $3 is SIGTRAP with SI_KERNEL, the pc after its two bytes");
  check(value == 0x34, "trap: execution continued after int $3");
#endif
  mask_restored();
}

// --- bus: a misaligned access with alignment checking (x86-64 EFLAGS.AC) ---
// Linux enables alignment checks for user code (CR0.AM), so a misaligned load
// with AC set raises #AC: SIGBUS, BUS_ADRALN. Where the system does not check
// alignment the load just completes; that is reported, not failed.
static void bus_case(void) {
#if defined(__x86_64__)
  install(SIGBUS, 0);
  static int64_t words[2] = {0x1122334455667788, 0x0102030405060708};
  const char* odd = (const char*)words + 1;
  reset((uintptr_t)fc_align_resume, 0x77);
  int64_t value = fc_align(odd);
  if (seen.calls == 0) {
    printf("bus: no #AC here (alignment checking is off); value %llx\n",
           (unsigned long long)value);
    check(1, "bus: not applicable (the system does not check alignment)");
    return;
  }
  common(SIGBUS, "bus");
  printf("  si_code %d si_addr %p pc %p (insn %p)\n", seen.code, (void*)seen.addr,
         (void*)seen.pc, (void*)fc_align_insn);
  check(seen.code == BUS_ADRALN, "bus: si_code is BUS_ADRALN");
  check(seen.pc == (uintptr_t)fc_align_insn, "bus: the ucontext's pc is the misaligned load");
  check(seen.trapno == 17, "bus: REG_TRAPNO is #AC");
  check(value == 0x77, "bus: execution continued after it with the handler's result");
  mask_restored();
#else
  check(1, "bus: not applicable here");
#endif
}

// --- nodefer: SA_NODEFER, a second fault inside the handler ----------------
static int nodefer_depth, nodefer_max, nodefer_blocked;
static void nodefer_handler(int sig, siginfo_t* info, void* ctx) {
  (void)info;
  nodefer_depth++;
  if (nodefer_depth > nodefer_max) nodefer_max = nodefer_depth;
  sigset_t now;
  sigemptyset(&now);
  pthread_sigmask(SIG_BLOCK, NULL, &now);
  if (sigismember(&now, sig) == 1) nodefer_blocked++;
  if (nodefer_depth == 1) {
    // Faults again; its own handler skips that load.
    if (fc_load((const volatile int64_t*)40) != 0x41) nodefer_blocked += 100;
  }
  set_result(ctx, nodefer_depth == 1 ? 0x40 : 0x41);
  set_pc(ctx, (uintptr_t)fc_load_resume);
  nodefer_depth--;
}

static void nodefer_case(void) {
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = nodefer_handler;
  action.sa_flags = SA_SIGINFO | SA_NODEFER;
  check(sigaction(SIGSEGV, &action, NULL) == 0, "install the handler");
  int64_t value = fc_load((const volatile int64_t*)40);
  check(nodefer_max == 2, "nodefer: the fault inside the handler reached the handler again");
  check(nodefer_blocked == 0, "nodefer: SIGSEGV was not blocked in either handler");
  check(value == 0x40, "nodefer: both handlers' pc and result were applied");
  mask_restored();
}

// --- sigmask: the handler's uc_sigmask is the mask the code returns to ------
static void sigmask_handler(int sig, siginfo_t* info, void* ctx) {
  (void)sig;
  (void)info;
  ucontext_t* uc = (ucontext_t*)ctx;
  sigaddset(&uc->uc_sigmask, SIGUSR2);
  set_pc(ctx, (uintptr_t)fc_load_resume);
  set_result(ctx, 0x50);
}

static void sigmask_case(void) {
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = sigmask_handler;
  action.sa_flags = SA_SIGINFO;
  check(sigaction(SIGSEGV, &action, NULL) == 0, "install the handler");
  int64_t value = fc_load((const volatile int64_t*)48);
  sigset_t now;
  sigemptyset(&now);
  pthread_sigmask(SIG_BLOCK, NULL, &now);
  check(value == 0x50, "sigmask: the handler's pc and result were applied");
  check(sigismember(&now, SIGUSR2) == 1 && sigismember(&now, SIGSEGV) == 0,
        "sigmask: the mask after return is the handler's uc_sigmask");
  sigset_t clear;
  sigemptyset(&clear);
  sigaddset(&clear, SIGUSR2);
  pthread_sigmask(SIG_UNBLOCK, &clear, NULL);
}

// --- nested: a fault inside a handler that blocks it ends the process -------
// As force_sig_fault: a blocked synchronous signal is not delivered, the
// default action ends the process (Linux: killed by SIGSEGV, status 139).
static void nested_handler(int sig, siginfo_t* info, void* ctx) {
  (void)sig;
  (void)info;
  (void)ctx;
  printf("nested: in the handler, faulting again with SIGSEGV blocked\n");
  fc_load((const volatile int64_t*)56);
  printf("nested: FAIL the blocked fault was delivered or ignored\n");
}

static void nested_case(void) {
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = nested_handler;
  action.sa_flags = SA_SIGINFO;
  check(sigaction(SIGSEGV, &action, NULL) == 0, "install the handler");
  fc_load((const volatile int64_t*)56);
  printf("nested: FAIL the process survived\n");
  failures++;
}

// --- winmodule: an exception Windows code raises in a Windows module --------
// DebugBreak's int3 is in kernelbase.dll: a debugger's breakpoint, which
// Windows' own handling (here a vectored handler registered last, after
// gesher-base's) takes; the program's SIGTRAP handler must not run.
#if defined(_WIN32)
#include <windows.h>
static int winmodule_seen;
static LONG CALLBACK winmodule_last(EXCEPTION_POINTERS* info) {
  if (info->ExceptionRecord->ExceptionCode != EXCEPTION_BREAKPOINT) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  winmodule_seen++;
#if defined(__x86_64__)
  info->ContextRecord->Rip += 1;
#else
  info->ContextRecord->Pc += 4;
#endif
  return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

static void winmodule_case(void) {
#if defined(_WIN32)
  install(SIGTRAP, 0);
  reset(0, 0);
  void* last = AddVectoredExceptionHandler(0, winmodule_last);
  DebugBreak();
  RemoveVectoredExceptionHandler(last);
  check(winmodule_seen == 1, "winmodule: Windows' handling took the breakpoint in kernelbase");
  check(seen.calls == 0, "winmodule: the program's SIGTRAP handler did not run for it");
#if defined(__x86_64__)
  // The program's own int3 still reaches it.
  reset(0, 0x33);
  check(fc_trap() == 0x33 && seen.calls == 1, "winmodule: the program's own int3 still does");
#endif
#else
  check(1, "winmodule: not applicable (Windows only)");
#endif
}

// --- fpregs: an unmasked SSE exception, masked by the handler -----------------
#if defined(__x86_64__)
static unsigned get_mxcsr(void) {
  unsigned value;
  __asm__ volatile("stmxcsr %0" : "=m"(value));
  return value;
}
static void set_mxcsr(unsigned value) { __asm__ volatile("ldmxcsr %0" : : "m"(value)); }

static int fp_calls, fp_code;
static uintptr_t fp_addr, fp_pc;
static long long fp_trapno;
static void fp_handler(int sig, siginfo_t* info, void* ctx) {
  ucontext_t* uc = (ucontext_t*)ctx;
  fp_calls += sig == SIGFPE;
  fp_code = info->si_code;
  fp_addr = (uintptr_t)info->si_addr;
  fp_pc = get_pc(ctx);
  fp_trapno = uc->uc_mcontext.gregs[REG_TRAPNO];
  // Mask division by zero (ZM) for the interrupted code; it retries the
  // division, which now gives infinity.
  if (uc->uc_mcontext.fpregs != NULL) uc->uc_mcontext.fpregs->mxcsr |= 1u << 9;
}
#endif

static void fpregs_case(void) {
#if defined(__x86_64__)
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = fp_handler;
  action.sa_flags = SA_SIGINFO;
  check(sigaction(SIGFPE, &action, NULL) == 0, "install the handler");
  const unsigned before = get_mxcsr();
  set_mxcsr((before & ~(1u << 9)) & ~0x3fu);  // unmask ZM, clear the flags
  double result = fc_fdiv(1.0, 0.0);
  const unsigned after = get_mxcsr();
  set_mxcsr(before);
  printf("  calls %d si_code %d si_addr %p pc %p (insn %p) mxcsr %#x\n", fp_calls, fp_code,
         (void*)fp_addr, (void*)fp_pc, (void*)fc_fdiv_insn, after);
  check(fp_calls == 1 && fp_code == FPE_FLTDIV, "fpregs: an SSE division by zero is FPE_FLTDIV");
  check(fp_addr == (uintptr_t)fc_fdiv_insn && fp_pc == (uintptr_t)fc_fdiv_insn,
        "fpregs: si_addr and the pc are the division");
  check(fp_trapno == 19, "fpregs: REG_TRAPNO is #XM");
  check((after & (1u << 9)) != 0, "fpregs: the handler's MXCSR is the interrupted code's");
  check(result > 1e308, "fpregs: the retried division gave infinity");
#else
  check(1, "fpregs: not applicable (ARM64 floating point does not trap)");
#endif
}

// --- resethand: SA_RESETHAND -------------------------------------------------
static void resethand_case(void) {
  install(SIGILL, SA_RESETHAND);
  reset((uintptr_t)fc_ill_resume, 0x2222);
  int64_t value = fc_ill();
  check(seen.calls == 1 && value == 0x2222, "resethand: the handler ran and the code continued");
  struct sigaction now;
  check(sigaction(SIGILL, NULL, &now) == 0 && now.sa_handler == SIG_DFL,
        "resethand: the disposition is SIG_DFL again");
}

// --- longjmp: faults recovered by siglongjmp, again and again -----------------
static Jump jump;
static int jumped;
static void jump_handler(int sig, siginfo_t* info, void* ctx) {
  (void)ctx;
  if (sig == SIGSEGV && (uintptr_t)info->si_addr == 32) jumped++;
  JUMP_TO(&jump);
}

static void longjmp_case(void) {
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = jump_handler;
  action.sa_flags = SA_SIGINFO;
  check(sigaction(SIGSEGV, &action, NULL) == 0, "install the handler");
  enum { kRounds = 8 };
  for (int i = 0; i < kRounds; ++i) {
    JUMP_SAVE(&jump);
    if (JUMP_SET(&jump) == 0) fc_load((const volatile int64_t*)32);
  }
  check(jumped == kRounds, "longjmp: every fault reached the handler, which left by a jump");
  mask_restored();
  install(SIGSEGV, 0);
  reset((uintptr_t)fc_load_resume, 9);
  check(fc_load((const volatile int64_t*)32) == 9 && seen.calls == 1,
        "longjmp: a handler that returns still gets the next fault");
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  const char* which = argc > 1 ? argv[1] : "";
  printf("fault contract: %s\n", which);
  if (strcmp(which, "maperr") == 0) {
    maperr_case();
  } else if (strcmp(which, "accerr") == 0) {
    accerr_case();
  } else if (strcmp(which, "null") == 0) {
    null_case();
  } else if (strcmp(which, "ill") == 0) {
    ill_case();
  } else if (strcmp(which, "fpe") == 0) {
    fpe_case();
  } else if (strcmp(which, "trap") == 0) {
    trap_case();
  } else if (strcmp(which, "fpregs") == 0) {
    fpregs_case();
  } else if (strcmp(which, "resethand") == 0) {
    resethand_case();
  } else if (strcmp(which, "longjmp") == 0) {
    longjmp_case();
  } else if (strcmp(which, "bus") == 0) {
    bus_case();
  } else if (strcmp(which, "nodefer") == 0) {
    nodefer_case();
  } else if (strcmp(which, "sigmask") == 0) {
    sigmask_case();
  } else if (strcmp(which, "winmodule") == 0) {
    winmodule_case();
  } else if (strcmp(which, "nested") == 0) {
    nested_case();  // does not return when the contract holds
  } else {
    printf("usage: %s maperr|accerr|null|ill|fpe|trap|fpregs|resethand|longjmp|bus|nodefer|"
           "sigmask|winmodule|nested\n", argv[0]);
    return 2;
  }
  printf("fault contract: %d failures\n", failures);
  return failures == 0 ? 0 : 1;
}
