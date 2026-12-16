// SPDX-License-Identifier: Apache-2.0
// One bounded public-API contract for Linux, actual Windows POSIX, and NDK ELF.
// No production behavior is replaced. Process creation is tested by NDK/Linux.
#define _GNU_SOURCE 1
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#if defined(_WIN32)
#include <windows.h>
#endif
#if !defined(_WIN32)
#include <spawn.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <sys/wait.h>
extern char** environ;
#endif

static int failures;
static void check(int okay, const char* label) {
  printf("%s %s\n", okay ? "PASS" : "FAIL", label);
  if (!okay) ++failures;
}
static sigset_t one(int sig) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, sig);
  return set;
}
static int take(int sig, siginfo_t* info, int seconds) {
  sigset_t set = one(sig);
  const struct timespec timeout = {seconds, 0};
  return sigtimedwait(&set, info, &timeout);
}
static void step(void) {
  const struct timespec delay = {0, 10000000};
  nanosleep(&delay, NULL);
}
static void drain(int sig) {
  siginfo_t info;
  for (int i = 0; i < 128 && take(sig, &info, 0) == sig; ++i) {}
}

#if !defined(_WIN32)
static atomic_int alarm_calls;

static void count_alarm(int sig) {
  if (sig == SIGALRM) atomic_fetch_add_explicit(&alarm_calls, 1, memory_order_relaxed);
}

static void interval_timer(void) {
  const sigset_t set = one(SIGALRM);
  sigset_t old;
  if (pthread_sigmask(SIG_BLOCK, &set, &old) != 0) {
    check(0, "block SIGALRM for synchronous delivery");
    return;
  }
  struct itimerval timer = {0}, current = {0};
  check(getitimer(ITIMER_REAL, &current) == 0 && !timerisset(&current.it_value),
        "process starts without a real interval timer");
  check(alarm(3) == 0 && getitimer(ITIMER_REAL, &current) == 0 && current.it_value.tv_sec >= 1,
        "alarm arms the same timer reported by getitimer");
  check(alarm(0) >= 1 && getitimer(ITIMER_REAL, &current) == 0 && !timerisset(&current.it_value),
        "alarm(0) cancels and returns the previous time");

  timer.it_value.tv_usec = 1000000;
  errno = 0;
  check(setitimer(ITIMER_REAL, &timer, NULL) == -1 && errno == EINVAL,
        "reject out-of-range microseconds");
  timer.it_value.tv_usec = 30000;
  timer.it_interval.tv_usec = 30000;
  check(syscall(SYS_setitimer, ITIMER_REAL, &timer, NULL) == 0,
        "setitimer syscall arms the process timer");
  siginfo_t info = {0};
  check(take(SIGALRM, &info, 2) == SIGALRM && info.si_code == SI_KERNEL &&
            info.si_pid == 0 && info.si_uid == 0,
        "blocked default SIGALRM is waitable with kernel signal metadata");
  check(take(SIGALRM, NULL, 2) == SIGALRM,
        "consuming the first alarm rearms the periodic timer");
  memset(&timer, 0, sizeof(timer));
  check(setitimer(ITIMER_REAL, &timer, NULL) == 0, "setitimer disarms a periodic timer");
  drain(SIGALRM);
  check(syscall(SYS_getitimer, ITIMER_REAL, &current) == 0 &&
            !timerisset(&current.it_value) && !timerisset(&current.it_interval),
        "getitimer syscall observes disarm");
  check(take(SIGALRM, NULL, 0) == -1 && errno == EAGAIN, "no extra expiration remains queued");

  struct sigaction action = {0}, old_action = {0};
  action.sa_handler = count_alarm;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGALRM, &action, &old_action) != 0) {
    check(0, "install ordinary alarm handler");
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return;
  }
  pthread_sigmask(SIG_UNBLOCK, &set, NULL);
  timer.it_value.tv_usec = 30000;
  check(setitimer(ITIMER_REAL, &timer, NULL) == 0, "arm a one-shot handler");
  for (int i = 0; i < 200 && atomic_load_explicit(&alarm_calls, memory_order_relaxed) == 0; ++i)
    step();
  check(atomic_load_explicit(&alarm_calls, memory_order_relaxed) == 1,
        "one-shot timer invokes the unblocked handler exactly once");
  alarm(0);
  sigaction(SIGALRM, &old_action, NULL);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}
#endif

