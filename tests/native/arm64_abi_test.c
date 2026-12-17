// An arm64-v8a Android .so (NDK, API 29, -fstack-protector-all) that checks
// the parts of the arm64 bridge where the guest ABI differs from the host's
// (docs/arm64.md, ADR 0047). Loaded by arm64_elf_test, which calls
// gesher_selftest() through a host_entry stub and gesher_perf_kernel() for the
// overhead measurement.
//
//  - ELF TLS (__thread through TLSDESC) in the main and in new threads, and the
//    stack protector (its guard is a TLS slot, [TPIDR_EL0 + 40]);
//  - setjmp/longjmp (guest code in the translator);
//  - struct stat and struct epoll_event (layouts differ from x86-64);
//  - syscall(2) with arm64 numbers; getauxval(AT_HWCAP);
//  - C11 atomics from four threads (LL/SC through the exclusive monitor);
//  - va_list: the guest's own variadic wrappers around vsnprintf (AAPCS64
//    va_list converted to System V), with more than six integer arguments;
//  - calls of host functions whose arguments or results are more than
//    scalars in the low half of a register: a binary128 long double, a
//    struct returned in two registers or through x8, a small struct by
//    value, and printf-like functions called directly with more variable
//    arguments than one register bank holds;
//  - a host function pointer from dlsym called directly by guest code;
//  - code the guest writes and makes PROT_EXEC itself, in an anonymous mapping
//    and over a libc string (Facebook's force_dlopen);
//  - code moved over code that already ran (mremap, MREMAP_FIXED);
//  - code rewritten after it ran (an in-place hook, IC IVAU), also while
//    another thread spins in it, and in code only another thread translated;
//    IC IALLU is SIGILL (GESHER_ARM64_ABI_CRASH);
//  - a writable, executable mapping moved by mremap; a function another
//    thread rewrites version after version while several threads call it;
//    a call of unmapped code is SIGSEGV (GESHER_ARM64_ABI_CRASH).

#include <android/log.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <malloc.h>
#include <math.h>
#include <netdb.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include "arm64_fpcr_contracts.h"
#include "arm64_fpsr_contracts.h"
#include "bionic_setjmp_contracts.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#include <wchar.h>

#include "arm64_perf_kernel.h"

static int failures;
extern int Arm64SetjmpRegisters(void);

static void check(const char* what, int ok) {
  printf("  %-56s %s\n", what, ok ? "ok" : "FAIL");
  fflush(stdout);
  if (!ok) ++failures;
}

// --- TLS ------------------------------------------------------------------------
static __thread int tl_value = 5;
static __thread char tl_buf[64] = "initial";

static int tls_has_current_thread(void) {
  uintptr_t* slots;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(slots));
  return slots[1] != 0 && slots[1] == (uintptr_t)pthread_self();
}

static void* tls_thread(void* arg) {
  int ok = tls_has_current_thread() && tl_value == 5 && strcmp(tl_buf, "initial") == 0;
  tl_value = (int)(intptr_t)arg;
  strcpy(tl_buf, "thread");
  ok = ok && tl_value == (int)(intptr_t)arg;
  return (void*)(intptr_t)ok;
}

static void test_tls(void) {
  check("TLS_SLOT_THREAD_ID matches pthread_self", tls_has_current_thread());
  check("__thread initial value", tl_value == 5 && strcmp(tl_buf, "initial") == 0);
  tl_value = 99;
  pthread_t t[3];
  for (int i = 0; i < 3; ++i) pthread_create(&t[i], NULL, tls_thread, (void*)(intptr_t)(i + 10));
  int ok = 1;
  for (int i = 0; i < 3; ++i) {
    void* r = NULL;
    pthread_join(t[i], &r);
    ok = ok && r == (void*)1;
  }
  check("__thread is per thread (3 threads)", ok);
  check("__thread survives other threads", tl_value == 99 && strcmp(tl_buf, "initial") == 0);
}

// --- setjmp / longjmp -------------------------------------------------------------
static jmp_buf g_jmp;
static int g_depth;

static void __attribute__((noinline)) jump_from_depth(int n) {
  char pad[100];
  snprintf(pad, sizeof(pad), "%d", n);
  g_depth = n;
  if (n == 0) longjmp(g_jmp, 7);
  jump_from_depth(n - 1);
}

static void test_setjmp(void) {
  volatile int local = 1;
  int r = setjmp(g_jmp);
  if (r == 0) {
    local = 2;
    jump_from_depth(5);
    check("longjmp returned to setjmp", 0);
    return;
  }
  check("setjmp returns longjmp's value (7)", r == 7);
  check("locals survive longjmp", local == 2 && g_depth == 0);
  sigjmp_buf sj;
  int s = sigsetjmp(sj, 1);
  if (s == 0) siglongjmp(sj, 0);
  check("siglongjmp(env, 0) makes sigsetjmp return 1", s == 1);
}

// --- stat, epoll --------------------------------------------------------------------
static void test_stat_epoll(const char* dir) {
  char path[512];
  snprintf(path, sizeof(path), "%s/arm64_abi_test.tmp", dir);
  FILE* f = fopen(path, "wb");
  char data[1234];
  memset(data, 'x', sizeof(data));
  if (f) {
    fwrite(data, 1, sizeof(data), f);
    fclose(f);
  }
  struct stat st;
  memset(&st, 0xAB, sizeof(st));
  int r = stat(path, &st);
  check("stat: st_size, S_ISREG (arm64 struct stat)",
        r == 0 && st.st_size == 1234 && S_ISREG(st.st_mode) && st.st_nlink >= 1);
  int fd = open(path, O_RDONLY);
  struct stat fst;
  memset(&fst, 0, sizeof(fst));
  check("fstat agrees with stat",
        fd >= 0 && fstat(fd, &fst) == 0 && fst.st_size == 1234 && fst.st_mode == st.st_mode);
  struct stat lst;
  check("lstat", lstat(path, &lst) == 0 && lst.st_size == 1234);
  struct stat ast;
  check("fstatat", fstatat(AT_FDCWD, path, &ast, 0) == 0 && ast.st_size == 1234);
  if (fd >= 0) close(fd);
  unlink(path);

  int p[2];
  int ep = epoll_create1(0);
  int ok = ep >= 0 && pipe(p) == 0;
  if (ok) {
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u64 = 0x1122334455667788ull;
    ok = epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) == 0;
    ok = ok && write(p[1], "!", 1) == 1;
    struct epoll_event out[4];
    memset(out, 0, sizeof(out));
    int n = ok ? epoll_wait(ep, out, 4, 1000) : -1;
    ok = ok && n == 1 && (out[0].events & EPOLLIN) && out[0].data.u64 == 0x1122334455667788ull;
    close(p[0]);
    close(p[1]);
  }
  check("epoll_ctl / epoll_wait (arm64 struct epoll_event)", ok);
  if (ep >= 0) close(ep);
}

// --- syscall, getauxval ---------------------------------------------------------------
static long raw_svc2(long nr, long a0, long a1) {
  register long x8 __asm__("x8") = nr;
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
  return x0;
}

static long raw6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  register long x8 __asm__("x8") = nr;
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  register long x2 __asm__("x2") = a2;
  register long x3 __asm__("x3") = a3;
  register long x4 __asm__("x4") = a4;
  register long x5 __asm__("x5") = a5;
  __asm__ volatile("svc #0" : "+r"(x0)
                   : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                   : "memory");
  return x0;
}

#include "raw_file_syscall_contract.inc"

// A direct tgkill can re-enter this same guest through a signal callback.
// Its stack must not overlap the interrupted frame. When the handler jumps
// out, returning to the host must not resume the abandoned syscall.
static sigjmp_buf signal_return;
static volatile sig_atomic_t signal_stage;
static uintptr_t interrupted_sp;

static void nested_signal(int sig) {
  uintptr_t sp;
  __asm__ volatile("mov %0, sp" : "=r"(sp));
  if (sig != SIGUSR1 || sp >= interrupted_sp) return;
  if (++signal_stage == 2) siglongjmp(signal_return, 1);
}

static void test_signal_return(void) {
  struct sigaction act = {.sa_handler = nested_signal}, previous;
  if (sigaction(SIGUSR1, &act, &previous) != 0) {
    check("install nested signal handler", 0);
    return;
  }
  signal_stage = 0;
  const int pid = getpid(), tid = gettid();
  __asm__ volatile("mov %0, sp" : "=r"(interrupted_sp));
  raw6(SYS_tgkill, pid, tid, SIGUSR1, 0, 0, 0);
  check("raw signal runs below interrupted frame", signal_stage == 1);
  if (sigsetjmp(signal_return, 1) == 0) {
    raw6(SYS_tgkill, pid, tid, SIGUSR1, 0, 0, 0);
    check("abandoned signal syscall must not resume", 0);
  } else {
    check("signal jumped to interrupted guest exactly once", signal_stage == 2);
  }
  sigaction(SIGUSR1, &previous, NULL);
}

static void test_syscall_auxv(void) {
  check("main thread gettid() == getpid()", gettid() == getpid());
  check("syscall(SYS_gettid) == gettid()", syscall(SYS_gettid) == gettid());
  int word = 0;
  check("syscall(SYS_futex, FUTEX_WAKE) == 0", syscall(SYS_futex, &word, 1 /* WAKE */, 1) == 0);
  errno = 0;
  check("syscall of an unknown number fails with ENOSYS",
        syscall(4000) == -1 && errno == ENOSYS);
  static unsigned char alt_stack_buf[16384];
  stack_t old_ss, prev_ss, cur_ss, new_ss;
  memset(&old_ss, 0, sizeof(old_ss));
  memset(&prev_ss, 0, sizeof(prev_ss));
  memset(&cur_ss, 0, sizeof(cur_ss));
  memset(&new_ss, 0, sizeof(new_ss));
  new_ss.ss_sp = alt_stack_buf;
  new_ss.ss_flags = 0;
  new_ss.ss_size = sizeof(alt_stack_buf);
  check("raw svc SYS_sigaltstack queries initial stack",
        raw_svc2(SYS_sigaltstack, 0, (long)&old_ss) == 0 && (old_ss.ss_flags & SS_DISABLE) != 0);
  check("raw svc SYS_sigaltstack installs alternate stack",
        raw_svc2(SYS_sigaltstack, (long)&new_ss, (long)&prev_ss) == 0 &&
            prev_ss.ss_sp == old_ss.ss_sp && prev_ss.ss_flags == old_ss.ss_flags);
  check("syscall(SYS_sigaltstack) observes installed stack",
        syscall(SYS_sigaltstack, NULL, &cur_ss) == 0 && cur_ss.ss_sp == alt_stack_buf &&
            cur_ss.ss_flags == 0 && cur_ss.ss_size == sizeof(alt_stack_buf));
  check("raw svc SYS_sigaltstack restores previous stack",
        raw_svc2(SYS_sigaltstack, (long)&old_ss, 0) == 0);
  unsigned long hw = getauxval(AT_HWCAP);
  check("getauxval(AT_HWCAP): FP, ASIMD; no LSE atomics",
        (hw & 3) == 3 && (hw & (1ul << 8)) == 0);
  // HWCAP_CPUID: EL0 reads of the ID registers are emulated as Linux does
  // (Documentation/arch/arm64/cpu-feature-registers.rst), with the values the
  // hwcaps describe.
  check("getauxval(AT_HWCAP): CPUID", (hw & (1ul << 11)) != 0);
  unsigned long pfr0, isar0, mpidr, isar1;
  __asm__ volatile("mrs %0, ID_AA64PFR0_EL1" : "=r"(pfr0));
  __asm__ volatile("mrs %0, ID_AA64ISAR0_EL1" : "=r"(isar0));
  __asm__ volatile("mrs %0, ID_AA64ISAR1_EL1" : "=r"(isar1));
  __asm__ volatile("mrs %0, MPIDR_EL1" : "=r"(mpidr));
  check("MRS ID_AA64PFR0_EL1: EL0/EL1 AArch64, FP and AdvSIMD implemented", pfr0 == 0x11);
  check("MRS ID_AA64ISAR0_EL1: AES+PMULL, SHA1, SHA2, CRC32; no atomics", isar0 == 0x11120);
  check("MRS ID_AA64ISAR1_EL1: no feature beyond the hwcaps", isar1 == 0);
  check("MRS MPIDR_EL1: the kernel's safe value", mpidr == 0x80000000ul);
}

