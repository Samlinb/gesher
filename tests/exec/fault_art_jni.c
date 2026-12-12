// SPDX-License-Identifier: Apache-2.0
// An app's native library with its own SIGSEGV handler, in an ART process
// (gesher.FaultArtTest, roadmap #56 N19). On Android, libsigchain runs ART's
// fault handlers first (implicit null and stack overflow checks) and passes a
// fault ART does not claim to the handler the app installed; a fault nobody
// takes ends with debuggerd's report and the process killed by the signal.
#include <jni.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/ucontext.h>

#if defined(__x86_64__)
__asm__(
    ".text\n"
    ".globl fa_load\n.globl fa_load_insn\n.globl fa_load_resume\n"
    ".p2align 4\n"
    "fa_load:\n"
    "fa_load_insn:\n  movq (%rdi), %rax\n"
    "fa_load_resume:\n  ret\n");
#elif defined(__aarch64__)
__asm__(
    ".text\n"
    ".globl fa_load\n.globl fa_load_insn\n.globl fa_load_resume\n"
    ".p2align 2\n"
    "fa_load:\n"
    "fa_load_insn:\n  ldr x0, [x0]\n"
    "fa_load_resume:\n  ret\n");
#else
#error "x86-64 and arm64 only"
#endif
int64_t fa_load(const volatile int64_t* p);
extern char fa_load_insn[], fa_load_resume[];

static volatile int calls, bad;
static volatile int jump_mode;
static sigjmp_buf jump;

static void handler(int sig, siginfo_t* info, void* context) {
  ucontext_t* uc = (ucontext_t*)context;
  calls++;
#if defined(__x86_64__)
  const uintptr_t pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#else
  const uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
#endif
  if (sig != SIGSEGV || info->si_code != SEGV_MAPERR || (uintptr_t)info->si_addr != 24 ||
      pc != (uintptr_t)fa_load_insn) {
    bad++;
  }
  if (jump_mode) siglongjmp(jump, 1);
#if defined(__x86_64__)
  uc->uc_mcontext.gregs[REG_RAX] = 0x5eed;
  uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)fa_load_resume;
#else
  uc->uc_mcontext.regs[0] = 0x5eed;
  uc->uc_mcontext.pc = (uint64_t)(uintptr_t)fa_load_resume;
#endif
}

JNIEXPORT jint JNICALL Java_gesher_FaultArtTest_install(JNIEnv* env, jclass type) {
  (void)env;
  (void)type;
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = handler;
  action.sa_flags = SA_SIGINFO;
  sigemptyset(&action.sa_mask);
  return sigaction(SIGSEGV, &action, NULL);
}

// A fault in the library's own code: its handler sets the pc past the load
// and the result register.
JNIEXPORT jlong JNICALL Java_gesher_FaultArtTest_faultAndFix(JNIEnv* env, jclass type) {
  (void)env;
  (void)type;
  jump_mode = 0;
  return (jlong)fa_load((const volatile int64_t*)24);
}

// Faults its handler leaves by siglongjmp, `rounds` times.
JNIEXPORT jint JNICALL Java_gesher_FaultArtTest_faultAndJump(JNIEnv* env, jclass type,
                                                              jint rounds) {
  (void)env;
  (void)type;
  volatile int landed = 0;
  jump_mode = 1;
  for (volatile int i = 0; i < rounds; ++i) {
    if (sigsetjmp(jump, 1) == 0) {
      fa_load((const volatile int64_t*)24);
    } else {
      landed = landed + 1;
    }
  }
  jump_mode = 0;
  return landed;
}

JNIEXPORT jint JNICALL Java_gesher_FaultArtTest_calls(JNIEnv* env, jclass type) {
  (void)env;
  (void)type;
  return calls;
}

JNIEXPORT jint JNICALL Java_gesher_FaultArtTest_bad(JNIEnv* env, jclass type) {
  (void)env;
  (void)type;
  return bad;
}

// A fault nobody takes (no handler installed in this mode).
JNIEXPORT jlong JNICALL Java_gesher_FaultArtTest_crash(JNIEnv* env, jclass type) {
  (void)env;
  (void)type;
  return (jlong)fa_load((const volatile int64_t*)24);
}