static void fifo(void) {
  int sig = SIGRTMIN;
  sigset_t set = one(sig), old;
  check(pthread_sigmask(SIG_BLOCK, &set, &old) == 0, "block RT signal");
  int sent = 0;
  for (; sent < 40; ++sent) {
    union sigval value = {.sival_int = 100 + sent};
    if (sigqueue(getpid(), sig, value) != 0) break;
  }
  check(sent == 40, "forty RT sends exceed former arbitrary 32 cap");
  int ordered = 1, identity = 1;
  for (int i = 0; i < sent; ++i) {
    siginfo_t info = {0};
    ordered &= take(sig, &info, 0) == sig && info.si_value.sival_int == 100 + i;
    identity &= info.si_code == SI_QUEUE && info.si_pid == getpid() && info.si_uid == getuid();
  }
  check(ordered, "RT records retain FIFO values");
  check(identity, "RT records carry actual sender pid and real uid");
  siginfo_t info;
  check(take(sig, &info, 0) == -1 && errno == EAGAIN, "all RT records consumed exactly once");
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static void ignored(void) {
  int sig = SIGRTMIN;
  struct sigaction action = {0}, oldaction;
  action.sa_handler = SIG_IGN;
  sigemptyset(&action.sa_mask);
  sigset_t set = one(sig), old;
  pthread_sigmask(SIG_UNBLOCK, &set, &old);
  check(sigaction(sig, &action, &oldaction) == 0, "install ignore disposition");
  int sent = 0;
  for (; sent < 40; ++sent) {
    union sigval value = {.sival_int = sent};
    if (sigqueue(getpid(), sig, value) != 0) break;
  }
  check(sent == 40, "unblocked ignored signals do not consume queue resources");
  pthread_sigmask(SIG_BLOCK, &set, NULL);
  union sigval value = {.sival_int = 71};
  check(sigqueue(getpid(), sig, value) == 0, "blocked ignored signal can be queued");
  siginfo_t info = {0};
  check(take(sig, &info, 0) == sig && info.si_value.sival_int == 71,
        "blocked ignored signal remains synchronously waitable");
  for (int i = 0; i < 4; ++i) sigqueue(getpid(), sig, value);
  check(sigaction(sig, &action, NULL) == 0, "reset ignore disposition");
  check(take(sig, &info, 0) == -1 && errno == EAGAIN,
        "SIG_IGN flushes every queued RT instance despite blocked mask");
  sigaction(sig, &oldaction, NULL);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static void quota(void) {
  int sig = SIGRTMIN;
  sigset_t set = one(sig), old;
  pthread_sigmask(SIG_BLOCK, &set, &old);
  struct rlimit limit;
  int got = getrlimit(RLIMIT_SIGPENDING, &limit);
  check(got == 0, "read actual pending-signal resource limit");
  if (got != 0) return;
  struct rlimit zero = limit;
  zero.rlim_cur = 0;
  int changed = setrlimit(RLIMIT_SIGPENDING, &zero);
  check(changed == 0, "lower only this process's soft queue limit to zero");
  if (changed == 0) {
    union sigval value = {.sival_int = 91};
    errno = 0;
    check(sigqueue(getpid(), sig, value) == -1 && errno == EAGAIN,
          "RT sigqueue reports EAGAIN at configured quota");
    check(kill(getpid(), sig) == 0, "RT kill survives queue quota exhaustion");
    check(setrlimit(RLIMIT_SIGPENDING, &limit) == 0, "restore original resource limit");
    siginfo_t info = {0};
    check(take(sig, &info, 0) == sig, "RT kill fallback remains waitable");
    check(info.si_code == SI_USER && info.si_pid == 0 && info.si_uid == 0 &&
              info.si_value.sival_ptr == NULL, "allocation fallback does not invent siginfo");
  }
  drain(sig);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static void priority(void) {
  sigset_t set, old;
  sigemptyset(&set);
  for (int i = 0; i < 3; ++i) sigaddset(&set, SIGRTMIN + i);
  pthread_sigmask(SIG_BLOCK, &set, &old);
  for (int i = 2; i >= 0; --i) {
    for (int v = 1; v <= 2; ++v) {
      union sigval value = {.sival_int = i * 10 + v};
      check(sigqueue(getpid(), SIGRTMIN + i, value) == 0, "enqueue priority fixture");
    }
  }
  const struct timespec zero = {0, 0};
  int ordered = 1;
  for (int i = 0; i < 3; ++i) {
    for (int v = 1; v <= 2; ++v) {
      siginfo_t info = {0};
      ordered &= sigtimedwait(&set, &info, &zero) == SIGRTMIN + i && info.si_value.sival_int == i * 10 + v;
    }
  }
  check(ordered, "lowest RT signal number first and FIFO within each number");
  pthread_sigmask(SIG_SETMASK, &old, NULL);

  sigset_t directed = one(SIGUSR1);
  sigaddset(&directed, SIGSYS);
  sigaddset(&directed, SIGRTMIN);
  int masking = pthread_sigmask(SIG_BLOCK, &directed, &old);
  check(masking == 0, "block signals for private and shared queue priority");
  if (masking != 0) return;
  check(kill(getpid(), SIGUSR1) == 0, "enqueue lower-numbered process signal");
  check(pthread_kill(pthread_self(), SIGRTMIN) == 0, "enqueue higher-numbered thread signal");
  check(pthread_kill(pthread_self(), SIGUSR1) == 0, "enqueue lower-numbered thread signal");
  check(pthread_kill(pthread_self(), SIGSYS) == 0, "enqueue synchronous-priority thread signal");
  const int expected[] = {SIGSYS, SIGUSR1, SIGRTMIN, SIGUSR1};
  for (int i = 0; i < 4; ++i) {
    check(sigtimedwait(&directed, NULL, &zero) == expected[i],
          "thread-directed queue is drained before process queue with synchronous priority");
  }
  while (sigtimedwait(&directed, NULL, &zero) > 0) {}
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static void timeout_errors(void) {
  sigset_t set = one(SIGRTMIN), old;
  pthread_sigmask(SIG_BLOCK, &set, &old);
  const struct timespec invalid[] = {{-1, 0}, {0, -1}, {0, 1000000000}};
  for (int i = 0; i < 3; ++i) {
    errno = 0;
    check(sigtimedwait(&set, NULL, &invalid[i]) == -1 && errno == EINVAL,
          "invalid timeout returns EINVAL");
  }
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static atomic_int thread_ready, thread_go, thread_ok, inherited;
static void* targeted(void* unused) {
  (void)unused;
  sigset_t old, set = one(SIGRTMIN);
  pthread_sigmask(SIG_BLOCK, &set, &old);
  atomic_store(&inherited, sigismember(&old, SIGUSR2) == 1);
  atomic_store(&thread_ready, 1);
  for (int i = 0; i < 300 && !atomic_load(&thread_go); ++i) step();
  int okay = 1;
  for (int i = 0; i < 3; ++i) {
    siginfo_t info = {0};
    // glibc's sigtimedwait wrapper rewrites SI_TKILL to SI_USER. Bionic's
    // pinned wrapper forwards the kernel result unchanged; neither Gesher
    // role gets the glibc-only normalization in this Linux reference build.
#if defined(__GLIBC__)
    const int expected_code = SI_USER;
#else
    const int expected_code = SI_TKILL;
#endif
    okay &= take(SIGRTMIN, &info, 1) == SIGRTMIN && info.si_code == expected_code &&
            info.si_pid == getpid() && info.si_uid == getuid();
  }
  atomic_store(&thread_ok, okay);
  return NULL;
}
static void thread_target(void) {
  sigset_t set = one(SIGRTMIN), old;
  sigaddset(&set, SIGUSR2);
  pthread_sigmask(SIG_BLOCK, &set, &old);
  pthread_t thread;
  int created = pthread_create(&thread, NULL, targeted, NULL);
  check(created == 0, "create ordinary target pthread");
  if (created != 0) return;
  for (int i = 0; i < 300 && !atomic_load(&thread_ready); ++i) step();
  check(atomic_load(&thread_ready), "target publishes its blocked mask");
  for (int i = 0; i < 3; ++i) check(pthread_kill(thread, SIGRTMIN) == 0, "send RT signal to target pthread");
  siginfo_t info;
  check(take(SIGRTMIN, &info, 0) == -1 && errno == EAGAIN,
        "another thread cannot consume target's pending signal");
  atomic_store(&thread_go, 1);
  check(pthread_join(thread, NULL) == 0, "join actual target pthread");
  check(atomic_load(&thread_ok), "target consumes all three RT instances with sender identity");
  check(atomic_load(&inherited), "pthread inherits its creator's blocked mask");
  drain(SIGRTMIN);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static unsigned char alternate[65536];
static volatile sig_atomic_t handler_stack, handler_mask, context_mask, context_pc, handler_value;
static void inspect_handler(int sig, siginfo_t* info, void* raw) {
  unsigned char local;
  uintptr_t at = (uintptr_t)&local;
  handler_stack = at >= (uintptr_t)alternate && at < (uintptr_t)alternate + sizeof(alternate);
  sigset_t mask;
  pthread_sigmask(SIG_BLOCK, NULL, &mask);
  handler_mask = sigismember(&mask, SIGUSR2) == 1 && sigismember(&mask, sig) == 1;
  ucontext_t* context = (ucontext_t*)raw;
  context_mask = sigismember(&context->uc_sigmask, SIGUSR1) == 1 &&
                 sigismember(&context->uc_sigmask, SIGUSR2) == 1;
#if defined(__aarch64__)
  context_pc = context->uc_mcontext.pc != 0;
#elif defined(__x86_64__)
  context_pc = context->uc_mcontext.gregs[REG_RIP] != 0;
#endif
  handler_value = info->si_value.sival_int;
}
static void handler(void) {
  sigset_t set = one(SIGUSR1), old;
  sigaddset(&set, SIGUSR2);
  pthread_sigmask(SIG_BLOCK, &set, &old);
  stack_t stack = {0}, oldstack;
  stack.ss_sp = alternate;
  stack.ss_size = sizeof(alternate);
  check(sigaltstack(&stack, &oldstack) == 0, "register alternate stack");
  struct sigaction action = {0}, oldaction;
  action.sa_sigaction = inspect_handler;
  action.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigemptyset(&action.sa_mask);
  check(sigaction(SIGUSR1, &action, &oldaction) == 0, "install ordinary SA_SIGINFO SA_ONSTACK handler");
  union sigval value = {.sival_int = 456};
  check(sigqueue(getpid(), SIGUSR1, value) == 0, "queue signal for sigsuspend");
  sigset_t temporary;
  sigfillset(&temporary);
  sigdelset(&temporary, SIGUSR1);
  check(sigsuspend(&temporary) == -1 && errno == EINTR, "sigsuspend returns EINTR after handler");
  check(handler_stack, "handler actually runs on registered alternate stack");
  check(handler_mask, "handler runs with temporary mask and deferred signal blocked");
  check(context_mask, "ucontext contains pre-sigsuspend signal mask");
  check(context_pc, "ucontext contains actual interrupted program counter");
  check(handler_value == 456, "handler sees queued value");
  sigset_t after;
  pthread_sigmask(SIG_BLOCK, NULL, &after);
  check(sigismember(&after, SIGUSR1) == 1 && sigismember(&after, SIGUSR2) == 1,
        "sigsuspend restores original mask");
  sigaction(SIGUSR1, &oldaction, NULL);
  sigaltstack(&oldstack, NULL);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}

// Qualification for the currently supported Windows boundary. The full
// Android/Linux contracts above remain separate reference observations.
static volatile sig_atomic_t ordinary_calls, ordinary_mask;
static volatile sig_atomic_t onstack_calls, onstack_on_alternate;
static void onstack_handler(int sig) {
  (void)sig;
  unsigned char local;
  uintptr_t at = (uintptr_t)&local;
  onstack_on_alternate = at > (uintptr_t)alternate && at <= (uintptr_t)alternate + sizeof(alternate);
  onstack_calls += 1;
}
static void ordinary_handler(int sig) {
  sigset_t active;
  pthread_sigmask(SIG_BLOCK, NULL, &active);
  ordinary_mask = sigismember(&active, sig) == 1 && sigismember(&active, SIGUSR2) == 1;
  ordinary_calls += 1;
}
#if !defined(_WIN32)
static volatile sig_atomic_t info_calls, info_value, info_code, info_pid, info_return_mask, info_pc;
static void siginfo_handler(int sig, siginfo_t* info, void* raw) {
  ucontext_t* context = (ucontext_t*)raw;
  info_calls += 1;
  info_value = info->si_value.sival_int;
  info_code = info->si_code == SI_QUEUE;
  info_pid = info->si_pid == getpid();
  info_return_mask = sigismember(&context->uc_sigmask, sig) == 1 &&
                     sigismember(&context->uc_sigmask, SIGUSR2) == 1;
#if defined(__aarch64__)
  info_pc = context->uc_mcontext.pc != 0 && context->uc_mcontext.sp != 0;
#else
  info_pc = context->uc_mcontext.gregs[REG_RIP] != 0 && context->uc_mcontext.gregs[REG_RSP] != 0;
#endif
}
// The guest shim runs SA_SIGINFO handlers on the ordinary stack with the
// queued record and the thread's actual context at the delivery point.
static void siginfo_delivery(int sig, const sigset_t* temporary) {
  struct sigaction action = {0};
  action.sa_sigaction = siginfo_handler;
  action.sa_flags = SA_SIGINFO | SA_RESETHAND;
  sigemptyset(&action.sa_mask);
  check(sigaction(sig, &action, NULL) == 0, "install guest SA_SIGINFO handler");
  union sigval value = {.sival_int = 655};
  check(sigqueue(getpid(), sig, value) == 0, "queue blocked signal for SA_SIGINFO delivery");
  check(sigsuspend(temporary) == -1 && errno == EINTR, "SA_SIGINFO handler runs and sigsuspend returns EINTR");
  check(info_calls == 1 && info_value == 655 && info_code && info_pid,
        "SA_SIGINFO handler receives the queued record");
  check(info_return_mask, "SA_SIGINFO ucontext reports the pre-sigsuspend mask");
  check(info_pc, "SA_SIGINFO ucontext reports actual program counter and stack pointer");
  struct sigaction after;
  sigaction(sig, NULL, &after);
  check(after.sa_handler == SIG_DFL, "SA_SIGINFO SA_RESETHAND delivery resets the action");
}
#endif

static void capabilities(void) {
  const int sig = SIGRTMIN;
  sigset_t blocked = one(sig), original;
  sigaddset(&blocked, SIGUSR2);
  check(pthread_sigmask(SIG_BLOCK, &blocked, &original) == 0, "block capability fixture signals");
  struct sigaction saved, action = {0};
  sigaction(sig, NULL, &saved);
  stack_t stack = {0}, oldstack;
  stack.ss_sp = alternate;
  stack.ss_size = sizeof(alternate);
  check(sigaltstack(&stack, &oldstack) == 0, "register alternate stack");
  sigset_t temporary;
  sigfillset(&temporary);
  sigdelset(&temporary, sig);
#if defined(_WIN32)
  // The host layer reports asynchronous SA_SIGINFO unsupported. The guest
  // shim delivers SA_SIGINFO (siginfo_delivery below), for an ARM64 program
  // run by the x86-64 translator too, with the guest's registers.
  for (int mode = 0; mode < 1; ++mode) {
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = inspect_handler;
    action.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&action.sa_mask);
    check(sigaction(sig, &action, NULL) == 0, "install disposition for deferred capability test");
    union sigval value = {.sival_int = 640 + mode};
    check(sigqueue(getpid(), sig, value) == 0,
          "blocked enqueue remains valid despite unused asynchronous handler flags");
    errno = 0;
    check(sigsuspend(&temporary) == -1 && errno == ENOSYS,
          "unsupported handler delivery reports ENOSYS before consuming the record");
    sigset_t after;
    pthread_sigmask(SIG_BLOCK, NULL, &after);
    check(sigismember(&after, sig) == 1 && sigismember(&after, SIGUSR2) == 1,
          "unsupported delivery restores the original mask");
    struct sigaction after_action;
    sigaction(sig, NULL, &after_action);
    check((after_action.sa_flags & SA_RESETHAND) != 0 &&
              after_action.sa_handler == action.sa_handler,
          "unsupported delivery does not reset its disposition");
    siginfo_t info = {0};
    check(take(sig, &info, 0) == sig && info.si_value.sival_int == 640 + mode &&
              info.si_code == SI_QUEUE && info.si_pid == getpid(),
          "synchronous wait retrieves the original unsupported-delivery record");
  }
#endif
  check(ordinary_calls == 0 && handler_value == 0,
        "unsupported delivery never invokes a handler with an invented context or stack");
#if !defined(_WIN32)
  siginfo_delivery(sig, &temporary);
  // Local default-stop delivery stays unsupported (no job control): the
  // guest's mask change and immediate send reject it before any change.
  {
    sigset_t stop_only = one(SIGTSTP);
    pthread_sigmask(SIG_BLOCK, &stop_only, NULL);
    struct sigaction stop_default = {0}, saved_stop;
    stop_default.sa_handler = SIG_DFL;
    sigaction(SIGTSTP, &stop_default, &saved_stop);
    check(kill(getpid(), SIGTSTP) == 0, "blocked default-stop signal is queued");
    check(pthread_sigmask(SIG_UNBLOCK, &stop_only, NULL) == ENOSYS,
          "guest mask change rejects unsupported pending delivery before changing the mask");
    sigset_t still;
    pthread_sigmask(SIG_BLOCK, NULL, &still);
    check(sigismember(&still, SIGTSTP) == 1, "the rejected mask change leaves the mask unchanged");
    siginfo_t stop_info = {0};
    check(take(SIGTSTP, &stop_info, 0) == SIGTSTP,
          "synchronous wait retrieves the unsupported default-stop record");
    check(pthread_sigmask(SIG_UNBLOCK, &stop_only, NULL) == 0,
          "unused unsupported disposition does not prevent an empty mask change");
    errno = 0;
    check(kill(getpid(), SIGTSTP) == -1 && errno == ENOSYS,
          "guest immediate unsupported request fails before admission");
    siginfo_t absent;
    pthread_sigmask(SIG_BLOCK, &stop_only, NULL);
    check(take(SIGTSTP, &absent, 0) == -1 && errno == EAGAIN,
          "failed immediate guest send creates no pending record");
    sigaction(SIGTSTP, &saved_stop, NULL);
  }
#endif
  // SA_ONSTACK runs on the registered alternate stack (the whole contract:
  // tests/exec/altstack_contract.c).
  memset(&action, 0, sizeof(action));
  action.sa_handler = onstack_handler;
  action.sa_flags = SA_ONSTACK | SA_RESETHAND;
  sigemptyset(&action.sa_mask);
  sigaction(sig, &action, NULL);
  union sigval onstack_value = {.sival_int = 641};
  check(sigqueue(getpid(), sig, onstack_value) == 0 && sigsuspend(&temporary) == -1 && errno == EINTR,
        "SA_ONSTACK handler executes and sigsuspend returns EINTR");
  check(onstack_calls == 1 && onstack_on_alternate,
        "SA_ONSTACK handler runs on the registered alternate stack");
  memset(&action, 0, sizeof(action));
  action.sa_handler = ordinary_handler;
  action.sa_flags = SA_RESETHAND;
  sigemptyset(&action.sa_mask);
  sigaction(sig, &action, NULL);
  union sigval value = {.sival_int = 710};
  check(sigqueue(getpid(), sig, value) == 0, "queue supported ordinary handler");
  check(sigsuspend(&temporary) == -1 && errno == EINTR,
        "ordinary handler executes and sigsuspend returns EINTR");
  check(ordinary_calls == 1 && ordinary_mask, "ordinary handler observes deferral and the temporary mask");
  sigaction(sig, NULL, &action);
  check(action.sa_handler == SIG_DFL, "successful SA_RESETHAND delivery resets the action");
  stack.ss_flags = SS_DISABLE;
  check(sigaltstack(&stack, NULL) == 0, "disable alternate stack");
  action.sa_handler = ordinary_handler;
  action.sa_flags = SA_ONSTACK;
  sigaction(sig, &action, NULL);
  check(sigqueue(getpid(), sig, value) == 0 && sigsuspend(&temporary) == -1 && errno == EINTR &&
            ordinary_calls == 2,
        "SA_ONSTACK with a disabled alternate stack uses the supported ordinary stack");
  errno = 0;
  check(kill(getpid(), SIGSTOP) == -1 && errno == ENOSYS,
        "local default SIGSTOP reports unsupported without terminating the process");
  sigset_t stopset = one(SIGTSTP);
  pthread_sigmask(SIG_BLOCK, &stopset, NULL);
  struct sigaction stopaction = {0}, oldstop;
  stopaction.sa_handler = SIG_DFL;
  sigaction(SIGTSTP, &stopaction, &oldstop);
  check(kill(getpid(), SIGTSTP) == 0, "blocked stop signal remains synchronously waitable");
  sigfillset(&temporary);
  sigdelset(&temporary, SIGTSTP);
  check(sigsuspend(&temporary) == -1 && errno == ENOSYS,
        "default-stop delivery cannot be converted to process exit");
  siginfo_t stopinfo;
  check(take(SIGTSTP, &stopinfo, 0) == SIGTSTP, "unsupported default stop retains its pending record");
  sigaction(SIGTSTP, &oldstop, NULL);
  sigaction(sig, &saved, NULL);
  sigaltstack(&oldstack, NULL);
  pthread_sigmask(SIG_SETMASK, &original, NULL);
}

static void* self_targeted(void* unused) {
  (void)unused;
  sigset_t set = one(SIGRTMIN);
  int okay = pthread_sigmask(SIG_BLOCK, &set, NULL) == 0;
  for (int i = 0; i < 3; ++i) okay &= pthread_kill(pthread_self(), SIGRTMIN) == 0;
  atomic_store(&thread_ready, 1);
  for (int i = 0; i < 300 && !atomic_load(&thread_go); ++i) step();
  const int expected = 4;  // three of its own and one from the other thread's pthread_kill
  for (int i = 0; i < expected; ++i) {
    siginfo_t info = {0};
    okay &= take(SIGRTMIN, &info, 0) == SIGRTMIN && info.si_pid == getpid();
  }
  atomic_store(&thread_ok, okay);
  return NULL;
}
static void self_target(void) {
  sigset_t set = one(SIGRTMIN), old;
  pthread_sigmask(SIG_BLOCK, &set, &old);
  pthread_t thread;
  int created = pthread_create(&thread, NULL, self_targeted, NULL);
  check(created == 0, "create self-directed queue owner");
  if (created != 0) return;
  for (int i = 0; i < 300 && !atomic_load(&thread_ready); ++i) step();
  check(atomic_load(&thread_ready), "owner queued its own RT records");
  check(pthread_kill(thread, 0) == 0, "signal zero still validates a live other thread");
  // Both layers queue a signal the exact target blocks in that thread's own queue.
  check(pthread_kill(thread, SIGRTMIN) == 0, "exact live target accepts a blocked RT record");
  siginfo_t info;
  check(take(SIGRTMIN, &info, 0) == -1 && errno == EAGAIN,
        "a competing waiter cannot consume another thread's own RT records");
  atomic_store(&thread_go, 1);
  check(pthread_join(thread, NULL) == 0 && atomic_load(&thread_ok),
        "owner consumes its complete queue before actual thread exit");
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static void* leave_pending(void* unused) {
  (void)unused;
  sigset_t set = one(SIGRTMIN);
  int okay = pthread_sigmask(SIG_BLOCK, &set, NULL) == 0 &&
             pthread_kill(pthread_self(), SIGRTMIN) == 0;
  atomic_store(&thread_ok, okay);
  return NULL;
}
static void retirement(void) {
  sigset_t set = one(SIGRTMIN), old;
  pthread_sigmask(SIG_BLOCK, &set, &old);
  struct rlimit limit;
  int got = getrlimit(RLIMIT_SIGPENDING, &limit);
  check(got == 0, "read queue limit for one-record lifetime check");
  if (got != 0) return;
  struct rlimit single = limit;
  single.rlim_cur = 1;
  int changed = setrlimit(RLIMIT_SIGPENDING, &single);
  check(changed == 0, "set a one-record limit in this isolated fixture process");
  if (changed != 0) return;
  pthread_t thread;
  int created = pthread_create(&thread, NULL, leave_pending, NULL);
  check(created == 0, "create one exiting queue owner");
  if (created == 0) {
    check(pthread_join(thread, NULL) == 0 && atomic_load(&thread_ok),
          "thread exits with exactly one queued RT record");
    // Kernel-exit callbacks may be scheduled after join. Only ordinary
    // process queue operations follow: no Self-registration or pthread_kill
    // operation is allowed to act as a lazy-reaper trigger.
    union sigval value = {.sival_int = 811};
    int admitted = 0;
    for (int i = 0; i < 200; ++i) {
      if (sigqueue(getpid(), SIGRTMIN, value) == 0) { admitted = 1; break; }
      if (errno != EAGAIN) break;
      step();
    }
    check(admitted, "actual exit releases queued-record charge without unrelated reaping");
    if (admitted) {
      siginfo_t info = {0};
      check(take(SIGRTMIN, &info, 0) == SIGRTMIN && info.si_value.sival_int == 811,
            "remaining thread can use the released queue capacity");
    }
  }
  check(setrlimit(RLIMIT_SIGPENDING, &limit) == 0, "restore queue limit after lifetime check");
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}

#if !defined(_WIN32)
// All children are created by this fixture. No signal targets are discovered.
static int collect(pid_t pid, int* status, int options) {
  for (int i = 0; i < 200; ++i) {
    int result = waitpid(pid, status, options | WNOHANG);
    if (result != 0) return result;
    step();
  }
  return 0;
}
static pid_t spawn_child(const char* path, const char* mode, int* ready) {
  int channel[2];
  if (pipe(channel) != 0) return -1;
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addclose(&actions, channel[0]);
  posix_spawn_file_actions_adddup2(&actions, channel[1], 3);
  if (channel[1] != 3) posix_spawn_file_actions_addclose(&actions, channel[1]);
  char* args[] = {(char*)path, (char*)mode, NULL};
  pid_t pid = -1;
  int result = posix_spawn(&pid, path, &actions, NULL, args, environ);
  posix_spawn_file_actions_destroy(&actions);
  close(channel[1]);
  if (result != 0) { close(channel[0]); return -1; }
  *ready = channel[0];
  return pid;
}
static void cleanup_child(pid_t pid) {
  if (pid > 0) { kill(pid, SIGKILL); int status; collect(pid, &status, 0); }
}
static int child_cross(void) {
  sigset_t set = one(SIGRTMIN);
  sigaddset(&set, SIGRTMIN + 1);
  pthread_sigmask(SIG_BLOCK, &set, NULL);
  if (write(3, "R", 1) != 1) return 4;
  close(3);
  const struct timespec timeout = {2, 0};
  // Sender sends in this order, preserving repeated same-number RT records.
  for (int i = 0; i < 4; ++i) {
    siginfo_t info = {0};
    int sig = sigtimedwait(&set, &info, &timeout);
    check(sig == SIGRTMIN && info.si_code == SI_QUEUE && info.si_value.sival_int == 900 + i &&
              info.si_pid == getppid() && info.si_uid == getuid(),
          "cross-process RT value order and sender identity survive transport");
  }
  return failures ? 1 : 0;
}
static void cross_process(const char* path) {
  int ready = -1;
  pid_t pid = spawn_child(path, "--child-cross", &ready);
  check(pid > 0, "spawn owned ELF signal receiver");
  if (pid <= 0) return;
  // Child has a bounded wait; the CI supervisor also bounds the parent tree.
  char byte = 0;
  int initialized = read(ready, &byte, 1) == 1 && byte == 'R';
  close(ready);
  check(initialized, "owned child announces ready after blocking RT signal");
  if (!initialized) { cleanup_child(pid); return; }
  for (int i = 0; i < 4; ++i) {
    union sigval value = {.sival_int = 900 + i};
    check(sigqueue(pid, SIGRTMIN, value) == 0, "sigqueue to owned child succeeds");
  }
  int status = 0;
  int result = collect(pid, &status, 0);
  check(result == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "real child verifies all cross-process RT records");
  if (result == 0) cleanup_child(pid);
}
static void stop_continue(const char* path) {
  int ready = -1;
  pid_t pid = spawn_child(path, "--child-stop", &ready);
  check(pid > 0, "spawn owned stop/continue child");
  if (pid <= 0) return;
  close(ready);
  int status = 0;
  int stopped = collect(pid, &status, WUNTRACED);
  check(stopped == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP,
        "SIGSTOP creates real stopped wait status without exiting");
  if (stopped == pid && WIFSTOPPED(status)) {
    check(kill(pid, SIGCONT) == 0, "SIGCONT resumes owned stopped process");
    int continued = collect(pid, &status, WCONTINUED);
    check(continued == pid && WIFCONTINUED(status), "waitpid reports continued state");
    int exited = collect(pid, &status, 0);
    check(exited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "resumed child exits normally");
    if (exited == 0) cleanup_child(pid);
  } else if (stopped == 0) cleanup_child(pid);
}
static void exit_status(const char* path) {
  const char* modes[] = {"--child-exit143", "--child-term"};
  for (int i = 0; i < 2; ++i) {
    int ready = -1;
    pid_t pid = spawn_child(path, modes[i], &ready);
    check(pid > 0, "spawn owned status child");
    if (pid <= 0) continue;
    close(ready);
    int status = 0;
    int result = collect(pid, &status, 0);
    check(result == pid && (i == 0 ? WIFEXITED(status) && WEXITSTATUS(status) == 143
                                  : WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM),
          i == 0 ? "normal exit143 is distinct from SIGTERM termination"
                 : "signal termination yields WIFSIGNALED and actual signal");
    if (result == 0) cleanup_child(pid);
  }
}
#endif

static void remote_capabilities(const char* path) {
#if defined(_WIN32)
  (void)path;
  char executable[MAX_PATH], command[MAX_PATH + 64];
  DWORD length = GetModuleFileNameA(NULL, executable, sizeof(executable));
  check(length != 0 && length < sizeof(executable), "resolve this fixture executable");
  if (length == 0 || length >= sizeof(executable)) return;
  snprintf(command, sizeof(command), "\"%s\" --child-remote-capability", executable);
  STARTUPINFOA startup = {0};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process = {0};
  int created = CreateProcessA(executable, command, NULL, NULL, FALSE, 0, NULL, NULL,
                               &startup, &process) != 0;
  check(created, "create owned Windows receiver");
  if (!created) return;
  CloseHandle(process.hThread);
  pid_t pid = (pid_t)process.dwProcessId;
#else
  int ready = -1;
  pid_t pid = spawn_child(path, "--child-remote-capability", &ready);
  check(pid > 0, "create owned ELF receiver");
  if (pid <= 0) return;
  char byte = 0;
  int initialized = read(ready, &byte, 1) == 1 && byte == 'R';
  close(ready);
  check(initialized, "owned ELF receiver announces readiness");
  if (!initialized) { cleanup_child(pid); return; }
#endif
  check(kill(pid, 0) == 0, "ordinary remote signal zero preserves existence checking");
  union sigval value = {.sival_int = 919};
  errno = 0;
  check(kill(pid, SIGRTMIN) == -1 && errno == ENOSYS,
        "remote RT kill cannot claim multiplicity through a bitmap mailbox");
  errno = 0;
  check(sigqueue(pid, SIGRTMIN, value) == -1 && errno == ENOSYS,
        "remote RT sigqueue rejects unsupported queued transport");
  errno = 0;
  check(sigqueue(pid, SIGUSR1, value) == -1 && errno == ENOSYS,
        "remote standard sigqueue cannot silently discard its value");
  check(kill(pid, SIGTERM) == 0, "ordinary remote termination remains supported");
#if defined(_WIN32)
  DWORD waited = WaitForSingleObject(process.hProcess, 2000);
  check(waited == WAIT_OBJECT_0, "owned receiver actually terminates");
  if (waited != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 2000);
  }
  CloseHandle(process.hProcess);
#else
  int status = 0;
  int result = collect(pid, &status, 0);
  check(result == pid, "owned receiver actually terminates and is collected");
  if (result == 0) cleanup_child(pid);
#endif
}


#if !defined(_WIN32)
static atomic_int posix_timer_calls;
static void posix_timer_callback(union sigval value) {
  if (value.sival_int == 1976)
    atomic_fetch_add_explicit(&posix_timer_calls, 1, memory_order_release);
}

// Linux 6.13 drops a deleted timer's queued notification at dequeue; older
// kernels still deliver that one record. Gesher drops it, and its uname
// release names no kernel version, so only a real older kernel may deliver it.
static int deleted_timer_may_deliver(void) {
  struct utsname name;
  int major = 0, minor = 0;
  return uname(&name) == 0 && sscanf(name.release, "%d.%d", &major, &minor) == 2 &&
         major > 0 && (major < 6 || (major == 6 && minor < 13));
}
static int take_after_delete(int sig, siginfo_t* info, int seconds, int deleted_value) {
  int got = take(sig, info, seconds);
  if (got == sig && info->si_code == SI_TIMER && info->si_value.sival_int == deleted_value &&
      deleted_timer_may_deliver())
    got = take(sig, info, seconds);
  return got;
}
// Nothing of sig remains, except one such old-kernel record per deleted timer.
static int deleted_timers_silent(int sig, int timers) {
  siginfo_t info;
  int stale = 0;
  while (take(sig, &info, 0) == sig) {
    if (info.si_code != SI_TIMER || !deleted_timer_may_deliver()) return 0;
    ++stale;
  }
  return errno == EAGAIN && stale <= timers;
}
static int timer_pending(int sig) {
  sigset_t set;
  for (int i = 0; i < 200; ++i) {
    if (sigpending(&set) == 0 && sigismember(&set, sig) == 1) return 1;
    step();
  }
  return 0;
}
static int signal_timer(int sig, int value, timer_t* timer) {
  struct sigevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.sigev_notify = SIGEV_SIGNAL;
  ev.sigev_signo = sig;
  ev.sigev_value.sival_int = value;
  return timer_create(CLOCK_MONOTONIC, &ev, timer) == 0;
}
static int arm_ms(timer_t timer, long first, long period) {
  const struct itimerspec spec = {{period / 1000, period % 1000 * 1000000},
                                  {first / 1000, first % 1000 * 1000000}};
  return timer_settime(timer, 0, &spec, NULL) == 0;
}
static int deleted_timer_rejected(timer_t timer) {
  struct itimerspec spec = {{0, 0}, {1, 0}};
  errno = 0;
  int rejected = timer_settime(timer, 0, &spec, NULL) == -1 && errno == EINVAL;
  errno = 0;
  rejected &= timer_gettime(timer, &spec) == -1 && errno == EINVAL;
  errno = 0;
  return rejected && timer_getoverrun(timer) == -1 && errno == EINVAL;
}

// ITIMER_REAL and a POSIX timer share SIGALRM's one standard-signal record. An
// alarm expiry merged into the timer record is forwarded when SIGALRM is
// dequeued, and when timer_delete drops that record.
static void posix_timer_alarm(void) {
  sigset_t mask = one(SIGALRM), previous;
  if (pthread_sigmask(SIG_BLOCK, &mask, &previous) != 0) {
    check(0, "block SIGALRM for POSIX timer records");
    return;
  }
  timer_t timer;
  if (!signal_timer(SIGALRM, 4242, &timer)) {
    check(0, "create a SIGALRM POSIX timer");
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return;
  }
  struct itimerval real = {{0, 200000}, {0, 10000}};
  siginfo_t info = {0};
  check(arm_ms(timer, 5, 0) && timer_pending(SIGALRM), "POSIX timer queues SIGALRM");
  check(setitimer(ITIMER_REAL, &real, NULL) == 0, "arm periodic ITIMER_REAL beside it");
  for (int i = 0; i < 5; ++i) step();
  check(take(SIGALRM, &info, 2) == SIGALRM && info.si_code == SI_TIMER &&
        info.si_value.sival_int == 4242, "pending timer record absorbs the alarm expiry");
  check(take(SIGALRM, &info, 2) == SIGALRM && info.si_code == SI_KERNEL,
        "dequeuing the merged record forwards ITIMER_REAL");
  check(arm_ms(timer, 5, 0) && timer_pending(SIGALRM), "POSIX timer queues SIGALRM again");
  for (int i = 0; i < 30; ++i) step();
  check(timer_delete(timer) == 0, "delete the timer while it holds a merged alarm");
  check(deleted_timer_rejected(timer), "deleted SIGALRM timer is rejected with EINVAL");
  check(take_after_delete(SIGALRM, &info, 2, 4242) == SIGALRM && info.si_code == SI_KERNEL,
        "deleted timer record is dropped and ITIMER_REAL is forwarded");
  memset(&real, 0, sizeof(real));
  check(setitimer(ITIMER_REAL, &real, NULL) == 0, "disarm ITIMER_REAL");
  drain(SIGALRM);
  pthread_sigmask(SIG_SETMASK, &previous, NULL);
}

// A deleted timer's queued RT record is dropped; records around it stay in order.
static void posix_timer_delete_pending(void) {
  const int sig = SIGRTMIN;
  sigset_t mask = one(sig), previous;
  if (pthread_sigmask(SIG_BLOCK, &mask, &previous) != 0) {
    check(0, "block RT signal for a pending timer record");
    return;
  }
  timer_t timer;
  if (!signal_timer(sig, 35, &timer)) {
    check(0, "create an RT POSIX timer");
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return;
  }
  union sigval value = {.sival_int = 801};
  siginfo_t info = {0};
  check(sigqueue(getpid(), sig, value) == 0 && arm_ms(timer, 10, 0),
        "queue an RT record before arming the timer");
  for (int i = 0; i < 6; ++i) step();
  value.sival_int = 802;
  check(sigqueue(getpid(), sig, value) == 0, "queue an RT record after the timer record");
  check(timer_delete(timer) == 0, "delete the timer while its record is pending");
  check(deleted_timer_rejected(timer), "deleted RT timer is rejected with EINVAL");
  check(take(sig, &info, 2) == sig && info.si_code == SI_QUEUE && info.si_value.sival_int == 801 &&
        take_after_delete(sig, &info, 2, 35) == sig && info.si_code == SI_QUEUE &&
        info.si_value.sival_int == 802, "deleting a timer keeps the surrounding RT records in order");
  check(take(sig, &info, 0) == -1 && errno == EAGAIN, "deleted timer record is never delivered");
  pthread_sigmask(SIG_SETMASK, &previous, NULL);
}

// Independent timers on one standard signal keep one record each, with their
// own overruns; deleting one drops only its own record.
static void posix_timer_shared_signal(void) {
  const int sig = SIGUSR1;
  sigset_t mask = one(sig), previous;
  if (pthread_sigmask(SIG_BLOCK, &mask, &previous) != 0) {
    check(0, "block a standard signal shared by two timers");
    return;
  }
  timer_t first, second;
  if (!signal_timer(sig, 31, &first)) {
    check(0, "create the first timer on a shared signal");
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return;
  }
  if (!signal_timer(sig, 32, &second)) {
    check(0, "create the second timer on a shared signal");
    timer_delete(first);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return;
  }
  check(arm_ms(first, 10, 10) && arm_ms(second, 15, 20), "arm two periodic timers on one signal");
  for (int i = 0; i < 10; ++i) step();
  int values = 0, overruns = 1;
  for (int i = 0; i < 2; ++i) {
    siginfo_t info = {0};
    if (take(sig, &info, 2) != sig || info.si_code != SI_TIMER) continue;
    const int own = info.si_value.sival_int;
    values |= own == 31 ? 1 : own == 32 ? 2 : 4;
    overruns &= timer_getoverrun(own == 31 ? first : second) >= 1;
  }
  check(values == 3 && overruns, "each timer on one standard signal keeps its own record and overruns");
  check(timer_delete(first) == 0 && timer_delete(second) == 0, "delete both periodic timers");
  check(deleted_timers_silent(sig, 2), "deleted periodic timers leave no notification");

  siginfo_t info = {0};
  check(signal_timer(sig, 33, &first) && signal_timer(sig, 34, &second) &&
        arm_ms(first, 10, 0) && arm_ms(second, 10, 0), "arm two one-shot timers on one signal");
  for (int i = 0; i < 6; ++i) step();
  check(timer_delete(first) == 0, "delete one timer while both records are pending");
  check(take_after_delete(sig, &info, 2, 33) == sig && info.si_code == SI_TIMER &&
        info.si_value.sival_int == 34, "the other timer's record survives the deletion");
  check(timer_delete(second) == 0 && deleted_timers_silent(sig, 1),
        "the deleted timer's record is dropped without a substitute");
  pthread_sigmask(SIG_SETMASK, &previous, NULL);
}

static atomic_int timer_handler_calls;
static void count_timer_signal(int sig) {
  if (sig == SIGUSR2) atomic_fetch_add_explicit(&timer_handler_calls, 1, memory_order_relaxed);
}

// An unblocked plain handler runs once per expiry of a non-SIGALRM timer; on
// Gesher the signal worker dequeues only that timer record and dispatches it.
static void posix_timer_handler(void) {
  struct sigaction action = {0}, old_action = {0};
  action.sa_handler = count_timer_signal;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGUSR2, &action, &old_action) != 0) {
    check(0, "install a handler for a timer signal");
    return;
  }
  timer_t timer;
  if (!signal_timer(SIGUSR2, 36, &timer)) {
    check(0, "create a timer for an unblocked handler");
    sigaction(SIGUSR2, &old_action, NULL);
    return;
  }
  check(arm_ms(timer, 10, 0), "arm a one-shot timer for an unblocked handler");
  for (int i = 0; i < 200 && atomic_load_explicit(&timer_handler_calls, memory_order_relaxed) == 0; ++i)
    step();
  for (int i = 0; i < 5; ++i) step();
  check(atomic_load_explicit(&timer_handler_calls, memory_order_relaxed) == 1,
        "one-shot timer invokes the unblocked handler exactly once");
  check(timer_delete(timer) == 0, "delete the handler timer");
  sigaction(SIGUSR2, &old_action, NULL);
}

static timer_t self_deleting_timer;
static atomic_int self_delete_calls;
static atomic_int self_delete_result;
static void delete_own_timer(union sigval value) {
  if (value.sival_int != 2026) return;
  atomic_fetch_add_explicit(&self_delete_calls, 1, memory_order_acq_rel);
  atomic_store_explicit(&self_delete_result, timer_delete(self_deleting_timer),
                        memory_order_release);
}

// A SIGEV_THREAD callback may delete its own periodic timer; no period follows.
// The 500 ms period keeps glibc's thread-per-expiry from starting a second
// callback before the first one's timer_delete runs on a loaded machine.
static void posix_timer_self_delete(void) {
  struct sigevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.sigev_notify = SIGEV_THREAD;
  ev.sigev_notify_function = delete_own_timer;
  ev.sigev_value.sival_int = 2026;
  atomic_store_explicit(&self_delete_result, -2, memory_order_relaxed);
  if (timer_create(CLOCK_MONOTONIC, &ev, &self_deleting_timer) != 0) {
    check(0, "create a callback timer that deletes itself");
    return;
  }
  check(arm_ms(self_deleting_timer, 10, 500), "arm a periodic self-deleting callback");
  for (int i = 0; i < 200 && atomic_load_explicit(&self_delete_calls, memory_order_acquire) == 0; ++i)
    step();
  for (int i = 0; i < 60; ++i) step();
  check(atomic_load_explicit(&self_delete_calls, memory_order_acquire) == 1 &&
        atomic_load_explicit(&self_delete_result, memory_order_acquire) == 0,
        "SIGEV_THREAD callback deletes its own timer and runs no further period");
}

static void posix_timer_contract(void) {
  struct sigevent ev = {0};
  timer_t timer;
  struct itimerspec spec = {0}, old = {0}, current = {0};

  ev.sigev_notify = SIGEV_NONE;
  if (timer_create(CLOCK_MONOTONIC, &ev, &timer) != 0) {
    check(0, "create a POSIX timer without notification");
    return;
  }
  check(timer_gettime(timer, &current) == 0 && current.it_value.tv_sec == 0 &&
        current.it_value.tv_nsec == 0, "new timer is disarmed");
  spec.it_value.tv_sec = 2;
  check(timer_settime(timer, 0, &spec, &old) == 0 &&
        old.it_value.tv_sec == 0 && old.it_value.tv_nsec == 0,
        "arm timer and return old disarmed value");
  check(timer_gettime(timer, &current) == 0 && current.it_value.tv_sec >= 1,
        "armed timer has a real remaining duration");
  spec.it_value.tv_nsec = 1000000000;
  errno = 0;
  check(timer_settime(timer, 0, &spec, NULL) == -1 && errno == EINVAL,
        "invalid nanoseconds fail without changing timer");
  memset(&spec, 0, sizeof(spec));
  check(timer_settime(timer, 0, &spec, &old) == 0 &&
        (old.it_value.tv_sec > 0 || old.it_value.tv_nsec > 0), "disarm returns remaining time");
  check(timer_delete(timer) == 0, "delete the first timer");

  int sig = SIGRTMIN;
  sigset_t mask = one(sig), previous;
  if (pthread_sigmask(SIG_BLOCK, &mask, &previous) != 0) {
    check(0, "block timer notification signal");
    return;
  }
  memset(&ev, 0, sizeof(ev));
  ev.sigev_notify = SIGEV_SIGNAL;
  ev.sigev_signo = sig;
  ev.sigev_value.sival_int = 12345;
  if (timer_create(CLOCK_MONOTONIC, &ev, &timer) != 0) {
    check(0, "create signal timer");
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return;
  }
  spec.it_value.tv_nsec = 20000000;
  spec.it_interval.tv_nsec = 20000000;
  check(timer_settime(timer, 0, &spec, NULL) == 0, "arm a periodic signal timer");
  for (int i = 0; i < 12; ++i) step();
  siginfo_t info = {0};
  check(take(sig, &info, 2) == sig && info.si_code == SI_TIMER &&
        info.si_value.sival_int == 12345, "timer notification contains SI_TIMER and original value");
  check(timer_getoverrun(timer) >= 1, "blocked periodic expirations report overruns");
  check(take(sig, &info, 2) == sig, "periodic notification fires again after dequeue");
  memset(&spec, 0, sizeof(spec));
  check(timer_settime(timer, 0, &spec, NULL) == 0, "disarm periodic timer");
  check(timer_delete(timer) == 0, "delete periodic timer");
  drain(sig);
  pthread_sigmask(SIG_SETMASK, &previous, NULL);

  memset(&ev, 0, sizeof(ev));
  ev.sigev_notify = SIGEV_THREAD;
  ev.sigev_notify_function = posix_timer_callback;
  ev.sigev_value.sival_int = 1976;
  if (timer_create(CLOCK_REALTIME, &ev, &timer) != 0) {
    check(0, "create callback timer");
    return;
  }
  check(clock_gettime(CLOCK_REALTIME, &spec.it_value) == 0, "read realtime for absolute timer");
  spec.it_value.tv_nsec += 40000000;
  if (spec.it_value.tv_nsec >= 1000000000) {
    ++spec.it_value.tv_sec;
    spec.it_value.tv_nsec -= 1000000000;
  }
  check(timer_settime(timer, TIMER_ABSTIME, &spec, NULL) == 0, "arm absolute one-shot callback");
  for (int i = 0; i < 200 && atomic_load_explicit(&posix_timer_calls, memory_order_acquire) == 0; ++i)
    step();
  check(atomic_load_explicit(&posix_timer_calls, memory_order_acquire) == 1,
        "guest callback executes with the original sigval exactly once");
  check(timer_delete(timer) == 0, "delete callback timer");
  posix_timer_alarm();
  posix_timer_delete_pending();
  posix_timer_shared_signal();
  posix_timer_handler();
  posix_timer_self_delete();
}
#endif

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  if (strcmp(argv[1], "self-kill") == 0) {
    if (kill(getpid(), 0) != 0) return 3;
    puts("realtime contract: self SIGKILL");
    if (fflush(stdout) != 0) return 4;
    kill(getpid(), SIGKILL);
    puts("FAIL self SIGKILL returned");
    return 1;
  }
  if (strcmp(argv[1], "--child-remote-capability") == 0) {
#if !defined(_WIN32)
    if (write(3, "R", 1) != 1) return 4;
    close(3);
#endif
    for (int i = 0; i < 500; ++i) step();
    return 0;
  }
#if !defined(_WIN32)
  if (strcmp(argv[1], "--child-cross") == 0) return child_cross();
  if (strcmp(argv[1], "--child-stop") == 0) {
    close(3);
    raise(SIGSTOP);
    // Leave time for WCONTINUED to be collected before this child's exit.
    for (int i = 0; i < 80; ++i) step();
    return 0;
  }
  if (strcmp(argv[1], "--child-exit143") == 0) return 143;
  if (strcmp(argv[1], "--child-term") == 0) { kill(getpid(), SIGTERM); return 5; }
#endif
  printf("realtime contract: %s\n", argv[1]);
  if (strcmp(argv[1], "fifo") == 0) fifo();
  else if (strcmp(argv[1], "ignore") == 0) ignored();
  else if (strcmp(argv[1], "quota") == 0) quota();
  else if (strcmp(argv[1], "priority") == 0) priority();
  else if (strcmp(argv[1], "timeout") == 0) timeout_errors();
  else if (strcmp(argv[1], "thread") == 0) thread_target();
  else if (strcmp(argv[1], "handler") == 0) handler();
  else if (strcmp(argv[1], "capabilities") == 0) capabilities();
  else if (strcmp(argv[1], "self-target") == 0) self_target();
  else if (strcmp(argv[1], "retirement") == 0) retirement();
  else if (strcmp(argv[1], "remote-capabilities") == 0) remote_capabilities(argc >= 3 ? argv[2] : argv[0]);
#if !defined(_WIN32)
  else if (strcmp(argv[1], "interval-timer") == 0) interval_timer();
  else if (strcmp(argv[1], "posix-timer") == 0) posix_timer_contract();
  else if (argc == 3 && strcmp(argv[1], "cross") == 0) cross_process(argv[2]);
  else if (argc == 3 && strcmp(argv[1], "stop") == 0) stop_continue(argv[2]);
  else if (argc == 3 && strcmp(argv[1], "status") == 0) exit_status(argv[2]);
#endif
  else return 2;
  printf("realtime contract: %d failures\n", failures);
  return failures ? 1 : 0;
}