// --- vDSO ------------------------------------------------------------------------------
// linux-vdso.so.1 as arm64 code finds it: AT_SYSINFO_EHDR, its dynamic section,
// the SysV hash and the LINUX_2.6.39 version. Code also copies its functions
// and runs the copies (Appdome's loader, #683).
struct vdso_image {
  uintptr_t bias;
  const Elf64_Sym* symtab;
  const char* strtab;
  const uint32_t* hash;
  const Elf64_Half* versym;
  const Elf64_Verdef* verdef;
};

static int vdso_open(struct vdso_image* v, const unsigned char* base) {
  memset(v, 0, sizeof(*v));
  const Elf64_Ehdr* eh = (const Elf64_Ehdr*)base;
  if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_type != ET_DYN ||
      eh->e_machine != EM_AARCH64) {
    return 0;
  }
  const Elf64_Phdr* ph = (const Elf64_Phdr*)(base + eh->e_phoff);
  const Elf64_Dyn* dyn = NULL;
  int loads = 0;
  for (int i = 0; i < eh->e_phnum; ++i) {
    if (ph[i].p_type == PT_LOAD && loads++ == 0) v->bias = (uintptr_t)base - ph[i].p_vaddr;
    if (ph[i].p_type == PT_DYNAMIC) dyn = (const Elf64_Dyn*)(base + ph[i].p_offset);
  }
  if (loads != 1 || dyn == NULL) return 0;
  for (; dyn->d_tag != DT_NULL; ++dyn) {
    const uintptr_t p = v->bias + dyn->d_un.d_ptr;
    if (dyn->d_tag == DT_HASH) v->hash = (const uint32_t*)p;
    if (dyn->d_tag == DT_SYMTAB) v->symtab = (const Elf64_Sym*)p;
    if (dyn->d_tag == DT_STRTAB) v->strtab = (const char*)p;
    if (dyn->d_tag == DT_VERSYM) v->versym = (const Elf64_Half*)p;
    if (dyn->d_tag == DT_VERDEF) v->verdef = (const Elf64_Verdef*)p;
  }
  return v->hash && v->symtab && v->strtab && v->versym && v->verdef;
}

