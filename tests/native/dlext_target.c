// A small library for dlext_test.c to load with android_dlopen_ext. Built
// under several sonames (libdlext_a.so, libdlext_b.so, ...), one per case
// that loads it, since a library already loaded is returned where it is;
// some with link options that change its layout (a non-zero first p_vaddr,
// a large gap between its segments) and with these variants
// (tests/native/build-dlext.sh):
//   GESHER_DLEXT_TLS_FAIL   libdlext_tlsfail.so: uses a thread-local nothing
//                           defines, so its load fails at relocation, after
//                           its segments were mapped (into the reservation).
//   GESHER_DLEXT_MARKER=f   also exports f(), returning 7, a symbol no other
//                           library has: dlsym(RTLD_DEFAULT) shows whether it
//                           is loaded, and libdlext_user.so binds to it.
//   GESHER_DLEXT_BSS        a 64 KiB .bss: a segment of many pages.
//   GESHER_DLEXT_THREAD_DTOR registers a C++-style thread_local destructor
//                           (__cxa_thread_atexit_impl with its __dso_handle).
//   GESHER_DLEXT_TLS        initialized thread-locals (PT_TLS with .tdata).
//   GESHER_DLEXT_USER       libdlext_user.so: calls gesher_dlext_bind_marker,
//                           which it does not define and has no DT_NEEDED for:
//                           bound through the global scope to whatever
//                           loaded library defines it.
//   GESHER_DLEXT_LIFECYCLE  a constructor and a finalizer that count in this
//                           instance's .bss and in dlext_test.c's counters
//                           (bound through the global scope), and a .bss
//                           global: whether a dlclose unloaded it and a dlopen
//                           loaded a fresh copy.
//   GESHER_DLEXT_ATFORK     with GESHER_DLEXT_LIFECYCLE: its constructor also
//                           registers pthread_atfork handlers (with its
//                           __dso_handle, through the NDK's crtbegin_so).
//   GESHER_DLEXT_TLS_RELOAD with GESHER_DLEXT_LIFECYCLE: also an initialized
//                           thread-local (PT_TLS, `= 7`) to read and write: a
//                           reload after the last dlclose has fresh TLS in
//                           every thread (issue #738's Unity engine reload).

#if defined(GESHER_DLEXT_TLS_FAIL)
extern __thread int gesher_dlext_missing_tls;
int gesher_dlext_tls(void) { return gesher_dlext_missing_tls; }
#else
int gesher_dlext_value = 41;  // a writable data segment
int gesher_dlext_answer(void) { return gesher_dlext_value + 1; }
void gesher_dlext_set(int value) { gesher_dlext_value = value; }
#endif

#if defined(GESHER_DLEXT_MARKER)
int GESHER_DLEXT_MARKER(void) { return 7; }
#endif

#if defined(GESHER_DLEXT_BSS)
char gesher_dlext_bss[64 * 1024];
#endif

#if defined(GESHER_DLEXT_THREAD_DTOR)
extern void* __dso_handle;
int __cxa_thread_atexit_impl(void (*dtor)(void*), void* obj, void* dso);
static void ThreadDtor(void* flag) { *(volatile int*)flag = 1; }
// Registers a destructor for the calling thread that sets *flag when it ends.
int gesher_dlext_thread_dtor(int* flag) {
  return __cxa_thread_atexit_impl(ThreadDtor, flag, &__dso_handle);
}
#endif

#if defined(GESHER_DLEXT_TLS)
__thread int gesher_dlext_tls_value = 5;
__thread char gesher_dlext_tls_bytes[64] = {1, 2, 3};
int gesher_dlext_tls_get(void) { return gesher_dlext_tls_value + gesher_dlext_tls_bytes[63]; }
#endif

#if defined(GESHER_DLEXT_LIFECYCLE)
#include <unistd.h>
extern int gesher_dlext_lifecycle_constructions __attribute__((weak));
extern int gesher_dlext_lifecycle_finalizations __attribute__((weak));
static int g_constructed;  // .bss: zero in each fresh copy
static int g_scratch;      // .bss
#if defined(GESHER_DLEXT_ATFORK)
#include <pthread.h>
static void AtforkHandler(void) {}
#endif
__attribute__((constructor)) static void LifecycleInit(void) {
  ++g_constructed;
#if defined(GESHER_DLEXT_ATFORK)
  pthread_atfork(AtforkHandler, AtforkHandler, AtforkHandler);
#endif
  if (&gesher_dlext_lifecycle_constructions != 0) {
    __atomic_fetch_add(&gesher_dlext_lifecycle_constructions, 1, __ATOMIC_SEQ_CST);
  }
}
__attribute__((destructor)) static void LifecycleFini(void) {
  // A slow finalizer: another thread's dlopen arrives while it runs.
  usleep(200);
  if (&gesher_dlext_lifecycle_finalizations != 0) {
    __atomic_fetch_add(&gesher_dlext_lifecycle_finalizations, 1, __ATOMIC_SEQ_CST);
  }
}
int gesher_dlext_constructed(void) { return g_constructed; }
void gesher_dlext_scratch_set(int value) { g_scratch = value; }
int gesher_dlext_scratch_get(void) { return g_scratch; }
#endif

#if defined(GESHER_DLEXT_TLS_RELOAD)
__thread int gesher_dlext_tls_x = 7;
int gesher_dlext_tls_x_get(void) { return gesher_dlext_tls_x; }
void gesher_dlext_tls_x_set(int value) { gesher_dlext_tls_x = value; }
#endif

#if defined(GESHER_DLEXT_USER)
int gesher_dlext_bind_marker(void);
int gesher_dlext_call_bound(void) { return gesher_dlext_bind_marker(); }
#endif
