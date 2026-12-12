// gesher: the loader-side front end to the arm64 translator DLL
// (gesher_arm64.dll, docs/arm64.md, ADR 0047). The ELF loader (compat/elf)
// calls these when it meets an EM_AARCH64 object; they LoadLibrary the DLL on
// first use and forward to its gesher_arm64_api. If the DLL is missing, Available
// is false and loading an arm64 object fails with a clear message.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gesher::arm64 {

// Loads gesher_arm64.dll (once) and exchanges the interface tables. Returns
// false if the DLL or its entry point is missing, or the versions disagree.
bool EnsureLoaded();

// True once EnsureLoaded() has succeeded.
bool Available();

// Registers a mapped guest executable segment [start, start+size).
void AddCode(const void* start, size_t size, const char* name);

// Aborts an unpublished image after IFUNC calls return, before unmapping.
// Retires code classification, translated caches and host-entry bindings.
// This is not dlclose for a successfully loaded library.
void RemoveCode(const void* mapping_base, size_t mapping_size);

// Binds host function `host_fn` (System V) to a guest trampoline: the address
// returned is guest code the guest can call, which marshals into `host_fn`.
// Used for a guest import that resolves to a host (shim) symbol.
void* BindHostFunction(void* host_fn);

// For a library-owned unresolved-symbol stub being freed on load abort only.
// Globally valid shim bindings remain cached for the process lifetime.
void UnbindHostFunction(void* host_fn);

// A System V x86-64 entry point for guest function `fn` (host -> guest): a stub
// host code calls as an ordinary System V function. For init/fini arrays, IFUNC
// resolvers, the JNI natives and callbacks.
void* HostEntry(const void* fn);

// Calls guest function `fn` with up to 8 integer arguments on this thread;
// returns X0. For init functions and IFUNC resolvers during loading.
uint64_t Call(const void* fn, const uint64_t* args, size_t nargs);

// Guest TLS (variant I). Registers a PT_TLS module of `total_size`/`align` and
// returns its offset from the thread pointer, or -1 if the static area is full.
int64_t TlsRegister(size_t total_size, size_t align);
// Makes a relocated pending image available only to its loader thread, so a
// dependent IFUNC can use it before the complete graph is published.
bool TlsPrepare(int64_t offset, const void* image, size_t image_size, size_t total_size);
// Publishes the image to other threads, preserving the prepared owner's writes.
void TlsPublish(int64_t offset, const void* image, size_t image_size, size_t total_size);
// Discards only an unpublished reservation owned by this loader thread. Clear
// the caller's reservation flag on success: its offset can be reused later.
bool TlsRollback(int64_t offset, size_t total_size);
// Retires a published module whose library is being unloaded, before its image
// is unmapped: zeroed in every thread, no longer copied to new threads, its
// range free for a later module. False if no such module was removed.
bool TlsRetire(int64_t offset, size_t total_size);

// Marks host function `fn` as taking a va_list at argument `index`, so the
// guest's AAPCS64 va_list is converted when it calls it (the shim's vsnprintf,
// the JNI bridge's Call*MethodV).
void AddVaListFunction(const void* fn, int index);

// Is `addr` inside a registered guest code region?
bool IsGuestCode(const void* addr);

// The translator's guest definition of libc symbol `name` (an interface whose
// shim version is x86-64-specific: struct stat, epoll_event, syscall numbers,
// setjmp/longjmp, getauxval), or nullptr to use the shim's.
void* GuestSymbol(const char* name);

// The guest TLSDESC resolver for static TLS (descriptor word 1 = TP offset).
void* TlsDescStatic();

// The AT_HWCAP the guest sees: FP, ASIMD, AES, PMULL, SHA1, SHA2, CRC32 and
// CPUID, the translator's own (compat/arm64/dll/translator.h kGuestHwcap):
// getauxval, /proc/self/auxv and IFUNC resolvers all get this value.
constexpr uint64_t kGuestHwcap = 0x8FB;

// Runs a guest executable's _start on this thread with the Linux initial
// stack `block` (argc, argv, envp, auxv; `words` words). Does not return
// unless _start does.
uint64_t RunProgram(const void* entry, const uint64_t* block, size_t words);

// Runs a guest IFUNC resolver with bionic's arm64 arguments; returns X0.
uint64_t CallIfuncResolver(const void* resolver);

}  // namespace gesher::arm64