static unsigned long vdso_elf_hash(const char* name) {
  unsigned long h = 0;
  for (const unsigned char* p = (const unsigned char*)name; *p; ++p) {
    h = (h << 4) + *p;
    unsigned long g = h & 0xf0000000ul;
    if (g) h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

// The symbol `name` at version `version`, as bionic's linker looks it up.
static const Elf64_Sym* vdso_symbol(const struct vdso_image* v, const char* name,
                                    const char* version) {
  const uint32_t nbucket = v->hash[0];
  const uint32_t* bucket = &v->hash[2];
  const uint32_t* chain = &v->hash[2 + nbucket];
  for (uint32_t i = bucket[vdso_elf_hash(name) % nbucket]; i != STN_UNDEF; i = chain[i]) {
    const Elf64_Sym* sym = &v->symtab[i];
    if (strcmp(v->strtab + sym->st_name, name) != 0 || sym->st_shndx == SHN_UNDEF) continue;
    const Elf64_Verdef* def = v->verdef;
    for (;;) {
      if ((def->vd_flags & VER_FLG_BASE) == 0 && def->vd_ndx == (v->versym[i] & 0x7fff)) {
        const Elf64_Verdaux* aux = (const Elf64_Verdaux*)((const char*)def + def->vd_aux);
        if (strcmp(v->strtab + aux->vda_name, version) == 0) return sym;
      }
      if (def->vd_next == 0) break;
      def = (const Elf64_Verdef*)((const char*)def + def->vd_next);
    }
  }
  return NULL;
}

static long timespec_ms(const struct timespec* a, const struct timespec* b) {
  return (b->tv_sec - a->tv_sec) * 1000 + (b->tv_nsec - a->tv_nsec) / 1000000;
}

static void test_vdso(void) {
  const unsigned char* base = (const unsigned char*)getauxval(AT_SYSINFO_EHDR);
  struct vdso_image v;
  check("getauxval(AT_SYSINFO_EHDR): an arm64 ET_DYN image", base != NULL && vdso_open(&v, base));
  if (base == NULL || !vdso_open(&v, base)) return;
  typedef int (*clock_fn)(clockid_t, struct timespec*);
  typedef int (*gtod_fn)(struct timeval*, void*);
  const Elf64_Sym* cg = vdso_symbol(&v, "__kernel_clock_gettime", "LINUX_2.6.39");
  const Elf64_Sym* gr = vdso_symbol(&v, "__kernel_clock_getres", "LINUX_2.6.39");
  const Elf64_Sym* gt = vdso_symbol(&v, "__kernel_gettimeofday", "LINUX_2.6.39");
  const Elf64_Sym* sr = vdso_symbol(&v, "__kernel_rt_sigreturn", "LINUX_2.6.39");
  check("vDSO exports arm64 Linux's four symbols at LINUX_2.6.39",
        cg && gr && gt && sr && vdso_symbol(&v, "__kernel_clock_gettime", "LINUX_2.6") == NULL);
  if (!cg || !gr || !gt) return;
  clock_fn clock_gettime_v = (clock_fn)(v.bias + cg->st_value);
  struct timespec before, got, after;
  clock_gettime(CLOCK_MONOTONIC, &before);
  int rc = clock_gettime_v(CLOCK_MONOTONIC, &got);
  clock_gettime(CLOCK_MONOTONIC, &after);
  check("__kernel_clock_gettime(CLOCK_MONOTONIC) reads the clock",
        rc == 0 && timespec_ms(&before, &got) >= 0 && timespec_ms(&got, &after) >= 0);
  check("__kernel_clock_gettime of an unknown clock is -EINVAL",
        clock_gettime_v((clockid_t)1000, &got) == -EINVAL);
  struct timespec res = {0, 0};
  check("__kernel_clock_getres(CLOCK_MONOTONIC)",
        ((clock_fn)(v.bias + gr->st_value))(CLOCK_MONOTONIC, &res) == 0 &&
            res.tv_sec == 0 && res.tv_nsec > 0);
  struct timeval tv;
  time_t now = time(NULL);
  check("__kernel_gettimeofday agrees with time()",
        ((gtod_fn)(v.bias + gt->st_value))(&tv, NULL) == 0 && tv.tv_sec >= now - 1 &&
            tv.tv_sec <= now + 2);

  // A copy of the function runs where it was copied to.
  unsigned char* page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  int copied = page != MAP_FAILED && cg->st_size > 0 && cg->st_size <= 4096;
  if (copied) {
    memcpy(page, (const void*)(v.bias + cg->st_value), cg->st_size);
    copied = mprotect(page, 4096, PROT_READ | PROT_EXEC) == 0;
    __builtin___clear_cache((char*)page, (char*)page + cg->st_size);
  }
  check("a copy of __kernel_clock_gettime runs",
        copied && ((clock_fn)page)(CLOCK_REALTIME, &got) == 0 && got.tv_sec >= now - 1);
  if (page != MAP_FAILED) munmap(page, 4096);

  // /proc/self/auxv and /proc/self/maps say the same.
  int fd = open("/proc/self/auxv", O_RDONLY);
  uint64_t pair[2], sysinfo = 0, hwcap = 0;
  while (fd >= 0 && read(fd, pair, sizeof(pair)) == (ssize_t)sizeof(pair) && pair[0] != AT_NULL) {
    if (pair[0] == AT_SYSINFO_EHDR) sysinfo = pair[1];
    if (pair[0] == AT_HWCAP) hwcap = pair[1];
  }
  if (fd >= 0) close(fd);
  check("/proc/self/auxv: AT_SYSINFO_EHDR and getauxval's AT_HWCAP",
        sysinfo == (uint64_t)(uintptr_t)base && hwcap == getauxval(AT_HWCAP));
  FILE* maps = fopen("/proc/self/maps", "r");
  char line[512];
  int named = 0;
  while (maps != NULL && fgets(line, sizeof(line), maps) != NULL) {
    unsigned long start = strtoul(line, NULL, 16);
    if (start == (unsigned long)(uintptr_t)base && strstr(line, "[vdso]") != NULL) named = 1;
  }
  if (maps != NULL) fclose(maps);
  check("/proc/self/maps names the vDSO [vdso]", named);
}

// --- libc.so and the debug map ----------------------------------------------------------
// The way code on a device finds libc's functions without dlsym (Appdome's
// loader, #683): AT_PHDR from /proc/self/auxv, the program's PT_DYNAMIC,
// DT_DEBUG's r_debug, the link_map list, libc's dynamic section (addresses
// relative to its base) and its SysV hash. Then an inline hook on a function
// found there takes effect for ordinary calls and dlsym's pointer.
struct libc_r_debug {
  int r_version;
  struct link_map* r_map;
  uintptr_t r_brk;
  int r_state;
  uintptr_t r_ldbase;
};

static uint64_t auxv_value(uint64_t type) {
  int fd = open("/proc/self/auxv", O_RDONLY);
  uint64_t pair[2], value = 0;
  while (fd >= 0 && read(fd, pair, sizeof(pair)) == (ssize_t)sizeof(pair) && pair[0] != AT_NULL) {
    if (pair[0] == type) value = pair[1];
  }
  if (fd >= 0) close(fd);
  return value;
}

static const Elf64_Sym* libc_symbol(const struct link_map* m, const char* name) {
  const uint32_t* hash = NULL;
  const Elf64_Sym* symtab = NULL;
  const char* strtab = NULL;
  for (const Elf64_Dyn* d = m->l_ld; d->d_tag != DT_NULL; ++d) {
    if (d->d_tag == DT_HASH) hash = (const uint32_t*)(m->l_addr + d->d_un.d_ptr);
    if (d->d_tag == DT_SYMTAB) symtab = (const Elf64_Sym*)(m->l_addr + d->d_un.d_ptr);
    if (d->d_tag == DT_STRTAB) strtab = (const char*)(m->l_addr + d->d_un.d_ptr);
  }
  if (hash == NULL || symtab == NULL || strtab == NULL) return NULL;
  const uint32_t nbucket = hash[0];
  const uint32_t* chain = &hash[2 + nbucket];
  for (uint32_t i = hash[2 + vdso_elf_hash(name) % nbucket]; i != STN_UNDEF; i = chain[i]) {
    if (strcmp(strtab + symtab[i].st_name, name) == 0 && symtab[i].st_shndx != SHN_UNDEF) {
      return &symtab[i];
    }
  }
  return NULL;
}

static pid_t hooked_getpid(void) { return -4242; }  // no process has it

static void test_libc_image(void) {
  const Elf64_Phdr* phdr = (const Elf64_Phdr*)(uintptr_t)auxv_value(AT_PHDR);
  const uint64_t phnum = auxv_value(AT_PHNUM);
  check("/proc/self/auxv: AT_PHDR, AT_PHENT and AT_PHNUM",
        phdr != NULL && phnum > 0 && auxv_value(AT_PHENT) == sizeof(Elf64_Phdr));
  if (phdr == NULL) return;
  check("getauxval(AT_PHDR/AT_PHENT/AT_PHNUM) agrees with /proc/self/auxv",
        getauxval(AT_PHDR) == (unsigned long)(uintptr_t)phdr && getauxval(AT_PHNUM) == phnum &&
            getauxval(AT_PHENT) == sizeof(Elf64_Phdr));
  uintptr_t bias = 0;
  const Elf64_Dyn* dynamic = NULL;
  for (uint64_t i = 0; i < phnum; ++i) {
    if (phdr[i].p_type == PT_PHDR) bias = (uintptr_t)phdr - phdr[i].p_vaddr;
  }
  for (uint64_t i = 0; i < phnum; ++i) {
    if (phdr[i].p_type == PT_DYNAMIC) dynamic = (const Elf64_Dyn*)(bias + phdr[i].p_vaddr);
  }
  const struct libc_r_debug* r = NULL;
  for (const Elf64_Dyn* d = dynamic; d != NULL && d->d_tag != DT_NULL; ++d) {
    if (d->d_tag == DT_DEBUG) r = (const struct libc_r_debug*)d->d_un.d_ptr;
  }
  check("the program's DT_DEBUG gives r_debug", r != NULL && r->r_version == 1 && r->r_state == 0);
  if (r == NULL) return;
  Dl_info self;
  int have_self = dladdr((void*)&test_libc_image, &self);
  const struct link_map* libc = NULL;
  int listed_self = 0, program_first = 0;
  Dl_info program;
  program_first = r->r_map != NULL && dladdr(r->r_map->l_ld, &program) &&
                  program.dli_fbase == (void*)bias;
  for (const struct link_map* m = r->r_map; m != NULL; m = m->l_next) {
    const char* slash = strrchr(m->l_name, '/');
    if (slash != NULL && strcmp(slash, "/libc.so") == 0) libc = m;
    if (have_self && strcmp(m->l_name, self.dli_fname) == 0) listed_self = 1;
  }
  check("r_map lists the program first, libc.so and this library",
        program_first && libc != NULL && listed_self);
  if (libc == NULL) return;
  Dl_info info;
  check("dladdr of libc's dynamic section: libc.so at its ELF header",
        dladdr(libc->l_ld, &info) && strcmp(info.dli_fname, libc->l_name) == 0 &&
            info.dli_fbase == (void*)libc->l_addr &&
            memcmp((const void*)libc->l_addr, ELFMAG, SELFMAG) == 0);
  const Elf64_Sym* sym = libc_symbol(libc, "getpid");
  void* entry = sym != NULL ? (void*)(libc->l_addr + sym->st_value) : NULL;
  check("libc.so's hash finds getpid; dlsym and this library's import give the same entry",
        entry != NULL && dlsym(RTLD_DEFAULT, "getpid") == entry && (void*)&getpid == entry);
  if (entry == NULL) return;
  check("libc.so exports functions only: __fe_dfl_env is data",
        libc_symbol(libc, "__fe_dfl_env") == NULL && libc_symbol(libc, "__gesher_fork") == NULL);
  check("dladdr names libc.so's getpid",
        dladdr(entry, &info) && info.dli_sname != NULL && strcmp(info.dli_sname, "getpid") == 0 &&
            strcmp(info.dli_fname, "/apex/com.android.runtime/lib64/bionic/libc.so") == 0);
  FILE* maps = fopen("/proc/self/maps", "r");
  char line[512];
  int named = 0;
  while (maps != NULL && fgets(line, sizeof(line), maps) != NULL) {
    unsigned long start = 0, end = 0;
    if (sscanf(line, "%lx-%lx", &start, &end) == 2 && (uintptr_t)entry >= start &&
        (uintptr_t)entry < end && line[strcspn(line, " ") + 1] == 'r' &&
        strstr(line, "/apex/com.android.runtime/lib64/bionic/libc.so") != NULL) {
      named = 1;
    }
  }
  if (maps != NULL) fclose(maps);
  check("/proc/self/maps: libc.so's code under its path", named);

  // An inline hook, as a hooking library writes one: the first 16 bytes
  // become a branch to the replacement, then the original comes back.
  const pid_t pid = getpid();
  long page = sysconf(_SC_PAGESIZE);
  uintptr_t first = (uintptr_t)entry & ~(uintptr_t)(page - 1);
  uint8_t saved[16];
  memcpy(saved, entry, sizeof(saved));
  int ok = mprotect((void*)first, page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
  if (ok) {
    uint32_t hook[4] = {0x58000050, 0xd61f0200, 0, 0};  // ldr x16, #8; br x16; .quad
    uint64_t target = (uint64_t)(uintptr_t)&hooked_getpid;
    memcpy(&hook[2], &target, sizeof(target));
    memcpy(entry, hook, sizeof(hook));
    __builtin___clear_cache((char*)entry, (char*)entry + 16);
  }
  pid_t (*by_dlsym)(void) = (pid_t(*)(void))dlsym(RTLD_DEFAULT, "getpid");
  check("an inline hook on libc.so's getpid takes calls and dlsym's pointer",
        ok && getpid() == -4242 && by_dlsym() == -4242);
  if (ok) {
    memcpy(entry, saved, sizeof(saved));
    __builtin___clear_cache((char*)entry, (char*)entry + 16);
    ok = mprotect((void*)first, page, PROT_READ | PROT_EXEC) == 0;
  }
  check("the restored getpid is the real one again", ok && getpid() == pid && pid > 0);
}

#include "raw_descriptor_syscall_contract.inc"

// --- atomics ---------------------------------------------------------------------------
static atomic_int g_counter;
static atomic_llong g_counter64;

static void* atomic_thread(void* arg) {
  (void)arg;
  for (int i = 0; i < 100000; ++i) {
    atomic_fetch_add(&g_counter, 1);
    atomic_fetch_add_explicit(&g_counter64, 2, memory_order_relaxed);
  }
  return NULL;
}

static void test_atomics(void) {
  pthread_t t[4];
  for (int i = 0; i < 4; ++i) pthread_create(&t[i], NULL, atomic_thread, NULL);
  for (int i = 0; i < 4; ++i) pthread_join(t[i], NULL);
  check("atomic_fetch_add from 4 threads", atomic_load(&g_counter) == 400000 &&
                                               atomic_load(&g_counter64) == 800000);
  int expected = 400000;
  check("atomic_compare_exchange_strong",
        atomic_compare_exchange_strong(&g_counter, &expected, 1) && atomic_load(&g_counter) == 1);
}

// --- LSE atomics ---------------------------------------------------------------------------
// AT_HWCAP offers no HWCAP_ATOMICS, but code built for ARMv8.1+ (Appdome's
// loader, #683) runs LSE instructions without asking; the translator
// emulates them as host atomics.
#define LSE_RMW(name, insn, type, w)                                                \
  static type name(type* p, type v) {                                               \
    type old;                                                                       \
    __asm__ volatile(".arch_extension lse\n" insn " %" w "[v], %" w "[old], [%[p]]" \
                     : [old] "=&r"(old) : [v] "r"(v), [p] "r"(p) : "memory");       \
    return old;                                                                     \
  }
LSE_RMW(lse_ldaddal_w, "ldaddal", uint32_t, "w")
LSE_RMW(lse_ldadd_x, "ldadd", uint64_t, "x")
LSE_RMW(lse_ldclrb, "ldclrb", uint8_t, "w")
LSE_RMW(lse_ldeorh, "ldeorh", uint16_t, "w")
LSE_RMW(lse_ldseta_w, "ldseta", uint32_t, "w")
LSE_RMW(lse_ldsmaxb, "ldsmaxb", uint8_t, "w")
LSE_RMW(lse_ldsminlh, "ldsminlh", uint16_t, "w")
LSE_RMW(lse_ldumax_w, "ldumax", uint32_t, "w")
LSE_RMW(lse_ldumin_x, "ldumin", uint64_t, "x")
LSE_RMW(lse_swpal_x, "swpal", uint64_t, "x")

static void lse_stadd_w(uint32_t* p, uint32_t v) {
  __asm__ volatile(".arch_extension lse\nstadd %w[v], [%[p]]" : : [v] "r"(v), [p] "r"(p) : "memory");
}
static uint32_t lse_casal_w(uint32_t* p, uint32_t expected, uint32_t value) {
  __asm__ volatile(".arch_extension lse\ncasal %w[e], %w[v], [%[p]]"
                   : [e] "+r"(expected) : [v] "r"(value), [p] "r"(p) : "memory");
  return expected;
}
static uint8_t lse_casb(uint8_t* p, uint8_t expected, uint8_t value) {
  uint32_t e = expected;
  __asm__ volatile(".arch_extension lse\ncasb %w[e], %w[v], [%[p]]"
                   : [e] "+r"(e) : [v] "r"((uint32_t)value), [p] "r"(p) : "memory");
  return (uint8_t)e;
}
// CASPAL X: {x0, x1} expected (the values read come back), {x2, x3} new.
static void lse_caspal_x(uint64_t* p, uint64_t* e0, uint64_t* e1, uint64_t v0, uint64_t v1) {
  register uint64_t x0 __asm__("x0") = *e0;
  register uint64_t x1 __asm__("x1") = *e1;
  register uint64_t x2 __asm__("x2") = v0;
  register uint64_t x3 __asm__("x3") = v1;
  __asm__ volatile(".arch_extension lse\ncaspal x0, x1, x2, x3, [%[p]]"
                   : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), [p] "r"(p) : "memory");
  *e0 = x0;
  *e1 = x1;
}
static uint32_t lse_ldapr_w(uint32_t* p) {
  uint32_t v;
  __asm__ volatile(".arch_extension rcpc\nldapr %w[v], [%[p]]" : [v] "=r"(v) : [p] "r"(p) : "memory");
  return v;
}

// LDADD W with Rs == Rt (Appdome's `ldadd w0, w0, [x1]`): the old value
// replaces the operand.
static uint32_t lse_ldadd_w_same(uint32_t* p, uint32_t v) {
  __asm__ volatile(".arch_extension lse\nldadd %w[v], %w[v], [%[p]]" : [v] "+r"(v) : [p] "r"(p) : "memory");
  return v;
}
// A W-sized result clears bits 63:32 of Xt: Xt holds all ones before.
static uint64_t lse_ldsmax_w_x(uint32_t* p, uint32_t v) {
  uint64_t old = ~0ull;
  __asm__ volatile(".arch_extension lse\nldsmax %w[v], %w[old], [%[p]]"
                   : [old] "+r"(old) : [v] "r"(v), [p] "r"(p) : "memory");
  return old;
}
static uint64_t lse_cas_x(uint64_t* p, uint64_t expected, uint64_t value) {
  __asm__ volatile(".arch_extension lse\ncas %[e], %[v], [%[p]]"
                   : [e] "+r"(expected) : [v] "r"(value), [p] "r"(p) : "memory");
  return expected;
}
// CASP W: {w4, w5} expected (the words read come back), {w6, w7} new.
static void lse_casp_w(uint32_t* p, uint32_t* e0, uint32_t* e1, uint32_t v0, uint32_t v1) {
  register uint64_t x4 __asm__("x4") = *e0;
  register uint64_t x5 __asm__("x5") = *e1;
  register uint64_t x6 __asm__("x6") = v0;
  register uint64_t x7 __asm__("x7") = v1;
  __asm__ volatile(".arch_extension lse\ncasp w4, w5, w6, w7, [%[p]]"
                   : "+r"(x4), "+r"(x5) : "r"(x6), "r"(x7), [p] "r"(p) : "memory");
  *e0 = (uint32_t)x4;
  *e1 = (uint32_t)x5;
}
static uint64_t lse_ldaprb_x(uint8_t* p) {
  uint64_t v = ~0ull;
  __asm__ volatile(".arch_extension rcpc\nldaprb %w[v], [%[p]]" : [v] "+r"(v) : [p] "r"(p) : "memory");
  return v;
}

static uint32_t g_lse_counter;
static void* lse_adder(void* arg) {
  for (int i = 0; i < 50000; ++i) {
    if (arg != NULL) {
      lse_ldaddal_w(&g_lse_counter, 1);
    } else {
      __atomic_fetch_add(&g_lse_counter, 1, __ATOMIC_SEQ_CST);  // LL/SC (no HWCAP_ATOMICS)
    }
  }
  return NULL;
}

static void test_lse_atomics(void) {
  uint32_t w = 40;
  uint64_t xv = 1;
  check("LDADDAL W returns the old value and adds", lse_ldaddal_w(&w, 2) == 40 && w == 42);
  check("LDADD X wraps at 64 bits", lse_ldadd_x(&xv, ~0ull) == 1 && xv == 0);
  uint8_t b = 0xff;
  check("LDCLRB clears bits", lse_ldclrb(&b, 0x0f) == 0xff && b == 0xf0);
  uint16_t h = 0x00ff;
  check("LDEORH flips bits", lse_ldeorh(&h, 0xffff) == 0x00ff && h == 0xff00);
  w = 0x10;
  check("LDSETA W sets bits", lse_ldseta_w(&w, 0x01) == 0x10 && w == 0x11);
  b = (uint8_t)-5;
  check("LDSMAXB compares bytes as signed", lse_ldsmaxb(&b, 3) == (uint8_t)-5 && b == 3);
  h = 7;
  check("LDSMINLH compares halves as signed",
        lse_ldsminlh(&h, (uint16_t)-2) == 7 && h == (uint16_t)-2);
  w = 0x80000000u;
  check("LDUMAX W compares as unsigned", lse_ldumax_w(&w, 5) == 0x80000000u && w == 0x80000000u);
  xv = 9;
  check("LDUMIN X keeps the smaller", lse_ldumin_x(&xv, 4) == 9 && xv == 4);
  xv = 0x1122334455667788ull;
  check("SWPAL X exchanges", lse_swpal_x(&xv, 7) == 0x1122334455667788ull && xv == 7);
  w = 1;
  lse_stadd_w(&w, 2);
  check("STADD (Rt = XZR) stores", w == 3);
  w = 5;
  check("CASAL W replaces a matching value", lse_casal_w(&w, 5, 6) == 5 && w == 6);
  check("CASAL W returns a mismatching value unchanged", lse_casal_w(&w, 5, 9) == 6 && w == 6);
  b = 0x80;
  check("CASB compares bytes", lse_casb(&b, 0x80, 0x01) == 0x80 && b == 0x01);
  _Alignas(16) uint64_t pair[2] = {10, 20};
  uint64_t e0 = 10, e1 = 20;
  lse_caspal_x(pair, &e0, &e1, 30, 40);
  int casp_ok = e0 == 10 && e1 == 20 && pair[0] == 30 && pair[1] == 40;
  e0 = 10;
  e1 = 20;
  lse_caspal_x(pair, &e0, &e1, 50, 60);
  check("CASPAL X pair: replaces a match, returns a mismatch",
        casp_ok && e0 == 30 && e1 == 40 && pair[0] == 30 && pair[1] == 40);
  w = 77;
  check("LDAPR W loads", lse_ldapr_w(&w) == 77);
  w = 10;
  check("LDADD W with Rs == Rt returns the old value", lse_ldadd_w_same(&w, 5) == 10 && w == 15);
  w = (uint32_t)-7;
  check("LDSMAX W compares as signed and clears Xt's upper half",
        lse_ldsmax_w_x(&w, (uint32_t)-3) == (uint32_t)-7 && w == (uint32_t)-3);
  xv = 0x8000000000000001ull;
  check("CAS X replaces a matching value",
        lse_cas_x(&xv, 0x8000000000000001ull, 2) == 0x8000000000000001ull && xv == 2);
  _Alignas(8) uint32_t wpair[2] = {1, 2};
  uint32_t we0 = 1, we1 = 2;
  lse_casp_w(wpair, &we0, &we1, 3, 4);
  int caspw_ok = we0 == 1 && we1 == 2 && wpair[0] == 3 && wpair[1] == 4;
  we0 = 4;
  we1 = 3;
  lse_casp_w(wpair, &we0, &we1, 5, 6);
  check("CASP W pair: first register at the lower address",
        caspw_ok && we0 == 3 && we1 == 4 && wpair[0] == 3 && wpair[1] == 4);
  b = 0xab;
  check("LDAPRB zero-extends into Xt", lse_ldaprb_x(&b) == 0xab);

  pthread_t t[4];
  g_lse_counter = 0;
  for (int i = 0; i < 4; ++i) pthread_create(&t[i], NULL, lse_adder, (i & 1) ? (void*)1 : NULL);
  for (int i = 0; i < 4; ++i) pthread_join(t[i], NULL);
  check("LDADDAL and LL/SC increments from 4 threads", g_lse_counter == 200000);
}

// --- pthread mutexes shared with a library's own copy of bionic's mutex code ---------------
// Appdome's loader (#683) locks a mutex with its own copy of bionic's
// NormalMutexLock (state word 0, futex system calls) and passes it to libc's
// pthread_cond_wait; the libc functions must use bionic's layout and futex.
#define FUTEX_WAIT_PRIVATE_OP 128
#define FUTEX_WAKE_PRIVATE_OP 129

static atomic_int* mutex_state(pthread_mutex_t* m) { return (atomic_int*)m; }

// bionic's NormalMutexLock with a timeout per wait: 1 if taken, 0 if not.
static int own_lock(pthread_mutex_t* m, int timeout_ms) {
  atomic_int* s = mutex_state(m);
  int expected = 0;
  if (atomic_compare_exchange_strong(s, &expected, 1)) return 1;
  struct timespec ts = {timeout_ms / 1000, (timeout_ms % 1000) * 1000000L};
  while (atomic_exchange(s, 2) != 0) {
    if (raw6(SYS_futex, (long)s, FUTEX_WAIT_PRIVATE_OP, 2, (long)&ts, 0, 0) == -ETIMEDOUT) return 0;
  }
  return 1;
}
static void own_unlock(pthread_mutex_t* m) {
  if (atomic_exchange(mutex_state(m), 0) == 2) {
    raw6(SYS_futex, (long)mutex_state(m), FUTEX_WAKE_PRIVATE_OP, 1, 0, 0, 0);
  }
}
static long elapsed_ms(const struct timespec* since) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (now.tv_sec - since->tv_sec) * 1000 + (now.tv_nsec - since->tv_nsec) / 1000000;
}

struct cond_case {
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  atomic_int locked, done, finished;
};
static void* own_lock_cond_waiter(void* arg) {
  struct cond_case* k = arg;
  if (!own_lock(&k->mutex, 5000)) return NULL;
  atomic_store(&k->locked, 1);
  while (!atomic_load(&k->done)) pthread_cond_wait(&k->cond, &k->mutex);
  int relocked = (atomic_load(mutex_state(&k->mutex)) & 3) != 0;
  own_unlock(&k->mutex);
  atomic_store(&k->finished, relocked ? 1 : 2);
  return NULL;
}
static void* timed_pthread_lock(void* arg) {
  pthread_mutex_t* m = arg;
  struct timespec start, deadline;
  clock_gettime(CLOCK_MONOTONIC, &start);
  deadline = start;
  deadline.tv_sec += 3;
  int r = pthread_mutex_timedlock_monotonic_np(m, &deadline);
  long ms = elapsed_ms(&start);
  if (r == 0) pthread_mutex_unlock(m);
  return (void*)(intptr_t)(r == 0 && ms < 2000);
}
static void* timed_own_lock(void* arg) {
  pthread_mutex_t* m = arg;
  int taken = own_lock(m, 3000);
  if (taken) own_unlock(m);
  return (void*)(intptr_t)taken;
}

static void test_bionic_mutex_layout(void) {
  pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&m);
  int locked = atomic_load(mutex_state(&m));
  pthread_mutex_unlock(&m);
  check("pthread_mutex_lock: bionic's state word", locked == 1 && atomic_load(mutex_state(&m)) == 0);
  int own = own_lock(&m, 1000);
  check("a mutex its own code locked is busy for trylock", own && pthread_mutex_trylock(&m) == EBUSY);
  if (own) own_unlock(&m);

  pthread_mutex_t r = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
  int* words = (int*)&r;
  pthread_mutex_lock(&r);
  pthread_mutex_lock(&r);
  int twice = words[0] == ((1 << 14) | 4 | 1) && words[1] == gettid();
  pthread_mutex_unlock(&r);
  pthread_mutex_unlock(&r);
  check("recursive mutex: bionic's counter and owner words",
        twice && words[0] == (1 << 14) && words[1] == 0);

  static struct cond_case k = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0};
  pthread_t waiter;
  pthread_create(&waiter, NULL, own_lock_cond_waiter, &k);
  while (!atomic_load(&k.locked)) usleep(1000);
  int got = own_lock(&k.mutex, 3000);
  check("pthread_cond_wait releases a mutex locked by its own code", got);
  atomic_store(&k.done, 1);
  pthread_cond_signal(&k.cond);
  if (got) own_unlock(&k.mutex);
  // pthread_cond_wait's relock has no timeout: a lost wake leaves the waiter
  // blocked, so wait for it with one and fail rather than hang the checks.
  struct timespec since;
  clock_gettime(CLOCK_MONOTONIC, &since);
  while (!atomic_load(&k.finished) && elapsed_ms(&since) < 5000) usleep(1000);
  int finished = atomic_load(&k.finished);
  if (finished) {
    pthread_join(waiter, NULL);
  } else {
    pthread_detach(waiter);
  }
  check("pthread_cond_wait takes that mutex back", finished == 1);

  pthread_mutex_t shared = PTHREAD_MUTEX_INITIALIZER;
  pthread_t t;
  void* ok = NULL;
  own_lock(&shared, 1000);
  pthread_create(&t, NULL, timed_pthread_lock, &shared);
  usleep(200000);
  own_unlock(&shared);
  pthread_join(t, &ok);
  check("a futex system call wakes pthread_mutex_lock", ok != NULL);
  pthread_mutex_lock(&shared);
  pthread_create(&t, NULL, timed_own_lock, &shared);
  usleep(200000);
  pthread_mutex_unlock(&shared);
  ok = NULL;
  pthread_join(t, &ok);
  check("pthread_mutex_unlock wakes a futex system call", ok != NULL);
}

