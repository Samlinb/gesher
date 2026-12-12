// gesher: the interface between the ELF loader (compat/elf, in dalvikvm and
// the test programs) and the arm64 translator, gesher_arm64.dll
// (compat/arm64, docs/arm64.md, docs/decisions/0047-arm64-translation.md).
//
// The loader maps an EM_AARCH64 object itself, as it maps x86-64 ones, but
// its executable segments are mapped readable and NOT executable: the host
// never runs guest code. The translator (dynarmic's A64 frontend and x86-64
// backend) runs it:
//
//  - Host -> guest. `host_entry(fn)` gives a System V x86-64 stub that enters
//    the guest: the System V argument registers and stack become AAPCS64
//    ones, the guest runs on its own stack until it returns to a marker
//    address, and X0/X1/V0/V1 become RAX/RDX/XMM0/XMM1 (V registers whole:
//    a binary128 long double or a vector is 128 bits). Host code may also call a
//    guest function pointer directly (pthread start routines, qsort
//    comparators, NativeActivity callbacks...): that faults with DEP on the
//    non-executable guest page, and the translator's vectored exception
//    handler resumes the thread at the function's host_entry stub.
//  - Guest -> host. Guest imports that resolve to host (System V) functions
//    are bound to guest trampolines (`SVC #n; RET`, gesher_arm64_bind) that
//    call them with X0-X7/V0-V7 and the stack arguments mapped to System V.
//    A branch to host code the guest got as a plain pointer is called the
//    same way and returns to X30. A few libc functions get guest-specific
//    versions (`guest_symbol`): struct stat/epoll_event conversions,
//    setjmp/longjmp as guest code, getauxval with arm64 capabilities,
//    syscall with arm64 numbers, dlsym.
//
// Everything here uses the default (Microsoft x64) calling convention.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Version 5 adds tls_retire (a published module's TLS goes with its unloaded
// library); version 4 added pending-load rollback/private TLS preparation and
// retains version 3's tagged va_list.
// Neither an old host/new DLL nor a new host/old DLL is compatible.
#define GESHER_ARM64_API_VERSION 5

// What the host gives the translator.
struct gesher_arm64_host {
  uint32_t version;  // GESHER_ARM64_API_VERSION
  // Resolves a symbol the way the loader does for a guest import that no
  // guest object defines (the bionic shim): nullptr if unknown.
  void* (*resolve)(const char* name);
  // For crash reports: names the loaded object (and the closest exported
  // symbol) holding `addr`. Returns 0 if `addr` is in no loaded object.
  int (*describe)(const void* addr, const char** object, const void** object_base,
                  const char** symbol, const void** symbol_addr);
};

// What the translator offers the host.
struct gesher_arm64_api {
  uint32_t version;  // GESHER_ARM64_API_VERSION

  // A mapped executable segment of a guest object: [start, start + size).
  // Branches into it run as guest code; `name` is kept for diagnostics.
  void (*add_code)(const void* start, size_t size, const char* name);

  // Calls guest function `fn` with up to 8 integer arguments (X0..X7) on
  // the calling thread; returns X0. For init functions and IFUNC resolvers.
  uint64_t (*call)(const void* fn, const uint64_t* args, size_t nargs);

  // A System V x86-64 entry point for guest function `fn` (an explicit form
  // of the DEP redirection; pending-load stubs can be retired on abort).
  void* (*host_entry)(const void* fn);

  // The guest-specific definition of import `name`, or nullptr if the
  // guest uses the host's (the bionic shim's) definition.
  void* (*guest_symbol)(const char* name);

  // A host function whose argument `index` (0-based) is a va_list: the
  // guest's AAPCS64 va_list is converted to the private tagged host list when the guest
  // calls it. The translator knows the shim's (vsnprintf...) by name; the
  // JNI bridge registers its Call*MethodV forms.
  void (*add_va_list_function)(const void* fn, int index);

  // Guest TLS (variant I, TPIDR_EL0). Registers a PT_TLS module and gives
  // its offset from the thread pointer, the same in every thread; -1 if the
  // layout is invalid/full or backing storage cannot be committed. After
  // relocation, tls_prepare initializes only
  // the loader owner's blocks. Publication initializes other threads while
  // retaining any mutations made by that owner's IFUNC calls.
  int64_t (*tls_register)(size_t total_size, size_t align);
  void (*tls_publish)(int64_t offset, const void* image, size_t image_size, size_t total_size);
  // The guest address of the TLSDESC resolver for static TLS: the
  // descriptor's second word is the offset from the thread pointer.
  void* (*tlsdesc_static)(void);

  // Is `addr` inside a registered guest code region?
  int (*is_guest_code)(const void* addr);

  // Runs a guest executable's entry point (_start) on this thread with the
  // Linux initial stack `block` (argc, argv, envp, auxv: `words` words),
  // copied to the top of the thread's guest stack; X0 = 0 (no rtld fini).
  // _start does not return (the program ends with exit()); if it does,
  // returns X0.
  uint64_t (*run_program)(const void* entry, const uint64_t* block, size_t words);

  // Abort an unpublished image after IFUNC calls return, before unmapping.
  // This does not implement dlclose for a successfully loaded library.
  void (*remove_code)(const void* mapping_base, size_t mapping_size);
  // Returns nonzero only for an owned pending reservation that was removed.
  // The caller must retire its token; offsets may be reused after rollback.
  int (*tls_rollback)(int64_t offset, size_t total_size);
  // Retire a library-owned unresolved host stub before freeing it on abort.
  void (*unbind_host_function)(void* host_fn);
  // Prepare a relocated pending image for its owner only, without committing
  // its lifetime. Nonzero on success; an identical repeat preserves writes.
  int (*tls_prepare)(int64_t offset, const void* image, size_t image_size, size_t total_size);
  // Retire a published module whose library is being unloaded (its last
  // dlclose), before its image is unmapped: its range is zeroed in every live
  // thread's block, threads attached later no longer copy its image, and the
  // range is free for a later tls_register (whose publication initializes
  // every thread, including those alive across the unload). Any thread may
  // retire it. Nonzero only if that published module was removed.
  int (*tls_retire)(int64_t offset, size_t total_size);
};

// The DLL's one export.
typedef const struct gesher_arm64_api* (*gesher_arm64_init_fn)(const struct gesher_arm64_host*);
#define GESHER_ARM64_INIT_SYMBOL "gesher_arm64_init"
#define GESHER_ARM64_DLL "gesher_arm64.dll"

#ifdef __cplusplus
}
#endif
