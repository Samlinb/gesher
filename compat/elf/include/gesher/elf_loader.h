// gesher: an ELF loader for x86-64 Android shared objects on Windows.
//
// Android apps ship their native code as ELF .so files built by the NDK for
// Linux. Windows cannot load them; LoadLibrary wants PE. This loader maps an
// ELF64 x86-64 shared object into memory itself (through gesher-base's mmap /
// mprotect), applies its relocations, resolves its DT_NEEDED dependencies and
// undefined symbols against the bionic shim (compat/bionic) and other loaded
// objects, runs its init arrays, and looks up its exported symbols. The result
// is a handle usable like dlopen's: JNI_OnLoad and Java_* entry points are
// found through Lookup().
//
// See docs/native-libs.md and docs/decisions/0014-native-libs-*.md.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <functional>
#include <string>
#include <vector>

namespace gesher::elf {

// A loaded ELF object. Opaque; created by Load(), owned by the loader.
struct Library;

// Resolves a symbol the loaded object imports but none of the ELF objects on
// its dependency graph define: the bionic shim's libc/libm/libdl/liblog/...
// symbols. Returns the address, or nullptr if unknown.
using SymbolResolver = std::function<void*(const char* name)>;

// Registers the process-wide resolver for symbols not found among loaded ELF
// objects (compat/bionic installs it). Without one, only self-contained
// objects load.
void SetBionicResolver(SymbolResolver resolver);

// Lists every symbol the bionic resolver defines: `fn(name, address)` for each
// (compat/bionic installs it with the resolver). For the arm64 libc.so image
// (compat/arm64/arm64_libc.h), which gives each libc function an arm64 entry.
using SymbolLister = std::function<void(const std::function<void(const char*, void*)>& fn)>;
void SetBionicSymbolLister(SymbolLister lister);
void ForEachBionicSymbol(const std::function<void(const char* name, void* address)>& fn);

// Options for a load.
struct LoadOptions {
  // Default directories for a DT_NEEDED soname, after the requester's RUNPATH.
  // The APK's extracted lib/x86_64 goes here.
  std::vector<std::string> search_paths;
  // The executable's LD_LIBRARY_PATH takes priority over RUNPATH.
  std::vector<std::string> environment_search_paths;
  // When true, missing DT_NEEDED libraries that the bionic resolver can satisfy
  // symbol-by-symbol (libc.so, libm.so, libdl.so, liblog.so, libandroid.so,
  // libc++_shared.so provided by the shim) are not an error.
  bool allow_shimmed_needed = true;
  // When true, an undefined function import that nothing defines is bound to
  // a stub that reports it when called (SetUnresolvedHandler), and an
  // undefined data import to a placeholder in an inaccessible region whose
  // use names the symbol and aborts, instead of failing the load. TLS imports
  // must always resolve.
  bool stub_unresolved_functions = true;
  // Only the initial dynamic executable, before its dependencies. Enables
  // link-time local-exec TLS offsets when its PT_TLS layout is compatible.
  bool main_executable = false;
  // Address space the caller reserved for the object (android_dlopen_ext's
  // ANDROID_DLEXT_RESERVED_ADDRESS / _HINT): with use_reserved, the object's load
  // span (page_end(max p_vaddr + p_memsz) - page_start(min p_vaddr)) must fit
  // in [reserved_addr, reserved_addr + reserved_size), and the object is then
  // loaded with its first page at reserved_addr, its segments mapped
  // MAP_FIXED over the caller's mapping. The reservation stays the caller's:
  // what lies beyond the span is left as it was; pages of the span between
  // segments are PROT_NONE (left as the caller mapped them when the segments
  // are file views, mapped PROT_NONE when they are copied); a failed load
  // maps exactly the ranges it mapped back PROT_NONE instead of unmapping
  // them. An object that does not fit fails the load (reserved_hint false)
  // without touching the reservation, or is loaded elsewhere (reserved_hint
  // true). Only the object named by the load: its dependencies are loaded
  // anywhere. reserved_addr must be page aligned when the object fits (only
  // the span is checked against the end of the address space, not
  // reserved_size), and every mapping the load will make must replace pages
  // of one mapping of the caller's (gesher-base's MAP_FIXED condition);
  // otherwise the load fails before anything is mapped. The object is never
  // unloaded; if the caller unmaps the reservation, ForgetReservedMappings.
  bool use_reserved = false;
  void* reserved_addr = nullptr;
  size_t reserved_size = 0;
  bool reserved_hint = false;
  // FORCE_LOAD can map a new file, but requesting another copy of the same
  // already loaded file is unsupported.
  bool reject_loaded_file = false;
  // For Load(): accept an already-linked instance of the opened file only.
  bool no_load = false;
  // RTLD_NODELETE keeps the group resident (RTLD_GLOBAL alone does not, as in
  // bionic).
  bool keep_resident = false;
};

// Loads the ELF object at `path`. On success returns a handle and runs its
// init functions; on failure returns nullptr and sets *error. The file must be
// an ELF64 little-endian x86-64 ET_DYN object.
Library* Load(const char* path, std::string* error, const LoadOptions& options = {});

// Loads from a buffer already in memory (e.g. a segment read from the APK zip).
// `name` names it for diagnostics and soname matching.
Library* LoadFromMemory(const char* name, const void* data, size_t size, std::string* error,
                        const LoadOptions& options = {});

// Loads the ELF object stored as the `size` bytes at `offset` of the open file
// `fd` (borrowed: the loader uses a duplicate of it, so the file mapped is the
// one the caller examined): a library stored uncompressed in an APK, which
// bionic's linker opens from a "base.apk!/lib/x86_64/libfoo.so" path
// (docs/native-libs.md).
// `offset` must be page aligned (4096); segments are mapped from the file
// there, as from a file of their own, and must lie within the range. The
// object is named by `path` (bionic: the APK's realpath + "!/" + the entry),
// which dladdr and dl_iterate_phdr report and which is its soname unless it
// has a DT_SONAME. A second load of the same `path` returns the same object
// (matched by that string, not by the file's device and inode as bionic
// does); a library of the same base name loaded from elsewhere is a
// different one, in both directions (Load() never returns an object loaded
// by this). A returned object holds a reference, as Load's do (Close
// releases it). `was_loaded`, when given, tells whether the object was
// already loaded (decided under the same lock as the load); with
// options.reject_loaded_file such an object is not returned (FORCE_LOAD),
// and with options.no_load only such an object is (RTLD_NOLOAD).
Library* LoadFileRange(const char* path, int fd, uint64_t offset, uint64_t size,
                       std::string* error, const LoadOptions& options = {},
                       bool* was_loaded = nullptr);
// The object LoadFileRange loaded as `path`, or nullptr (RTLD_NOLOAD,
// ANDROID_DLEXT_FORCE_LOAD).
Library* FindFileRange(const char* path);

// The address of exported symbol `name` in `library` (and its dependencies),
// or nullptr. STT_GNU_IFUNC symbols are resolved to their target.
void* Lookup(Library* library, const char* name);

// Looks up `name` across every loaded ELF object (for RTLD_DEFAULT-style
// lookup, and for the bionic resolver to find symbols one object exports to
// another). nullptr if not found.
void* LookupGlobal(const char* name);

// Resolves `name` through the bionic resolver (SetBionicResolver) alone: the
// host (shim) definition, or nullptr. The arm64 translator wraps some of them.
void* ResolveBionic(const char* name);

// Is `library` an arm64-v8a object (run by the arm64 translator, ADR 0047)?
bool IsAarch64(Library* library);

// Opens an already-linked object by soname, running its
// constructors if they have not started. Returns nullptr on a miss.
Library* OpenLoaded(const char* name, bool keep_resident = false);

// Looks up an already-linked object by soname or file base name without
// starting its constructors.
Library* Find(const char* name);

// The effective SONAME of a loaded object, empty when it has none.
const char* Soname(Library* library);

// Releases one explicit Load/OpenLoaded reference. Runs finalizers and retires
// an unreachable load group when its mapping can be reclaimed safely.
bool Close(Library* library);

// Pins an ELF object named by an address in its mapping, for a runtime-owned
// callback whose lifetime can outlast a public handle. Null when there is no object.
Library* RetainForAddress(const void* address);
void ReleaseLifetimePin(Library* library);
void KeepResidentForAddress(const void* address);

// The ELF object whose mapping contains `address`, for a runtime-owned
// callback whose lifetime can outlast a public handle; null when no object
// contains it. Release each result with ReleaseLifetimePin (null is accepted).
// Here it only names the containing object and does not keep it mapped; a
// loader that retires unreachable objects gives the pin its lifetime meaning.
Library* RetainForAddress(const void* address);
void ReleaseLifetimePin(Library* library);

// The app unmaps or maps over [addr, addr + length) (munmap, MAP_FIXED), which
// it may do with its reservation after dlclose (android_dlopen_ext): an object
// loaded into a reservation there is gone, and is taken out of every list
// (dlsym, dl_iterate_phdr, dladdr, symbol binding of later loads, the arm64
// translator's code ranges) without running any of its code, so no lookup
// reads its unmapped tables. The shim calls it once the operation is sure to be
// carried out (fs_rewrite.cc).
void ForgetReservedMappings(const void* addr, size_t length);

// What dl_iterate_phdr reports for one loaded object.
struct PhdrInfo {
  uintptr_t addr = 0;            // load bias
  const char* name = "";         // soname
  // The file the object was loaded from, made absolute (realpath): what
  // bionic's dl_iterate_phdr gives as dlpi_name. For an object loaded from
  // memory, the name LoadFromMemory was given.
  const char* path = "";
  const void* phdr = nullptr;    // Elf64_Phdr[phnum], inside the mapping
  uint16_t phnum = 0;
  size_t tls_modid = 0;          // 0 when the object has no PT_TLS
  uint64_t adds = 0;             // objects loaded so far (dlpi_adds)
  uint64_t subs = 0;             // objects retired so far (dlpi_subs)
};

// Calls `fn` for each loaded (not closed) object, in load order, until it
// returns a non-zero value, which is returned. 0 if every call returned 0.
int ForEachLoaded(const std::function<int(const PhdrInfo&)>& fn);

// For dladdr: the object containing `addr` and the closest exported symbol at
// or below it. Returns false if `addr` is in no loaded object.
struct AddressInfo {
  const char* soname = "";
  const char* path = "";         // as PhdrInfo::path: bionic's dladdr dli_fname
  void* base = nullptr;          // the mapping's start
  const char* symbol = nullptr;  // nullptr if no symbol covers it
  void* symbol_addr = nullptr;
};
bool FindAddress(const void* addr, AddressInfo* info);

// --- Images the platform builds, and the debug map (docs/arm64.md) -----------
// Adds an arm64 ELF image built in memory (the arm64 libc.so and the main
// program's headers, compat/arm64/arm64_libc.h): an ET_DYN object linked at 0
// whose dynamic section lies in [base, base + size). From then on it is an
// arm64 object like a loaded one, never unloaded: dl_iterate_phdr and dladdr
// report it as `path`, the debug map lists it, and arm64 objects' imports
// bind to its symbols. It is never searched for x86-64 code or by
// LookupGlobal. `first`: list it before every loaded object (libc is loaded
// first on Android). Returns false if the image is malformed.
bool AddPlatformImage(const void* base, size_t size, const char* path, bool first);

// The debug map bionic's dynamic linker keeps for debuggers and for code
// that walks the loaded objects without dl_iterate_phdr: an r_debug (link.h)
// whose r_map lists every arm64 object (the platform images, then each
// loaded arm64 library in load order), each link_map giving its load bias,
// path and dynamic section. Kept up to date on every load and unload under
// the loader lock; readers walk it without one, as with bionic's. Returns the
// r_debug (stable for the process lifetime).
void* DebugMap();
// The debug map's r_brk: the function its writer calls after each change.
void SetDebugMapBreak(uintptr_t r_brk);

// Called (System V ABI, from loaded code) when the object calls a function
// that no loaded object or the shim defines. The loader binds such imports to
// a per-symbol stub that passes the name here, so an object whose unused
// imports are missing still loads. Without a handler the stub aborts.
using UnresolvedHandler = void (*)(const char* name);
void SetUnresolvedHandler(UnresolvedHandler handler);

// Called under the loader lock when a library's code is withdrawn (its last
// close, or its reservation replaced): [base, base + size) names nothing from
// now on, and another library, of either architecture, may be mapped there
// next. For caches keyed by a code address. It must not call the loader.
using UnloadObserver = void (*)(const void* base, size_t size);
void SetUnloadObserver(UnloadObserver observer);

// Per-thread setup: builds this thread's bionic TLS block and stores its
// thread pointer in the TEB slot that the loaded code's rewritten %fs:0
// accesses read (ADR 0014). Call on every thread that will enter loaded native
// code with initial-exec TLS; the stack guard (%fs:0x28, rewritten to the TEB)
// and __tls_get_addr work without it. Safe to call more than once. Returns
// false only if no inline TLS slot or memory is available.
bool SetupThreadTls();

// What the loader's %fs rewrite did to an object (fs_rewrite.h).
struct FsRewriteCounts {
  size_t stack_guard = 0;      // %fs:0x28 -> %gs:0x30
  size_t thread_pointer = 0;   // %fs:0 -> %gs:<TLS slot>
  size_t stubbed = 0;          // %fs:(%reg) replayed out of line
  size_t trapped = 0;          // not rewritable: int3 + diagnostic if reached
  size_t decode_errors = 0;    // bytes skipped while decoding code
  size_t bytes_decoded = 0;
  bool used_unwind_info = false;  // .eh_frame_hdr supplied ranges or boundary anchors
  size_t syscalls = 0;         // raw `syscall` instructions turned into emulated traps
  bool self_unpacking = false; // code unpacked at run time: rewritten on first execution
};
FsRewriteCounts FsRewrites(Library* library);

// --- Raw system calls and code made at run time (ADR 0084) --------------------
// A raw Linux x86-64 system call made by loaded code (a `syscall` instruction
// the loader turned into a trap): `nr` and the six arguments as the kernel
// takes them; returns the kernel's result, or -errno. The bionic shim installs
// it (it maps the call to its own functions); without one every raw system
// call returns -ENOSYS.
using RawSyscallHandler = int64_t (*)(int64_t nr, const int64_t args[6]);
void SetRawSyscallHandler(RawSyscallHandler handler);

// mprotect/mmap/munmap for loaded code (the bionic shim's): as gesher-base's,
// except that pages of a loaded x86-64 object that are made executable are
// kept non-executable until their first execution, when the loader rewrites
// the code then in them (%fs accesses, raw system calls) and gives them the
// requested protection. Same results and errno as mprotect/mmap/munmap.
// `raw_syscall`: the call is a raw system call of loaded code (a packer's
// unpacker); executable memory it maps or protects outside every loaded
// object waits for its first execution too (UPX 5 maps its decompressor from
// a memfd). libc's mmap/mprotect (a JIT's) leave such memory as asked.
int ProtectLoadedMemory(void* addr, size_t len, int prot, bool raw_syscall = false);
// Calls `watch` when loaded code is about to make memory in [lo, hi) writable:
// ProtectLoadedMemory with PROT_WRITE, or MapLoadedMemory with MAP_FIXED over
// it (an inline hook patching code there), before the change. One range at a
// time (the ART symbol layer's code, ADR 0098); a null `watch` removes it.
// `watch` runs on the caller's thread, without the loader's locks held.
using CodeWriteWatch = void (*)();
void WatchCodeWrites(uintptr_t lo, uintptr_t hi, CodeWriteWatch watch);
void* MapLoadedMemory(void* addr, size_t len, int prot, int flags, int fd, int64_t offset,
                      bool raw_syscall = false);
int UnmapLoadedMemory(void* addr, size_t len);
// msync for loaded code: also writes back the private copies made of shared
// file mappings gesher-base cannot place (MapLoadedMemory), as munmap does.
int SyncLoadedMemory(void* addr, size_t len, int flags);

// __tls_get_addr's worker: the address of loaded module `module_id`'s TLS
// variable at `offset` in the current thread. The bionic shim wraps this as the
// System V __tls_get_addr the loaded code calls for general-dynamic TLS.
void* TlsGetAddr(size_t module_id, size_t offset);

// --- Executables (docs/exec.md) ----------------------------------------------
// An Android executable is a PIE: an ET_DYN object with PT_INTERP
// (/system/bin/linker64) whose entry point is the NDK's _start. Load() maps it
// like a shared object; the launcher (compat/elf/exec) then enters it.

// What a launcher needs to start a loaded executable at its entry point.
struct ExecutableInfo {
  void* entry = nullptr;        // e_entry + load bias (_start); null if e_entry is 0
  const void* phdr = nullptr;   // Elf64_Phdr[phnum] inside the mapping (AT_PHDR)
  uint16_t phnum = 0;           // AT_PHNUM
  void* base = nullptr;         // the mapping's start
  bool has_interp = false;      // PT_INTERP present: built as an executable
  bool aarch64 = false;         // an arm64-v8a program: entered through the translator
};
// Fills `info` for `library`; false if `library` is null.
bool GetExecutableInfo(Library* library, ExecutableInfo* info);

// The (argc, argv, envp) that init functions (DT_PREINIT_ARRAY, DT_INIT,
// DT_INIT_ARRAY) are called with from now on, as bionic's linker calls them.
// Until this is called they get argc 0 and null argv/envp. The arrays must
// outlive every later load.
void SetInitArguments(int argc, char** argv, char** envp);

}  // namespace gesher::elf