// --- va_list -----------------------------------------------------------------------------
static int __attribute__((noinline)) fmt3(char* buf, size_t n, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int r = vsnprintf(buf, n, fmt, ap);
  va_end(ap);
  return r;
}

static char g_fmt1_buf[256];
// One fixed argument: seven integer arguments remain in registers.
static int __attribute__((noinline)) fmt1(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int r = vsnprintf(g_fmt1_buf, sizeof(g_fmt1_buf), fmt, ap);
  va_end(ap);
  return r;
}

static void test_va_list(void) {
  char buf[256];
  fmt3(buf, sizeof(buf), "%d %s %ld %.2f", 42, "str", 1234567890123L, 2.5);
  check("vsnprintf through a guest va_list", strcmp(buf, "42 str 1234567890123 2.50") == 0);
  fmt3(buf, sizeof(buf), "%d %d %d %d %d %d %d %d|%.1f %.1f %.1f", 1, 2, 3, 4, 5, 6, 7, 8, 1.5,
       2.5, 3.5);
  int ok = strcmp(buf, "1 2 3 4 5 6 7 8|1.5 2.5 3.5") == 0;
  if (!ok) printf("    got '%s'\n", buf);
  check("vsnprintf: register and stack arguments, ints and doubles", ok);
  fmt1("%d %d %d %d %d %d %d %d %d", 11, 12, 13, 14, 15, 16, 17, 18, 19);
  ok = strcmp(g_fmt1_buf, "11 12 13 14 15 16 17 18 19") == 0;
  if (!ok) printf("    got '%s'\n", g_fmt1_buf);
  check("vsnprintf: seven integer registers left in the va_list", ok);
}

