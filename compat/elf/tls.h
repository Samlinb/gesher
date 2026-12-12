// gesher ELF loader: thread-local storage for loaded Android objects.
//
// Android x86-64 code reaches thread-locals and the stack-protector cookie
// through %fs (variant II: the thread pointer is the top of the static TLS
// block, thread-locals at negative offsets, bionic's TCB slots at %fs:0, with
// the stack guard at %fs:0x28). Windows keeps no user %fs base, so the loader
// rewrites those accesses to go through %gs (fs_rewrite.h): the thread pointer
// lives in a TlsAlloc slot of the TEB, and the stack guard is NT_TIB.Self.
//
// For every thread that runs loaded code we build a bionic-shaped block: a
// static TLS area reserved below the thread pointer (committed as modules
// need it) and the TCB slots above it. Each PT_TLS module gets a static
// (initial-exec) offset if it fits in the reserve, so R_X86_64_TPOFF64 and
// __tls_get_addr resolve against the same block; a module loaded after
// threads exist is copied into every live thread's block when it is published.
// A module that does not fit is dynamic-only: __tls_get_addr gives each
// thread its own copy on first use, and initial-exec access to it is refused
// at load time. A module retired by its object's unload frees its static
// range and dynamic copies; its id is never reused (TlsRetireModule).
// See docs/decisions/0014-native-libs-fs-base.md.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gesher::elf {

// The PT_TLS of one loaded object.
struct TlsModule {
  bool present = false;
  const void* init_image = nullptr;  // .tdata to copy; .tbss is the rest, zero
  size_t init_size = 0;              // bytes of init_image
  size_t total_size = 0;            // p_memsz: init_size + .tbss
  size_t align = 1;
  size_t module_id = 0;             // 1-based; 0 = unassigned
  int64_t tp_offset = 0;           // offset from the thread pointer (negative)
  bool is_static = false;          // has a tp_offset in every thread's block
  bool ready = false;              // published; cannot be rolled back
};

// Assigns `m` a module id and, if it fits, a static offset from the thread
// pointer (committing the space in every live thread's block). Called once per
// object with PT_TLS, before its relocations.
// executable requires the first static block and a compatible variant-II
// layout, so link-time local-exec offsets address this module unchanged.
bool TlsAssignModule(TlsModule* m, bool executable = false);

// After this object's relocations: make its image available privately to the
// assigning thread, including initial-exec access from a parent's IFUNC. Other
// threads still cannot resolve it. It remains unpublished and rollbackable.
bool TlsPrepareModule(TlsModule* m);

// After every failable step in the load graph succeeds: copies its TLS image
// into other live threads' blocks, preserving private resolver writes on the
// owner. Threads set up later copy the initial image themselves.
// Only the thread that assigned an unpublished module may publish it.
void TlsPublishModule(TlsModule* m);

// Removes an assigned, unpublished module owned by the calling loader thread.
// Invalidates all cached bases, frees its dynamic copies, and reclaims unused
// static space without moving surviving modules. Resets only the assignment
// fields; a retry gets a new module id. Returns false (without changes) for
// unassigned, published, or foreign-thread modules, including repeated rollback.
// Call before destroying the module or unmapping its initialization image.
bool TlsRollbackModule(TlsModule* m);

// Retires a published module whose object is being unloaded (its last
// dlclose), before its initialization image is unmapped: threads set up later
// no longer copy it, its static range is cleared in every live thread's block
// and becomes free for a later module, and every thread's dynamic copy is
// freed. Any thread may retire it. Threads drop their cached addresses for it
// on their next __tls_get_addr; a module id is never reissued, so a reload is
// a new module with fresh TLS in every thread. __tls_get_addr with a retired
// id aborts the process with a diagnostic instead of returning freed memory.
// Resets the assignment fields, as rollback does. Returns false (without
// changes) for an unassigned, unpublished or unknown module.
bool TlsRetireModule(TlsModule* m);

// The thread-pointer offset for R_X86_64_TPOFF64 against `m`.
int64_t TlsTpOffset(const TlsModule& m);

// Builds this thread's TLS block (once) and stores its thread pointer in the
// TEB slot the rewritten code reads. Idempotent. Returns false only if no
// inline TLS slot or memory is available.
bool TlsSetupThread();

// __tls_get_addr: the address of module `module_id`'s variable at `offset` in
// the current thread (setting the thread up if needed). An unpublished module
// is visible only to its assigning loader thread; a retired one (TlsRetireModule)
// ends the process with a diagnostic. The bionic shim exports this to loaded
// code.
void* TlsGetAddr(size_t module_id, size_t offset);

// The TEB offset (0x1480 + 8 * index) of the TlsAlloc slot holding the thread
// pointer, allocating the slot on first use; 0 if none below 64 is free.
uint32_t TlsThreadPointerSlot();

// The calling thread's thread pointer, or 0 if it has no block yet.
uintptr_t TlsCurrentThreadPointer();

}  // namespace gesher::elf