// --- the procedure call standard at host calls ------------------------------------------------
// The functions are called through volatile pointers: the compiler must make
// the calls (it folds lroundl of a constant and rewrites sprintf otherwise).
static void check_text(const char* what, const char* got, const char* want) {
  int ok = strcmp(got, want) == 0;
  if (!ok) printf("    got '%s', want '%s'\n", got, want);
  check(what, ok);
}

static void test_call_abi(void) {
  // A long double is IEEE binary128, passed and returned in a whole V
  // register (its sign, exponent and top of the significand are the high
  // 64 bits).
  long (*volatile lroundl_fn)(long double) = lroundl;
  long long (*volatile llroundl_fn)(long double) = llroundl;
  long double (*volatile strtold_fn)(const char*, char**) = strtold;
  double (*volatile nexttoward_fn)(double, long double) = nexttoward;
  check("lroundl(2.5L): a binary128 argument in v0", lroundl_fn(2.5L) == 3);
  check("llroundl(-1234567.5L)", llroundl_fn(-1234567.5L) == -1234568LL);
  check("lroundl(strtold(\"41.75\")): a binary128 result and argument",
        lroundl_fn(strtold_fn("41.75", NULL)) == 42);
  check("nexttoward(1.0, 2.0L): a binary128 second argument", nexttoward_fn(1.0, 2.0L) > 1.0);
  // Only the high 64 bits of these long doubles differ from 1.0L's and from
  // each other's: the direction comes from the half a 64-bit copy would drop.
  check("nexttoward(1.0, 0.5L) and (1.0, 4.0L): the high half decides",
        nexttoward_fn(1.0, 0.5L) < 1.0 && nexttoward_fn(1.0, 4.0L) > 1.0 &&
            nexttoward_fn(-1.0, -4.0L) < -1.0);

  // A struct of two integers comes back in x0 and x1; one of ten in memory
  // whose address the caller passes in x8.
  div_t (*volatile div_fn)(int, int) = div;
  ldiv_t (*volatile ldiv_fn)(long, long) = ldiv;
  lldiv_t (*volatile lldiv_fn)(long long, long long) = lldiv;
  div_t d = div_fn(47, 5);
  ldiv_t ld = ldiv_fn(-9000000007L, 1000000000L);
  lldiv_t lld = lldiv_fn(123456789012345LL, 1000LL);
  check("div: an 8-byte struct result", d.quot == 9 && d.rem == 2);
  check("ldiv: a 16-byte struct result in x0 and x1", ld.quot == -9 && ld.rem == -7);
  check("lldiv: a 16-byte struct result in x0 and x1",
        lld.quot == 123456789012LL && lld.rem == 345);
  struct mallinfo (*volatile mallinfo_fn)(void) = mallinfo;
  struct mallinfo info;
  memset(&info, 0xA5, sizeof(info));
  void* block = malloc(100000);
  info = mallinfo_fn();
  check("mallinfo: an 80-byte struct result through x8",
        block != NULL && info.arena == 0 && info.uordblks >= 100000 &&
            info.uordblks < ((size_t)1 << 44) && info.hblkhd >= info.uordblks);
  free(block);
  // A 4-byte struct argument by value is in x0.
  char* (*volatile inet_ntoa_fn)(struct in_addr) = inet_ntoa;
  struct in_addr address = {htonl(0xC0A80117u)};
  check_text("inet_ntoa: a small struct argument by value", inet_ntoa_fn(address),
             "192.168.1.23");

  // printf-like functions called directly. AAPCS64 passes a variable
  // argument as it would a named one: integers in x0-x7, floating point in
  // v0-v7, the rest on the stack in argument order. The ninth double is on
  // the stack whether or not the integer registers are used up.
  int (*volatile snprintf_fn)(char*, size_t, const char*, ...) = snprintf;
  int (*volatile sprintf_fn)(char*, const char*, ...) = sprintf;
  int (*volatile asprintf_fn)(char**, const char*, ...) = asprintf;
  int (*volatile swprintf_fn)(wchar_t*, size_t, const wchar_t*, ...) = swprintf;
  char buf[512];
  snprintf_fn(buf, sizeof(buf), "%.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f", 1.0, 2.0,
              3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0);
  check_text("snprintf: ten doubles, no integers", buf,
             "1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0 9.0 10.0");
  snprintf_fn(buf, sizeof(buf), "%d %.1f %d %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %d", 1,
              1.5, 2, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5, 10.5, 3);
  check_text("snprintf: doubles overflow before the integer registers do", buf,
             "1 1.5 2 2.5 3.5 4.5 5.5 6.5 7.5 8.5 9.5 10.5 3");
  sprintf_fn(buf, "%d %d %d %d %d %d %d %d|%.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f", 1, 2, 3,
             4, 5, 6, 7, 8, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5);
  check_text("sprintf: integers and doubles both overflow", buf,
             "1 2 3 4 5 6 7 8|1.5 2.5 3.5 4.5 5.5 6.5 7.5 8.5 9.5");
  snprintf_fn(buf, sizeof(buf), "%.2Lf|%d|%.1f", 1.25L, 7, 0.5);
  check_text("snprintf: a long double variable argument in a register", buf, "1.25|7|0.5");
  snprintf_fn(buf, sizeof(buf), "%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f|%.2Lf|%d|%.1f", 1.0, 2.0,
              3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 2.75L, 9, 9.5);
  check_text("snprintf: a long double on the stack, 16-byte aligned", buf,
             "1 2 3 4 5 6 7 8|2.75|9|9.5");
#define ABI_TEN_FORMAT "%d %d %d %d %d %d %d %d %d %d"
#define ABI_TEN_VALUES 1, 2, 3, 4, 5, 6, 7, 8, 9, 10
  snprintf_fn(buf, sizeof(buf),
              ABI_TEN_FORMAT " " ABI_TEN_FORMAT " " ABI_TEN_FORMAT " " ABI_TEN_FORMAT,
              ABI_TEN_VALUES, ABI_TEN_VALUES, ABI_TEN_VALUES, ABI_TEN_VALUES);
  check_text("snprintf: forty integers, thirty-five of them on the stack", buf,
             "1 2 3 4 5 6 7 8 9 10 1 2 3 4 5 6 7 8 9 10 1 2 3 4 5 6 7 8 9 10 1 2 3 4 5 6 7 8 9 10");
#undef ABI_TEN_VALUES
#undef ABI_TEN_FORMAT
  // After eight doubles in registers, a ninth takes one 8-byte stack slot;
  // the long double after it starts at the next 16-byte boundary.
  snprintf_fn(buf, sizeof(buf), "%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f|%.1f|%.2Lf|%d", 1.0, 2.0,
              3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.5, 3.25L, 11);
  check_text("snprintf: a long double on the stack after an odd 8-byte slot", buf,
             "1 2 3 4 5 6 7 8|9.5|3.25|11");
  // The other printf-like functions go the same way; each with nine doubles.
#define ABI_NINE_FORMAT "%.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f"
#define ABI_NINE_VALUES 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5
#define ABI_NINE_TEXT "1.5 2.5 3.5 4.5 5.5 6.5 7.5 8.5 9.5"
  int (*volatile fprintf_fn)(FILE*, const char*, ...) = fprintf;
  int (*volatile dprintf_fn)(int, const char*, ...) = dprintf;
  int (*volatile printf_fn)(const char*, ...) = printf;
  int (*volatile log_fn)(int, const char*, const char*, ...) = __android_log_print;
  int (*volatile sprintf_chk_fn)(char*, int, size_t, const char*, ...) =
      (int (*)(char*, int, size_t, const char*, ...))dlsym(RTLD_DEFAULT, "__sprintf_chk");
  int (*volatile snprintf_chk_fn)(char*, size_t, int, size_t, const char*, ...) =
      (int (*)(char*, size_t, int, size_t, const char*, ...))dlsym(RTLD_DEFAULT, "__snprintf_chk");
  FILE* file = tmpfile();
  int file_ok = file != NULL && fprintf_fn(file, "%s " ABI_NINE_FORMAT, "f", ABI_NINE_VALUES) == 37;
  memset(buf, 0, sizeof(buf));
  if (file != NULL) {
    rewind(file);
    file_ok = file_ok && fread(buf, 1, sizeof(buf) - 1, file) == 37;
    fclose(file);
  }
  check("fprintf: nine doubles after a string", file_ok && strcmp(buf, "f " ABI_NINE_TEXT) == 0);
  int fds[2];
  int pipe_ok = pipe(fds) == 0;
  memset(buf, 0, sizeof(buf));
  if (pipe_ok) {
    pipe_ok = dprintf_fn(fds[1], ABI_NINE_FORMAT "|%d", ABI_NINE_VALUES, 5) == 37 &&
              read(fds[0], buf, sizeof(buf) - 1) == 37;
    close(fds[0]);
    close(fds[1]);
  }
  check("dprintf: nine doubles and an integer", pipe_ok && strcmp(buf, ABI_NINE_TEXT "|5") == 0);
  check("__sprintf_chk: nine doubles",
        sprintf_chk_fn != NULL &&
            sprintf_chk_fn(buf, 0, sizeof(buf), ABI_NINE_FORMAT, ABI_NINE_VALUES) == 35 &&
            strcmp(buf, ABI_NINE_TEXT) == 0);
  check("__snprintf_chk: nine doubles",
        snprintf_chk_fn != NULL &&
            snprintf_chk_fn(buf, sizeof(buf), 0, sizeof(buf), ABI_NINE_FORMAT, ABI_NINE_VALUES) ==
                35 &&
            strcmp(buf, ABI_NINE_TEXT) == 0);
  // These write where the test cannot read back: the count each returns is
  // that of the text it formatted.
  check("printf: nine doubles (its count)", printf_fn("    " ABI_NINE_FORMAT "\n", ABI_NINE_VALUES) == 40);
  check("__android_log_print: nine doubles are formatted",
        log_fn(ANDROID_LOG_INFO, "arm64_abi_test", ABI_NINE_FORMAT, ABI_NINE_VALUES) > 0);
#undef ABI_NINE_TEXT
#undef ABI_NINE_VALUES
#undef ABI_NINE_FORMAT
  char* allocated = NULL;
  int length = asprintf_fn(&allocated, "%s %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f", "nine",
                           1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5);
  check("asprintf: nine doubles after a string",
        length == 40 && allocated != NULL &&
            strcmp(allocated, "nine 1.5 2.5 3.5 4.5 5.5 6.5 7.5 8.5 9.5") == 0);
  free(allocated);
  wchar_t wide[128];
  int wide_length = swprintf_fn(wide, 128, L"%.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f|%d", 1.5,
                                2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5, 4);
  check("swprintf: nine doubles and an integer",
        wide_length == 37 && wcscmp(wide, L"1.5 2.5 3.5 4.5 5.5 6.5 7.5 8.5 9.5|4") == 0);
}

// --- positioned vector syscalls through svc ------------------------------------------------
// The fixture shared with the x86-64 guest: raw preadv/pwritev (69/70), their
// full 64-bit offset, and libc's errno left alone by a failing svc.
static long positioned_svc6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  register long x8 __asm__("x8") = nr;
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  register long x2 __asm__("x2") = a2;
  register long x3 __asm__("x3") = a3;
  register long x4 __asm__("x4") = a4;
  register long x5 __asm__("x5") = a5;
  __asm__ volatile("svc #0" : "+r"(x0)
                   : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                   : "memory");
  return x0;
}
#define raw6 positioned_svc6
#include "positioned_vector_syscall_test.inc"
#undef raw6

// --- a host function pointer called directly ---------------------------------------------------
static void test_host_pointer(void) {
  // A libc function's pointer is its libc.so entry (test_libc_image); a host
  // function outside libc (here arm64_elf_test's fixture, registered as the
  // GL and NDK libraries register theirs) is the host function itself.
  size_t (*host)(const char*) = (size_t(*)(const char*))dlsym(RTLD_DEFAULT, "gesher_test_host_strlen");
  check("dlsym(RTLD_DEFAULT, \"gesher_test_host_strlen\")", host != NULL);
  check("calling the host pointer from guest code", host != NULL && host("hello, host") == 11);
  size_t (*fn)(const char*) = (size_t(*)(const char*))dlsym(RTLD_DEFAULT, "strlen");
  check("dlsym(RTLD_DEFAULT, \"strlen\")", fn != NULL && fn("hello, host") == 11);
  int (*st)(const char*, struct stat*) = (int (*)(const char*, struct stat*))dlsym(RTLD_DEFAULT, "stat");
  struct stat s;
  check("dlsym(\"stat\") gives the guest-layout stat",
        st != NULL && st(".", &s) == 0 && S_ISDIR(s.st_mode));
}

// --- code the guest writes ---------------------------------------------------------------------
// The translator runs only registered guest code; pages the guest makes
// PROT_EXEC become guest code. Facebook's force_dlopen (libforce_dlopen.so,
// WhatsApp's setUpBreakpad) writes this `blr x2` trampoline over the string
// gai_strerror(EAI_NONAME) returns, so that dlopen sees a caller inside libc,
// and calls it with dlopen in x2: in gesher that string is in the host's image.
static const uint32_t kBlrX2[] = {
    0xA9BF7BFD,  // stp x29, x30, [sp, #-16]!
    0x910003FD,  // mov x29, sp
    0xD63F0040,  // blr x2
    0xA8C17BFD,  // ldp x29, x30, [sp], #16
    0xD65F03C0,  // ret
};

static void test_written_code(void) {
  long page = sysconf(_SC_PAGESIZE);
  uint32_t* code = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("mmap for written code", code != MAP_FAILED);
  if (code != MAP_FAILED) {
    code[0] = 0x52800540;  // mov w0, #42
    code[1] = 0xD65F03C0;  // ret
    __builtin___clear_cache((char*)code, (char*)(code + 2));
    int ok = mprotect(code, page, PROT_READ | PROT_EXEC) == 0;
    check("calling code made PROT_EXEC by mprotect", ok && ((int (*)(void))code)() == 42);
  }
  // Still mapped: a new mapping at the same address, written without an IC
  // instruction, could run the blocks translated for the old one.
  uint32_t* rwx =
      mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (rwx != MAP_FAILED) {
    rwx[0] = 0x52800F60;  // mov w0, #123
    rwx[1] = 0xD65F03C0;  // ret
    __builtin___clear_cache((char*)rwx, (char*)(rwx + 2));
  }
  check("calling code in a PROT_EXEC mmap", rwx != MAP_FAILED && ((int (*)(void))rwx)() == 123);
  if (rwx != MAP_FAILED) munmap(rwx, page);
  if (code != MAP_FAILED) munmap(code, page);

  const char* text = gai_strerror(EAI_NONAME);
  uintptr_t at = ((uintptr_t)text + 7) & ~(uintptr_t)7;
  uintptr_t first = (uintptr_t)text & ~(uintptr_t)(page - 1);
  size_t span = at + sizeof(kBlrX2) - first;
  int ok = strlen(text) >= at - (uintptr_t)text + sizeof(kBlrX2) &&
           mprotect((void*)first, span, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
  if (ok) {
    memcpy((void*)at, kBlrX2, sizeof(kBlrX2));
    ok = mprotect((void*)first, span, PROT_READ | PROT_EXEC) == 0;
    __builtin___clear_cache((char*)at, (char*)at + sizeof(kBlrX2));
  }
  check("force_dlopen: a trampoline over gai_strerror's text", ok);
  void* (*call)(const char*, int, void* (*)(const char*, int)) =
      (void* (*)(const char*, int, void* (*)(const char*, int)))at;
  void* handle = ok ? call("libdl.so", RTLD_NOW, dlopen) : NULL;
  check("force_dlopen: dlopen through the trampoline", handle != NULL);
  check("force_dlopen: dlsym on its handle", handle != NULL && dlsym(handle, "dlopen") != NULL);
}

// Code rewritten after it ran: a packer's inline hook over a function already
// called (mprotect RWX, write, mprotect R-X, as the kernel then makes the new
// instructions visible), and a JIT's rewrite followed by IC IVAU
// (__builtin___clear_cache) alone. Each call must run the current instructions.
static int __attribute__((noinline)) call_code(const uint32_t* code) { return ((int (*)(void))code)(); }

static void test_rewritten_code(void) {
  long page = sysconf(_SC_PAGESIZE);
  uint32_t* code = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("mmap for rewritten code", code != MAP_FAILED);
  if (code == MAP_FAILED) return;
  code[0] = 0x52800020;  // mov w0, #1
  code[1] = 0xD65F03C0;  // ret
  __builtin___clear_cache((char*)code, (char*)(code + 2));
  int ok = mprotect(code, page, PROT_READ | PROT_EXEC) == 0;
  check("rewritten code: first version runs", ok && call_code(code) == 1 && call_code(code) == 1);
  ok = mprotect(code, page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
  code[0] = 0x52800040;  // mov w0, #2
  ok = ok && mprotect(code, page, PROT_READ | PROT_EXEC) == 0;
  check("rewritten code: an in-place hook (RWX, write, R-X) runs", ok && call_code(code) == 2);
  ok = mprotect(code, page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
  check("rewritten code: still the hook while writable", ok && call_code(code) == 2);
  code[0] = 0x52800060;  // mov w0, #3
  __builtin___clear_cache((char*)code, (char*)(code + 1));
  check("rewritten code: IC IVAU makes a rewrite visible", ok && call_code(code) == 3);
  // Two functions a page apart, each rewritten with its own IC IVAU line.
  code[0] = 0x52800080;  // mov w0, #4
  code[page / 4 - 2] = 0x52800020;  // mov w0, #1
  code[page / 4 - 1] = 0xD65F03C0;  // ret
  __builtin___clear_cache((char*)code, (char*)(code + 1));
  __builtin___clear_cache((char*)(code + page / 4 - 2), (char*)(code + page / 4));
  ok = ok && call_code(code) == 4 && call_code(code + page / 4 - 2) == 1;
  code[page / 4 - 2] = 0x528000A0;  // mov w0, #5
  __builtin___clear_cache((char*)(code + page / 4 - 2), (char*)(code + page / 4 - 1));
  check("rewritten code: IC IVAU of separate lines", ok && call_code(code + page / 4 - 2) == 5);
  // Both functions rewritten, then IC IVAU of each line and one ISB: the
  // first line must not be lost when the second does not extend its range.
  ok = ok && call_code(code) == 4 && call_code(code + page / 4 - 2) == 5;
  code[0] = 0x528000C0;             // mov w0, #6
  code[page / 4 - 2] = 0x528000E0;  // mov w0, #7
  __asm__ volatile("dc cvau, %0\n\t"
                   "dc cvau, %1\n\t"
                   "dsb ish\n\t"
                   "ic ivau, %0\n\t"
                   "ic ivau, %1\n\t"
                   "dsb ish\n\t"
                   "isb"
                   :
                   : "r"(code), "r"(code + page / 4 - 2)
                   : "memory");
  check("rewritten code: IC IVAU of two separate lines, one ISB",
        ok && call_code(code) == 6 && call_code(code + page / 4 - 2) == 7);
  munmap(code, page);
}

// Code moved by mremap: a buffer of new code moved (MREMAP_FIXED) over pages
// whose older code already ran, then made R-X, runs the new code; the libc
// function and the raw syscall alike. Code moved from R-X pages runs at its
// new address.
static uint32_t* rw_code(long page, uint32_t mov) {
  uint32_t* p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return NULL;
  p[0] = mov;
  p[1] = 0xD65F03C0;  // ret
  __builtin___clear_cache((char*)p, (char*)(p + 2));
  return p;
}

static void test_moved_code(void) {
  long page = sysconf(_SC_PAGESIZE);
  uint32_t* code = rw_code(page, 0x52800020);  // mov w0, #1
  int ok = code != NULL && mprotect(code, page, PROT_READ | PROT_EXEC) == 0;
  check("moved code: the first version runs", ok && call_code(code) == 1 && call_code(code) == 1);
  if (!ok) return;
  uint32_t* buf = rw_code(page, 0x528000C0);  // mov w0, #6
  ok = buf != NULL &&
       mremap(buf, page, page, MREMAP_MAYMOVE | MREMAP_FIXED, code) == (void*)code &&
       mprotect(code, page, PROT_READ | PROT_EXEC) == 0;
  check("moved code: mremap(MREMAP_FIXED) over run code, R-X", ok && call_code(code) == 6);
  buf = rw_code(page, 0x528000E0);  // mov w0, #7
  ok = ok && buf != NULL &&
       syscall(SYS_mremap, buf, page, page, MREMAP_MAYMOVE | MREMAP_FIXED, code) == (long)code &&
       mprotect(code, page, PROT_READ | PROT_EXEC) == 0;
  check("moved code: syscall(SYS_mremap) over run code, R-X", ok && call_code(code) == 7);
  // MREMAP_FIXED, as MREMAP_MAYMOVE alone may leave it in place.
  uint32_t* spare = mmap(NULL, page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint32_t* moved = ok && spare != MAP_FAILED
                        ? mremap(code, page, page, MREMAP_MAYMOVE | MREMAP_FIXED, spare)
                        : MAP_FAILED;
  check("moved code: R-X code runs after a move", moved == spare && call_code(moved) == 7);
  // A failed mremap keeps its errno: the source is no longer mapped.
  errno = 0;
  check("mremap of an unmapped range fails with EFAULT",
        moved == spare && syscall(SYS_mremap, code, page, page, 0) == -1 && errno == EFAULT);
  munmap(moved == spare ? moved : code, page);

  // A mapping keeps its protection when it moves: a JIT's writable,
  // executable buffer is executable at its new address, and a rewrite there
  // (IC IVAU) runs.
  uint32_t* jit = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  spare = mmap(NULL, page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ok = jit != MAP_FAILED && spare != MAP_FAILED;
  if (ok) {
    jit[0] = 0x52800120;  // mov w0, #9
    jit[1] = 0xD65F03C0;  // ret
    __builtin___clear_cache((char*)jit, (char*)(jit + 2));
    ok = call_code(jit) == 9;
  }
  moved = ok ? mremap(jit, page, page, MREMAP_MAYMOVE | MREMAP_FIXED, spare) : MAP_FAILED;
  check("moved code: a writable, executable mapping runs after a move",
        moved == spare && call_code(moved) == 9);
  if (moved == spare) {
    moved[0] = 0x52800140;  // mov w0, #10
    __builtin___clear_cache((char*)moved, (char*)(moved + 1));
    check("moved code: a rewrite at the new address runs", call_code(moved) == 10);
    munmap(moved, page);
  }
}

// Another thread rewrites code this one is running in a loop that never
// leaves guest code: IC IVAU is broadcast, and the spinning thread's next ISB
// runs the new instructions (it must not keep the old ones and spin forever).
static uint32_t* spin_code;
static atomic_int spin_started, spin_give_up, spin_saw;

static void* spin_thread(void* arg) {
  (void)arg;
  int calls = 0;
  int r;
  while ((r = call_code(spin_code)) == 1 && !atomic_load_explicit(&spin_give_up, memory_order_relaxed)) {
    if (++calls == 1000) atomic_store(&spin_started, 1);
    __asm__ volatile("isb" ::: "memory");
  }
  atomic_store(&spin_saw, r);
  return NULL;
}

static void test_rewritten_code_other_thread(void) {
  long page = sysconf(_SC_PAGESIZE);
  spin_code = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("mmap for code another thread rewrites", spin_code != MAP_FAILED);
  if (spin_code == MAP_FAILED) return;
  spin_code[0] = 0x52800020;  // mov w0, #1
  spin_code[1] = 0xD65F03C0;  // ret
  __builtin___clear_cache((char*)spin_code, (char*)(spin_code + 2));
  pthread_t t;
  if (pthread_create(&t, NULL, spin_thread, NULL) != 0) {
    check("rewritten code: a thread spinning in guest code", 0);
    return;
  }
  struct timespec ms = {0, 1000000};
  for (int i = 0; i < 5000 && !atomic_load(&spin_started); ++i) nanosleep(&ms, NULL);
  nanosleep(&ms, NULL);
  spin_code[0] = 0x52800040;  // mov w0, #2
  __builtin___clear_cache((char*)spin_code, (char*)(spin_code + 1));
  for (int i = 0; i < 5000 && atomic_load(&spin_saw) == 0; ++i) nanosleep(&ms, NULL);
  int saw = atomic_load(&spin_saw);
  atomic_store(&spin_give_up, 1);
  pthread_join(t, NULL);
  check("rewritten code: a thread spinning in guest code runs the rewrite",
        atomic_load(&spin_started) && saw == 2);
  munmap(spin_code, page);
}

// Code another thread translated, rewritten while that thread waits outside
// it: the translator routes IC IVAU to each Jit that translated the page
// (JitCode, compat/arm64/dll/translator.cc), here only the other thread's,
// since this thread never runs the code. A handshake through atomics orders
// the steps; nothing depends on timing.
static uint32_t* routed_code;
static atomic_int routed_step, routed_first, routed_second;

static void* routed_thread(void* arg) {
  (void)arg;
  atomic_store(&routed_first, call_code(routed_code));
  atomic_store(&routed_step, 1);  // translated and ran: the main thread may rewrite
  while (atomic_load(&routed_step) != 2) {
  }
  atomic_store(&routed_second, call_code(routed_code));
  return NULL;
}

static void test_rewritten_code_translated_by_other_thread(void) {
  long page = sysconf(_SC_PAGESIZE);
  routed_code = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("mmap for code another thread translated", routed_code != MAP_FAILED);
  if (routed_code == MAP_FAILED) return;
  routed_code[0] = 0x52800020;  // mov w0, #1
  routed_code[1] = 0xD65F03C0;  // ret
  __builtin___clear_cache((char*)routed_code, (char*)(routed_code + 2));
  pthread_t t;
  if (pthread_create(&t, NULL, routed_thread, NULL) != 0) {
    check("rewritten code: a thread that translated it", 0);
    munmap(routed_code, page);
    return;
  }
  while (atomic_load(&routed_step) != 1) {
  }
  routed_code[0] = 0x52800040;  // mov w0, #2
  __builtin___clear_cache((char*)routed_code, (char*)(routed_code + 1));
  atomic_store(&routed_step, 2);
  pthread_join(t, NULL);
  check("rewritten code: the thread that translated it runs the rewrite",
        atomic_load(&routed_first) == 1 && atomic_load(&routed_second) == 2);
  munmap(routed_code, page);
}

// A JIT that keeps patching a function (store, IC IVAU, ISB: version after
// version) while other threads call it. A caller that reads the published
// version (stored after that version's __builtin___clear_cache returned) and
// then synchronizes (ISB) must run that version or a later one, and never go
// back to an older one: IC IVAU reached every thread's translations.
enum { kJitVersions = 2000, kJitCallers = 3 };
static uint32_t* jit_code;
static atomic_uint jit_published;
static atomic_int jit_stop, jit_stale;
static atomic_ulong jit_calls;

static void* jit_caller(void* arg) {
  (void)arg;
  unsigned last = 1;
  while (!atomic_load(&jit_stop)) {
    unsigned expected = atomic_load(&jit_published);
    __asm__ volatile("isb" ::: "memory");
    unsigned r = (unsigned)call_code(jit_code);
    if (r < expected || r < last || r > kJitVersions) atomic_fetch_add(&jit_stale, 1);
    last = r;
    atomic_fetch_add(&jit_calls, 1);
  }
  return NULL;
}

static void test_code_patched_under_callers(void) {
  long page = sysconf(_SC_PAGESIZE);
  jit_code = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("mmap for code patched under its callers", jit_code != MAP_FAILED);
  if (jit_code == MAP_FAILED) return;
  jit_code[0] = 0x52800020;  // mov w0, #1
  jit_code[1] = 0xD65F03C0;  // ret
  __builtin___clear_cache((char*)jit_code, (char*)(jit_code + 2));
  atomic_store(&jit_published, 1);
  pthread_t callers[kJitCallers];
  int started = 0;
  for (; started < kJitCallers; ++started) {
    if (pthread_create(&callers[started], NULL, jit_caller, NULL) != 0) break;
  }
  struct timespec ms = {0, 1000000};
  for (int i = 0; i < 20000 && atomic_load(&jit_calls) < 1000; ++i) nanosleep(&ms, NULL);
  for (unsigned version = 2; version <= kJitVersions; ++version) {
    jit_code[0] = 0x52800000 | (version << 5);  // mov w0, #version
    __builtin___clear_cache((char*)jit_code, (char*)(jit_code + 1));
    atomic_store(&jit_published, version);
    if ((version & 0x7F) == 0) nanosleep(&ms, NULL);  // callers run between versions too
  }
  atomic_store(&jit_stop, 1);
  for (int i = 0; i < started; ++i) pthread_join(callers[i], NULL);
  check("patched code: every caller thread ran", started == kJitCallers && atomic_load(&jit_calls) >= 1000);
  check("patched code: no caller ran a version older than the published one",
        atomic_load(&jit_stale) == 0 && call_code(jit_code) == kJitVersions);
  munmap(jit_code, page);
}

// munmap of part of a mapping, by the libc function and by the raw syscall
// (svc #0): the pages next to it keep running, and the unmapped page's
// address runs what the guest maps there next.
static long raw_munmap(void* addr, size_t len) {
  register long x8 __asm__("x8") = SYS_munmap;
  register long x0 __asm__("x0") = (long)addr;
  register long x1 __asm__("x1") = (long)len;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
  return x0;
}

static void test_partly_unmapped_code(void) {
  long page = sysconf(_SC_PAGESIZE);
  for (int raw = 0; raw < 2; ++raw) {
    uint32_t* code = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) {
      check("mmap for partly unmapped code", 0);
      return;
    }
    for (int i = 0; i < 3; ++i) {
      code[i * page / 4] = 0x52800000 | ((uint32_t)(i + 1) << 5);  // mov w0, #i+1
      code[i * page / 4 + 1] = 0xD65F03C0;                         // ret
    }
    __builtin___clear_cache((char*)code, (char*)code + 3 * page);
    uint32_t* middle = code + page / 4;
    int v1 = call_code(code), v2 = call_code(middle), v3 = call_code(code + 2 * page / 4);
    if (v1 != 1 || v2 != 2 || v3 != 3) printf("    ran %d %d %d\n", v1, v2, v3);
    int ok = v1 == 1 && v2 == 2 && v3 == 3;
    long unmapped = !ok ? -1 : raw ? raw_munmap(middle, page) : munmap(middle, page);
    if (!ok || unmapped != 0) printf("    before %d, munmap %ld\n", ok, unmapped);
    ok = ok && unmapped == 0;
    int first = ok ? call_code(code) : -1, third = ok ? call_code(code + 2 * page / 4) : -1;
    if (first != 1 || third != 3) printf("    first %d, third %d\n", first, third);
    check(raw ? "partly unmapped code (svc): the neighbours still run"
              : "partly unmapped code (munmap): the neighbours still run",
          first == 1 && third == 3);
    // Not yet executable, written without IC IVAU, then made executable.
    uint32_t* again = mmap(middle, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    ok = ok && again == middle;
    if (ok) {
      again[0] = 0x52800120;  // mov w0, #9
      again[1] = 0xD65F03C0;  // ret
      ok = mprotect(again, page, PROT_READ | PROT_EXEC) == 0;
    }
    check(raw ? "partly unmapped code (svc): new code at the address runs"
              : "partly unmapped code (munmap): new code at the address runs",
          ok && call_code(middle) == 9);
    munmap(code, 3 * page);
  }
}

// IC IALLU is an EL1 instruction, UNDEFINED at EL0: the process gets SIGILL
// (GESHER_ARM64_ABI_CRASH=ic-iallu: a run that must end with that report).
// A call of code the guest unmapped is SIGSEGV, as a jump to any address with
// nothing mapped: its translation does not outlive the mapping
// (GESHER_ARM64_ABI_CRASH=unmapped-code).
static void crash_mode(void) {
  const char* mode = getenv("GESHER_ARM64_ABI_CRASH");
  if (mode != NULL && strcmp(mode, "ic-iallu") == 0) {
    __asm__ volatile("ic iallu" ::: "memory");
    printf("ic iallu: no SIGILL\n");
    exit(1);
  }
  if (mode != NULL && (strcmp(mode, "unmapped-code") == 0 || strcmp(mode, "unmapped-svc") == 0 ||
                       strcmp(mode, "exec-removed") == 0)) {
    long page = sysconf(_SC_PAGESIZE);
    uint32_t* code =
        mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) {
      printf("unmapped code: mmap failed\n");
      exit(2);
    }
    code[0] = 0x52800020;  // mov w0, #1
    code[1] = 0xD65F03C0;  // ret
    __builtin___clear_cache((char*)code, (char*)(code + 2));
    int before = call_code(code);
    // The libc function, the raw syscall, or the pages kept without PROT_EXEC.
    int gone = strcmp(mode, "unmapped-code") == 0   ? munmap(code, page)
               : strcmp(mode, "unmapped-svc") == 0 ? (int)raw_munmap(code, page)
                                                   : mprotect(code, page, PROT_READ);
    if (before != 1 || gone != 0) {
      printf("unmapped code: setup failed (%d)\n", before);
      exit(2);
    }
    printf("unmapped code: calling %p\n", (void*)code);
    fflush(stdout);
    int after = call_code(code);
    printf("unmapped code: no SIGSEGV (ran %d)\n", after);
    exit(1);
  }
}

// Called by arm64_elf_test with the trampoline of a host function: re-protects
// its page as a hook made in place does (WhatsApp's libessential patches a
// libc function: PROT_READ|PROT_EXEC, then RWX, then PROT_READ|PROT_EXEC).
// The host binds more functions on that page afterwards.
int gesher_reprotect(void* addr);
int gesher_reprotect(void* addr) {
  long page = sysconf(_SC_PAGESIZE);
  void* first = (void*)((uintptr_t)addr & ~(uintptr_t)(page - 1));
  return mprotect(first, page, PROT_READ | PROT_EXEC) == 0 &&
                 mprotect(first, page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0 &&
                 mprotect(first, page, PROT_READ | PROT_EXEC) == 0
             ? 0
             : -1;
}

// Called by arm64_elf_test with the trampoline of a host function: hooks it in
// place as WhatsApp's libessential hooks a libc function, with 24 bytes
// (`bti c; ldr x17, #12; br x17; nop; .quad hook`). The trampoline after it
// must stay intact, and calls of this one reach the hook.
static int hook_target(void) { return 42; }

int gesher_hook_in_place(void* fn);
int gesher_hook_in_place(void* fn) {
  static const uint32_t kPatch[] = {
      0xD503245F,  // bti c
      0x58000071,  // ldr x17, #12
      0xD61F0220,  // br x17
      0xD503201F,  // nop
  };
  long page = sysconf(_SC_PAGESIZE);
  uintptr_t first = (uintptr_t)fn & ~(uintptr_t)(page - 1);
  size_t span = (uintptr_t)fn + 24 - first;
  if (mprotect((void*)first, span, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return -1;
  uint64_t target = (uint64_t)(uintptr_t)hook_target;
  memcpy(fn, kPatch, sizeof(kPatch));
  memcpy((char*)fn + sizeof(kPatch), &target, sizeof(target));
  __builtin___clear_cache((char*)fn, (char*)fn + 24);
  return mprotect((void*)first, span, PROT_READ | PROT_EXEC) == 0 ? 0 : -1;
}

// --- the stack protector ------------------------------------------------------------------------
static int __attribute__((noinline)) protected_frame(const char* s) {
  char buf[32];
  strncpy(buf, s, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  return (int)strlen(buf);
}

static void test_sqrshl(void) {
  const int32_t values[] = {-3, 5, INT32_MIN, 0, 1, -2, INT32_MAX, -1};
  const int32_t shifts[] = {255, -1, -32, 127, 32, 31, 1, 31};
  const int32_t expected[] = {-1, 3, 0, 0, INT32_MAX, INT32_MIN, INT32_MAX, INT32_MIN};
  int32_t result[8];
  uint64_t saved, first, second, sticky;
  __asm__ volatile(
      "mrs %0, fpsr\n"
      "msr fpsr, xzr\n"
      "ldp q2, q3, [%4]\n"
      "ldp q1, q4, [%5]\n"
      "sqrshl v2.4s, v2.4s, v1.4s\n"
      "mrs %1, fpsr\n"
      "sqrshl v4.4s, v3.4s, v4.4s\n"
      "mrs %2, fpsr\n"
      "stp q2, q4, [%6]\n"
      "sqrshl v2.2s, v2.2s, v1.2s\n"
      "mrs %3, fpsr\n"
      "msr fpsr, %0\n"
      : "=&r"(saved), "=&r"(first), "=&r"(second), "=&r"(sticky)
      : "r"(values), "r"(shifts), "r"(result)
      : "v1", "v2", "v3", "v4", "memory");
  check("SQRSHL rounding, signed low byte and saturation", !memcmp(result, expected, sizeof(result)));
  check("SQRSHL cumulative saturation", !first && second == (1u << 27) && sticky == second);
}

int gesher_selftest(const char* dir);
int gesher_selftest(const char* dir) {
  crash_mode();
  failures = 0;
  printf("arm64_abi_test:\n");
  test_sqrshl();
  check("stack protector frames return", protected_frame("guarded") == 7);
  test_tls();
  test_setjmp();
  failures += BionicSetjmpContracts();
  check("arm64 setjmp callee registers, SP and FP environment", Arm64SetjmpRegisters() == 0);
  test_stat_epoll(dir != NULL ? dir : ".");
  test_syscall_auxv();
  test_vdso();
  test_libc_image();
  test_raw_file_syscalls();
  test_atomics();
  test_lse_atomics();
  test_bionic_mutex_layout();
  test_raw_descriptor_syscalls(raw_svc2);
  test_va_list();
  test_call_abi();
  test_host_pointer();
  test_positioned_vectors();
  test_written_code();
  test_rewritten_code();
  test_moved_code();
  test_rewritten_code_other_thread();
  test_rewritten_code_translated_by_other_thread();
  test_code_patched_under_callers();
  test_partly_unmapped_code();
  failures += Arm64FpcrContracts();
  failures += Arm64FpsrContracts();
  test_signal_return();
  printf(failures == 0 ? "arm64_abi_test: all passed\n" : "arm64_abi_test: %d failed\n", failures);
  fflush(stdout);
  return failures;
}

uint64_t gesher_perf_kernel(uint32_t rounds);
uint64_t gesher_perf_kernel(uint32_t rounds) { return gesher_perf_kernel_impl(rounds); }
