// gesher: the ELF loader (gesher/elf_loader.h). See docs/native-libs.md.

#include <gesher/elf_loader.h>

#include <elf.h>
#include <link.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <io.h>

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

#include <gesher/application_target_sdk.h>
#include <gesher/arm64_runtime.h>
// The fork set (gesher/fork.h); a host test that compiles this file alone
// supplies a stub of it, or none.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif

#include "fs_rewrite.h"
#include "tls.h"

// Whether gesher-base's mmap is placeholder-based (compat/posix/src/mman.cc):
// MAP_FIXED file views inside a reservation, executable file views.
extern "C" int gesher_mmap_placeholders(void);
// Whether mmap(addr, length, ..., MAP_PRIVATE | MAP_FIXED, ...) replaces only
// gesher-base's own mappings there (compat/posix/src/mman.cc).
extern "C" int gesher_mmap_fixed_replaces(const void* addr, size_t length);

// DT_RELR's entry type; this elf.h predates it.
using Elf64_Relr = uint64_t;

// Android's own dynamic tags: packed relocations (lld/relocation_packer
// --pack-dyn-relocs=android, "APS2") and the pre-standard RELR tags.
#ifndef DT_ANDROID_RELA
#define DT_ANDROID_RELA 0x60000011
#endif
#ifndef DT_ANDROID_RELASZ
#define DT_ANDROID_RELASZ 0x60000012
#endif
#ifndef DT_ANDROID_RELR
#define DT_ANDROID_RELR 0x6fffe000
#endif
#ifndef DT_ANDROID_RELRSZ
#define DT_ANDROID_RELRSZ 0x6fffe001
#endif

// AArch64 e_machine and relocations (this elf.h defines most, but guard each
// in case the toolchain's headers differ).
#ifndef EM_AARCH64
#define EM_AARCH64 183
#endif
#ifndef R_AARCH64_ABS64
#define R_AARCH64_ABS64 257
#endif
#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT 1025
#endif
#ifndef R_AARCH64_JUMP_SLOT
#define R_AARCH64_JUMP_SLOT 1026
#endif
#ifndef R_AARCH64_RELATIVE
#define R_AARCH64_RELATIVE 1027
#endif
#ifndef R_AARCH64_TLS_TPREL64
#define R_AARCH64_TLS_TPREL64 1030
#endif
#ifndef R_AARCH64_TLSDESC
#define R_AARCH64_TLSDESC 1031
#endif
#ifndef R_AARCH64_IRELATIVE
#define R_AARCH64_IRELATIVE 1032
#endif

// Loaded Android code is System V ABI on x86-64 (docs/decisions/0006-managed-abi.md), so
// every call into it (init, ifunc resolvers) goes through a sysv_abi pointer.
// On AArch64, AAPCS64 is the standard calling convention for both guest and host.
#if defined(__x86_64__)
#define SYSV __attribute__((sysv_abi))
#elif defined(__aarch64__)
#define SYSV
#endif

namespace gesher::elf {

namespace {

constexpr size_t kPageSize = 0x1000;

size_t PageDown(size_t v) { return v & ~(kPageSize - 1); }
size_t PageUp(size_t v) { return (v + kPageSize - 1) & ~(kPageSize - 1); }

// The GNU hash of a symbol name (DT_GNU_HASH).
uint32_t GnuHash(const char* name) {
  uint32_t h = 5381;
  for (const uint8_t* p = reinterpret_cast<const uint8_t*>(name); *p != 0; ++p) {
    h += (h << 5) + *p;
  }
  return h;
}

// The System V hash of a symbol name (DT_HASH).
uint32_t SysvHash(const char* name) {
  uint32_t h = 0, g;
  for (const uint8_t* p = reinterpret_cast<const uint8_t*>(name); *p != 0; ++p) {
    h = (h << 4) + *p;
    g = h & 0xf0000000;
    if (g != 0) h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

}  // namespace

struct ImageIdentity {
  uint64_t volume;
  uint64_t index[2];
  bool wide;
  bool operator==(const ImageIdentity&) const = default;
};

// A loaded object. File-backed objects keep the identity of the opened file.
struct Library {
  std::string name;       // file base name or given name
  std::string soname;     // DT_SONAME, or a basename for legacy targets
  std::string path;       // the file's absolute path (realpath), else name
  std::optional<ImageIdentity> file_id;
  uint8_t* base = nullptr;   // where the first PT_LOAD landed
  uint8_t* load_bias = nullptr;  // base - first PT_LOAD p_vaddr
  size_t map_size = 0;       // total reserved span
  // [base, base + map_size) is part of the caller's reservation
  // (LoadOptions::reserved_addr): given back PROT_NONE, never unmapped.
  bool mapped_by_caller = false;
  // The parts of the caller's reservation this load mapped over ([start,
  // length)), each given back PROT_NONE when the load fails or the object is
  // unloaded (GiveBackCallerRanges). Pages between segments are left alone.
  std::vector<std::pair<uint8_t*, size_t>> caller_ranges;
  // The caller unmapped or mapped over its reservation while it was loaded
  // (ForgetReservedMappings): no longer listed; the handle stays valid memory
  // but finds nothing. Read without g_mutex by ForEachLoaded.
  std::atomic<bool> retired{false};
  // dl_iterate_phdr callbacks running for it now (ForEachLoaded), which an
  // unmap of its reservation waits for (ForgetReservedMappings).
  std::atomic<int> in_callback{0};
  // A loader-owned copy of a reserved object's TLS initialization image
  // (TlsModule::init_image points here, not into the mapping), so threads
  // made after the caller unmapped the reservation still initialize its TLS.
  std::unique_ptr<uint8_t[]> tls_image_copy;
  bool is_closed = false;
  bool is_closing = false;  // finalizers claimed, still visible until they finish
  bool keep_resident = false;
  // Why it is never unloaded (RTLD_NODELETE, DF_1_NODELETE, the main
  // executable, a process-lifetime callback, a fork), for GESHER_TRACE_DL.
  const char* resident_reason = nullptr;
  bool reclaim_when_idle = false;
  size_t open_references = 0;
  size_t lifetime_pins = 0;
  uint64_t init_order = 0;
  Library* load_group_root = nullptr;
  std::vector<Library*> relocation_dependencies;
  bool is_aarch64 = false;   // EM_AARCH64: translated guest code (ADR 0047)
  // An image the platform built in memory (AddPlatformImage): found only by
  // arm64 objects' imports and by address, never by name or LookupGlobal.
  bool platform_image = false;
  // Its entry in the debug map (DebugMap), while it is listed there.
  struct link_map* debug_entry = nullptr;
  bool relocation_global = false;  // DF_1_GLOBAL or the main executable
  bool symbolic_lookup = false;    // DT_SYMBOLIC or DF_SYMBOLIC
  // Loaded from a range of a file (LoadFileRange: a library stored in an
  // APK, "base.apk!/lib.so"): known by its whole path, never by a file base name.
  bool from_file_range = false;

  // Dynamic section data (pointers into the mapping).
  const Elf64_Sym* symtab = nullptr;
  const char* strtab = nullptr;
  size_t strtab_size = 0;

  // GNU hash.
  bool has_gnu_hash = false;
  uint32_t gnu_nbucket = 0;
  uint32_t gnu_symndx = 0;     // first symbol covered by the hash
  uint32_t gnu_maskwords = 0;
  uint32_t gnu_shift2 = 0;
  const uint64_t* gnu_bloom = nullptr;
  const uint32_t* gnu_buckets = nullptr;
  const uint32_t* gnu_chain = nullptr;

  // SysV hash (fallback, and it gives the symbol count).
  bool has_sysv_hash = false;
  uint32_t sysv_nbucket = 0;
  uint32_t sysv_nchain = 0;     // == number of symbols
  const uint32_t* sysv_buckets = nullptr;
  const uint32_t* sysv_chain = nullptr;

  // Relocations.
  const Elf64_Rela* rela = nullptr;
  size_t rela_count = 0;
  const Elf64_Rela* jmprel = nullptr;
  size_t jmprel_count = 0;
  const Elf64_Relr* relr = nullptr;
  size_t relr_count = 0;
  const uint8_t* android_rela = nullptr;  // DT_ANDROID_RELA: packed (APS2)
  size_t android_rela_size = 0;

  // Init/fini. System V, like all loaded code.
  void (SYSV* init_func)() = nullptr;
  void (SYSV* fini_func)() = nullptr;
  void (SYSV** init_array)() = nullptr;
  size_t init_array_count = 0;
  void (SYSV** fini_array)() = nullptr;
  size_t fini_array_count = 0;
  bool init_done = false;
  // DT_PREINIT_ARRAY: only executables have one.
  void (SYSV** preinit_array)() = nullptr;
  size_t preinit_array_count = 0;

  // e_entry + load bias (executables: _start), and whether PT_INTERP exists.
  void* entry = nullptr;
  bool has_interp = false;
  bool text_relocations = false;

  // TLS (PT_TLS).
  TlsModule tls{};

  // What the %fs rewrite did (fs_rewrite.h).
  FsRewriteStats fs{};
  std::unique_ptr<FsRewriteRegistration> rewrite_registration;
  bool guest_code_registered = false;

  // The program headers inside the mapping, for dl_iterate_phdr.
  const Elf64_Phdr* phdr = nullptr;
  uint16_t phnum = 0;

  // LoadOptions::stub_unresolved_functions for this load.
  bool stub_unresolved = true;

  // Load time only: what of the mapping is writable now (page-rounded
  // [start, end) ranges), and the pages of read-only segments made writable
  // since (EnsureWritable). The final protections come from the program
  // headers (ProtectSegments).
  std::vector<std::pair<uintptr_t, uintptr_t>> writable;
  std::set<uintptr_t> made_writable;
  const Elf64_Phdr* file_phdr = nullptr;  // the program headers in the file image
  uint16_t file_phnum = 0;
  bool overlapping_load_pages = false;

  std::vector<std::string> needed;
  std::vector<Library*> dependencies;
  // Only the loading thread can see this private relocation scope. It is
  // cleared before publishing the completed graph.
  const std::vector<Library*>* load_scope = nullptr;
  const std::vector<Library*>* pending_globals = nullptr;

  // Unresolved-import diagnostics have the same lifetime as this object.
  // In particular, no process-global stub may retain its unmapped strtab.
  std::vector<uint8_t*> unresolved_pages;
  size_t unresolved_page_used = 0;
  std::vector<void*> unresolved_functions;
  uint8_t* unresolved_data = nullptr;
  std::vector<const char*> unresolved_data_names;
  // Relocation time only: the stubbed-import notes, written together (Relocate).
  std::string load_notes;
};

namespace {

// Adds a line to the object's stubbed-import notes.
[[gnu::format(printf, 2, 3)]] void NoteLoad(Library* lib, const char* format, ...) {
  char line[512];
  va_list args;
  va_start(args, format);
  const int n = std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  if (n > 0) lib->load_notes.append(line, std::min<size_t>(static_cast<size_t>(n), sizeof(line) - 1));
}

}  // namespace

namespace {

// Like bionic's recursive dlopen lock: serialize complete load operations,
// while constructors and IFUNC callbacks may re-enter on the same thread.
// A recursive mutex that knows whether the calling thread holds it
// (ForgetReservedMappings must not wait for other threads while it does).
//
// A fork (gesher/fork.h) needs the loader's tables consistent, not the whole
// operation finished: bionic's fork does not wait for dlopen at all. While
// the holder runs application code (AppCode: constructors, finalizers) the
// tables are complete, and that code may wait for another thread that forks
// (a constructor that joins a thread calling fork). So the fork set holds
// `busy_`, which the holder of `mutex_` keeps except while application code
// runs; a re-entry from that code takes it again at its own depth.
class LoaderMutex {
 public:
  void lock() {
    mutex_.lock();
    ++held_;
    if (busy_from_ == 0) {
      busy_.lock();
      busy_from_ = held_;
    }
  }
  void unlock() {
    if (busy_from_ == held_) {
      busy_from_ = 0;
      busy_.unlock();
    }
    --held_;
    mutex_.unlock();
  }
  static bool HeldByThisThread() { return held_ > 0; }

  // Gives up every level this thread holds, for a wait that must not hold the
  // loader (WaitForCollectionLocked), and takes them back as they were, outer
  // AppCode frames included.
  struct Held {
    int depth;
    int busy_from;
  };
  Held UnlockAll() {
    const Held held{held_, busy_from_};
    if (busy_from_ != 0) {
      busy_from_ = 0;
      busy_.unlock();
    }
    for (int i = 0; i < held.depth; ++i) mutex_.unlock();
    held_ = 0;
    return held;
  }
  void Relock(Held held) {
    for (int i = 0; i < held.depth; ++i) mutex_.lock();
    held_ = held.depth;
    if (held.busy_from != 0) {
      busy_.lock();
      busy_from_ = held.busy_from;
    }
  }

  // Application code called under the lock (the tables are complete): a
  // fork from another thread may run meanwhile. IFUNC resolvers are not
  // released so: they run in the middle of relocation, and a resolver that
  // waits for a thread calling fork() still holds that fork off.
  class AppCode {
   public:
    explicit AppCode(LoaderMutex& m) : m_(m), from_(busy_from_) {
      if (from_ == 0) return;
      busy_from_ = 0;
      m_.busy_.unlock();
    }
    ~AppCode() {
      if (from_ == 0) return;
      m_.busy_.lock();
      busy_from_ = from_;
    }
    AppCode(const AppCode&) = delete;
    AppCode& operator=(const AppCode&) = delete;

   private:
    LoaderMutex& m_;
    const int from_;
  };

  // The fork set's operations. The forking thread may itself be inside the
  // loader (an IFUNC resolver): it already excludes every other thread then.
  // While a fork holds the set, its own thread must not lock() this (busy_ is
  // not recursive, and mutex_ may be another thread's, in a constructor):
  // the fork path and the Child callbacks never enter the loader.
  bool TryForFork() {
    fork_self_ = busy_from_ != 0;
    return fork_self_ || busy_.try_lock();
  }
  void UnlockForFork() {
    if (!fork_self_) busy_.unlock();
    fork_self_ = false;
  }
  // The child has the forking thread only. `mutex_` may be held by a parent
  // thread that is running a constructor: the child's copy is made anew,
  // held by this thread at its own depth (outer frames of a fork from a
  // constructor release it normally). `busy_` is this thread's as it was.
  void ChildAfterFork() {
    new (&mutex_) std::recursive_mutex();
    for (int i = 0; i < held_; ++i) mutex_.lock();
    new (&busy_) std::mutex();
    if (fork_self_) busy_.lock();
    fork_self_ = false;
  }

 private:
  std::recursive_mutex mutex_;
  std::mutex busy_;
  bool fork_self_ = false;  // the current fork round's thread holds busy_
  static thread_local int held_;
  static thread_local int busy_from_;  // the depth that took busy_; 0: not held
};
thread_local int LoaderMutex::held_ = 0;
thread_local int LoaderMutex::busy_from_ = 0;
LoaderMutex g_mutex;
std::vector<Library*>& Loaded() {
  static std::vector<Library*> v;
  return v;
}
// DF_1_GLOBAL objects in publication order, with each graph in DT_NEEDED
// breadth-first order. As with Loaded(), all access is under g_mutex.
std::vector<Library*>& RelocationGlobals() {
  static std::vector<Library*> libraries;
  return libraries;
}
SymbolResolver g_resolver;
SymbolLister g_lister;
uint64_t g_load_count = 0;  // under g_mutex
uint64_t g_init_order = 0;   // under g_mutex
uint64_t g_unload_count = 0; // under g_mutex
bool g_closes_pending = false;
void CollectClosedGroups();
void ReclaimRetiredImage(Library* library);
UnresolvedHandler g_unresolved_handler = nullptr;
std::atomic<UnloadObserver> g_unload_observer{nullptr};
// Addresses whose library must stay resident (KeepResidentForAddress). Their
// own lock: a registration never waits for the loader lock, which a
// constructor may hold while it waits for the registering thread.
std::mutex g_resident_mutex;
std::vector<const void*> g_resident_addresses;  // under g_resident_mutex
// A collection (CollectClosedGroups) runs finalizers and unmaps under g_mutex.
// The thread running it is the closer; another thread's open waits for the
// collection to finish (WaitForCollectionLocked) and then loads a fresh copy.
bool g_collecting_closes = false;  // under g_mutex
thread_local bool t_collecting_closes = false;
std::mutex g_collection_mutex;
std::condition_variable g_collection_cv;
uint64_t g_collections_finished = 0;  // under g_collection_mutex

bool TraceDl() {
  static const bool on = std::getenv("GESHER_TRACE_DL") != nullptr;
  return on;
}
// dl_iterate_phdr callbacks running on this thread (ForEachLoaded): an unmap
// from inside one does not wait for other callbacks.
thread_local int t_callback_depth = 0;
// The reserved objects this thread's running callbacks are for, innermost
// last, each with how many nested callbacks in a row are for it
// (CallbackScope): a forked child keeps only the forking thread's callbacks
// counted in Library::in_callback (ElfForkChild). Nesting on one object takes
// one entry at any depth; only more than this many alternations between
// objects go unlisted (then the child counts fewer, never more: its
// decrements stop at zero, so nothing waits for ever).
struct CallbackEntry {
  Library* lib;
  int count;
};
constexpr int kCallbackStack = 64;
thread_local CallbackEntry t_callback_libs[kCallbackStack];
thread_local int t_callback_libs_count = 0;
// Callbacks running for reserved objects end here (Library::in_callback).
std::mutex g_callbacks_mutex;
std::condition_variable g_callbacks_cv;

// Objects loaded into a caller's reservation and still listed: [base, base +
// map_size). munmap and MAP_FIXED of the app look here (ForgetReservedMappings)
// without taking g_mutex.
std::mutex g_reserved_mutex;
std::vector<Library*> g_reserved_objects;
std::atomic<size_t> g_reserved_count{0};

// Opt-in load-time metadata lets a later raw fatal PC be resolved offline.
// Do not call FindAddress from a fault handler: the interrupted thread may
// already hold g_mutex. No process memory, arguments or app payload is logged.
void TraceMapping(const Library& lib) {
  static const bool enabled = [] {
    const char* value = std::getenv("GESHER_TRACE_ELF_MAPPINGS");
    return value != nullptr && std::strcmp(value, "1") == 0;
  }();
  if (!enabled) return;
  const char* basename = lib.name.c_str();
  for (const char* p = basename; *p != '\0'; ++p) {
    if (*p == '/' || *p == '\\') basename = p + 1;
  }
  char name[129];
  size_t length = 0;
  while (basename[length] != '\0' && length < sizeof(name) - 1) {
    unsigned char c = basename[length];
    name[length++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '+' || c == '-')
                        ? c : '_';
  }
  if (length == 0) name[length++] = '_';
  name[length] = '\0';
  std::fprintf(stderr,
               "gesher-elf-map: pid=%lu abi=%s base=0x%llx bias=0x%llx span=0x%llx name=%s\n",
               GetCurrentProcessId(), lib.is_aarch64 ? "arm64-v8a" : "x86_64",
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(lib.base)),
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(lib.load_bias)),
               static_cast<unsigned long long>(lib.map_size), name);
  std::fflush(stderr);  // initializers/IFUNC resolvers can fault before load returns
}

// --- stubs for unresolved function imports ---------------------------------

// Called by a stub, System V, with the symbol's name.
void SYSV UnresolvedCalled(const char* name) {
  if (g_unresolved_handler != nullptr) g_unresolved_handler(name);
  std::fprintf(stderr, "gesher elf: called unresolved function '%s'\n", name);
  std::fflush(stderr);
  std::abort();
}

// A stub is `mov rdi, imm64(name); mov rax, imm64(UnresolvedCalled); jmp rax`.
constexpr size_t kStubSize = 32;
constexpr size_t kStubPageSize = kPageSize;

void* MakeUnresolvedStub(Library* lib, const char* name) {
  if (lib->unresolved_pages.empty() || lib->unresolved_page_used + kStubSize > kStubPageSize) {
    auto* page = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kStubPageSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (page == nullptr) return nullptr;
    lib->unresolved_pages.push_back(page);
    lib->unresolved_page_used = 0;
  }
  uint8_t* p = lib->unresolved_pages.back() + lib->unresolved_page_used;
  lib->unresolved_page_used += kStubSize;
  // The owning library withdraws translator bindings and frees these stubs
  // before releasing the strtab mapping on an aborted load.
  uint64_t name_ptr = reinterpret_cast<uint64_t>(name);
  uint64_t target = reinterpret_cast<uint64_t>(&UnresolvedCalled);
  p[0] = 0x48; p[1] = 0xBF;  // mov rdi, imm64
  std::memcpy(p + 2, &name_ptr, 8);
  p[10] = 0x48; p[11] = 0xB8;  // mov rax, imm64
  std::memcpy(p + 12, &target, 8);
  p[20] = 0xFF; p[21] = 0xE0;  // jmp rax
  FlushInstructionCache(GetCurrentProcess(), p, kStubSize);
  lib->unresolved_functions.push_back(p);
  return p;
}

// --- placeholders for unresolved data imports ---------------------------------
// A data import nothing defines (an object the shim lacks) is bound to its own
// slot in a reserved, inaccessible region instead of failing the load, so an
// object whose missing data is never touched still loads. Touching it faults;
// the handler below names the symbol and aborts.
constexpr size_t kDataSlot = 256;
constexpr size_t kDataRegionSize = size_t{1} << 20;  // 4096 slots
std::mutex g_data_mutex;
std::vector<Library*> g_data_owners;
std::once_flag g_data_handler_once;

LONG CALLBACK UnresolvedDataHandler(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD* r = info->ExceptionRecord;
  if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  auto addr = static_cast<uintptr_t>(r->ExceptionInformation[1]);
  std::string name;
  size_t offset = 0;
  {
    std::lock_guard<std::mutex> lock(g_data_mutex);
    for (Library* lib : g_data_owners) {
      auto base = reinterpret_cast<uintptr_t>(lib->unresolved_data);
      if (addr < base || addr >= base + kDataRegionSize) continue;
      size_t slot = (addr - base) / kDataSlot;
      name = slot < lib->unresolved_data_names.size() ? lib->unresolved_data_names[slot] : "?";
      offset = (addr - base) % kDataSlot;
      break;
    }
  }
  if (name.empty()) return EXCEPTION_CONTINUE_SEARCH;
  std::fprintf(stderr,
               "gesher elf: loaded code accessed data symbol '%s' (+%zu), which nothing "
               "defines (the bionic shim lacks it)\n",
               name.c_str(), offset);
  std::fflush(stderr);
  std::abort();
}

void* MakeUnresolvedData(Library* lib, const char* name) {
  std::lock_guard<std::mutex> lock(g_data_mutex);
  if (lib->unresolved_data == nullptr) {
    lib->unresolved_data = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kDataRegionSize, MEM_RESERVE, PAGE_NOACCESS));
    if (lib->unresolved_data == nullptr) return nullptr;
    g_data_owners.push_back(lib);
    std::call_once(g_data_handler_once, [] { AddVectoredExceptionHandler(1, UnresolvedDataHandler); });
  }
  const size_t used = lib->unresolved_data_names.size() * kDataSlot;
  if (used + kDataSlot > kDataRegionSize) return nullptr;
  void* p = lib->unresolved_data + used;
  lib->unresolved_data_names.push_back(name);
  return p;
}

bool SymbolDefined(const Elf64_Sym* sym) {
  return sym->st_shndx != SHN_UNDEF;
}

// Finds a symbol by name defined in `lib`. Returns the Elf64_Sym or nullptr.
const Elf64_Sym* FindDefinedSymbol(const Library* lib, const char* name, uint32_t gnu_hash,
                                   uint32_t sysv_hash) {
  if (lib->has_gnu_hash) {
    // Bloom filter.
    uint32_t h1 = gnu_hash;
    uint32_t word = (h1 / 64) & (lib->gnu_maskwords - 1);
    uint64_t mask = (uint64_t{1} << (h1 % 64)) |
                    (uint64_t{1} << ((h1 >> lib->gnu_shift2) % 64));
    if ((lib->gnu_bloom[word] & mask) != mask) return nullptr;

    uint32_t n = lib->gnu_buckets[h1 % lib->gnu_nbucket];
    if (n < lib->gnu_symndx) return nullptr;
    const uint32_t* chain = lib->gnu_chain;
    for (;; ++n) {
      uint32_t ch = chain[n - lib->gnu_symndx];
      if (((ch ^ h1) >> 1) == 0) {
        const Elf64_Sym* sym = &lib->symtab[n];
        if (SymbolDefined(sym) && std::strcmp(lib->strtab + sym->st_name, name) == 0) {
          return sym;
        }
      }
      if (ch & 1) break;
    }
    return nullptr;
  }
  if (lib->has_sysv_hash) {
    for (uint32_t n = lib->sysv_buckets[sysv_hash % lib->sysv_nbucket]; n != STN_UNDEF;
         n = lib->sysv_chain[n]) {
      const Elf64_Sym* sym = &lib->symtab[n];
      if (SymbolDefined(sym) && std::strcmp(lib->strtab + sym->st_name, name) == 0) {
        return sym;
      }
    }
  }
  return nullptr;
}

// Resolves an IFUNC: the symbol value is a resolver function returning the real
// address; it uses System V, like all loaded code.
void* ResolveIfunc(void* addr) {
  using Resolver = void* (SYSV*)();
  return reinterpret_cast<Resolver>(addr)();
}

// The address of a defined symbol, resolving IFUNCs. For a guest aarch64
// object the IFUNC resolver is guest code, run through the translator.
void* SymbolAddress(const Library* lib, const Elf64_Sym* sym) {
  void* addr = lib->load_bias + sym->st_value;
  if (ELF64_ST_TYPE(sym->st_info) == STT_GNU_IFUNC) {
    if (lib->is_aarch64) {
      addr = reinterpret_cast<void*>(gesher::arm64::CallIfuncResolver(addr));
    } else {
      addr = ResolveIfunc(addr);
    }
  }
  return addr;
}

// --- The debug map (DebugMap) ------------------------------------------------
// bionic's struct r_debug (link.h, LP64). All writes are under g_mutex; an
// entry is filled in before it is linked, so a reader that walks the list
// without the lock (as on bionic) sees complete entries.
struct DebugMapHead {
  int32_t r_version;
  struct link_map* r_map;
  uintptr_t r_brk;
  int32_t r_state;  // RT_CONSISTENT, RT_ADD, RT_DELETE
  uintptr_t r_ldbase;
};
static_assert(offsetof(DebugMapHead, r_map) == 8 && offsetof(DebugMapHead, r_brk) == 16 &&
              offsetof(DebugMapHead, r_state) == 24 && offsetof(DebugMapHead, r_ldbase) == 32);
constexpr int32_t kRtConsistent = 0, kRtAdd = 1, kRtDelete = 2;
DebugMapHead g_debug_map = {1, nullptr, 0, kRtConsistent, 0};
// Entries taken out of the list, for reuse: a reader still on one when it is
// unlinked reads a valid entry (bionic frees it). Their names stay too.
std::vector<struct link_map*> g_debug_free;
std::set<std::string> g_debug_names;

const void* DynamicSection(const Library* lib) {
  for (uint16_t i = 0; i < lib->phnum; ++i) {
    if (lib->phdr[i].p_type == PT_DYNAMIC) return lib->load_bias + lib->phdr[i].p_vaddr;
  }
  return nullptr;
}

// Allocates what listing `lib` takes (an entry and its name), so that
// DebugMapAddLocked itself does not allocate: it runs where a load has no
// recoverable step left.
void DebugMapReserveLocked(const Library* lib) {
  if (!lib->is_aarch64 || lib->phdr == nullptr) return;
  g_debug_names.insert(lib->path);
  g_debug_free.push_back(new struct link_map());
}

// Lists an arm64 object, at the head (`first`) or the tail.
void DebugMapAddLocked(Library* lib, bool first) {
  if (!lib->is_aarch64 || lib->debug_entry != nullptr || lib->phdr == nullptr) return;
  struct link_map* entry;
  if (g_debug_free.empty()) {
    entry = new struct link_map();
  } else {
    entry = g_debug_free.back();
    g_debug_free.pop_back();
  }
  entry->l_addr = reinterpret_cast<ElfW(Addr)>(lib->load_bias);
  entry->l_name = const_cast<char*>(g_debug_names.insert(lib->path).first->c_str());
  entry->l_ld = static_cast<ElfW(Dyn)*>(const_cast<void*>(DynamicSection(lib)));
  g_debug_map.r_state = kRtAdd;
  if (first || g_debug_map.r_map == nullptr) {
    entry->l_prev = nullptr;
    entry->l_next = g_debug_map.r_map;
    std::atomic_thread_fence(std::memory_order_release);
    if (entry->l_next != nullptr) entry->l_next->l_prev = entry;
    g_debug_map.r_map = entry;
  } else {
    struct link_map* tail = g_debug_map.r_map;
    while (tail->l_next != nullptr) tail = tail->l_next;
    entry->l_next = nullptr;
    entry->l_prev = tail;
    std::atomic_thread_fence(std::memory_order_release);
    tail->l_next = entry;
  }
  g_debug_map.r_state = kRtConsistent;
  lib->debug_entry = entry;
}

void DebugMapRemoveLocked(Library* lib) {
  struct link_map* entry = lib->debug_entry;
  if (entry == nullptr) return;
  g_debug_map.r_state = kRtDelete;
  if (entry->l_prev != nullptr) {
    entry->l_prev->l_next = entry->l_next;
  } else {
    g_debug_map.r_map = entry->l_next;
  }
  if (entry->l_next != nullptr) entry->l_next->l_prev = entry->l_prev;
  g_debug_map.r_state = kRtConsistent;
  lib->debug_entry = nullptr;
  g_debug_free.push_back(entry);
}

Library* FindLocked(const std::string& name) {
  for (Library* lib : Loaded()) {
    if (lib->platform_image) continue;
    if (lib->soname == name || lib->name == name) return lib;
  }
  return nullptr;
}

Library* FindSoname(const std::vector<Library*>& libraries, const std::string& name) {
  if (name.empty()) return nullptr;
  for (Library* lib : libraries) {
    if (lib->platform_image) continue;
    if (lib->soname == name) return lib;
  }
  return nullptr;
}

Library* FindFile(const std::vector<Library*>& libraries, const ImageIdentity& id) {
  for (Library* lib : libraries) {
    if (lib->file_id == id) return lib;
  }
  return nullptr;
}

// Looks up `name` as exported by any loaded object. Fills *out_lib/*out_sym.
// `arch` limits the search to x86-64 (0) or arm64 (1) objects, so a guest
// object never binds to host code and vice versa (ADR 0047); -1 is any.
void* LookupGlobalLocked(const char* name, const Library** out_lib, const Elf64_Sym** out_sym,
                         int arch = -1) {
  uint32_t gh = GnuHash(name), sh = SysvHash(name);
  for (Library* lib : Loaded()) {
    if (lib->is_closed) continue;
    if (arch >= 0 && lib->is_aarch64 != (arch == 1)) continue;
    if (arch < 0 && lib->platform_image) continue;
    const Elf64_Sym* sym = FindDefinedSymbol(lib, name, gh, sh);
    if (sym != nullptr && ELF64_ST_BIND(sym->st_info) != STB_LOCAL) {
      if (out_lib) *out_lib = lib;
      if (out_sym) *out_sym = sym;
      return SymbolAddress(lib, sym);
    }
  }
  return nullptr;
}

struct ResolvedSymbol {
  void* address = nullptr;
  const Library* lib = nullptr;   // nullptr for a shim symbol
  const Elf64_Sym* sym = nullptr;
  bool found = false;
};

// The explicit ELF global group precedes the ordinary dependency search.
// Android's relocation group uses DF_1_GLOBAL, independent of the RTLD_GLOBAL
// dlopen flag. Keep the existing fallback for the shim and its callers.
ResolvedSymbol ResolveForReloc(Library* lib, const Elf64_Sym* reference) {
  if (reference->st_shndx != SHN_UNDEF &&
      (ELF64_ST_BIND(reference->st_info) == STB_LOCAL ||
       ELF64_ST_VISIBILITY(reference->st_other) != STV_DEFAULT)) {
    return {SymbolAddress(lib, reference), lib, reference, true};
  }
  const char* name = lib->strtab + reference->st_name;
  const uint32_t gh = GnuHash(name), sh = SysvHash(name);
  auto lookup = [&](Library* candidate) -> ResolvedSymbol {
    if (candidate->is_closed || candidate->is_closing ||
        candidate->is_aarch64 != lib->is_aarch64) return {};
    const Elf64_Sym* symbol = FindDefinedSymbol(candidate, name, gh, sh);
    if (symbol == nullptr || ELF64_ST_BIND(symbol->st_info) == STB_LOCAL) return {};
    // The existing fallback can bind an object outside DT_NEEDED. Preserve
    // that provider while the relocation can still be called or read.
    if (candidate != lib &&
        std::find(lib->relocation_dependencies.begin(), lib->relocation_dependencies.end(),
                  candidate) == lib->relocation_dependencies.end()) {
      lib->relocation_dependencies.push_back(candidate);
    }
    return {SymbolAddress(candidate, symbol), candidate, symbol, true};
  };
  if (lib->symbolic_lookup) {
    if (auto self = lookup(lib); self.found) return self;
  }
  for (Library* candidate : RelocationGlobals()) {
    if (auto result = lookup(candidate); result.found) return result;
  }
  if (lib->pending_globals != nullptr) {
    for (Library* candidate : *lib->pending_globals) {
      if (auto result = lookup(candidate); result.found) return result;
    }
  }
  if (auto self = lookup(lib); self.found) return self;
  for (Library* dependency : lib->dependencies) {
    if (auto result = lookup(dependency); result.found) return result;
  }
  for (Library* candidate : Loaded()) {
    if (auto result = lookup(candidate); result.found) return result;
  }
  // Siblings and transitive dependencies are prepared together but are not
  // visible through the process registry until the entire graph succeeds.
  if (lib->load_scope != nullptr) {
    for (Library* candidate : *lib->load_scope) {
      if (auto result = lookup(candidate); result.found) return result;
    }
  }
  if (g_resolver) {
    if (void* address = g_resolver(name)) return {address, nullptr, nullptr, true};
  }
  return {};
}

void Fail(std::string* error, const std::string& msg) {
  if (error) *error = msg;
}

// The path an object loaded from `path` reports (dladdr's dli_fname,
// dl_iterate_phdr's dlpi_name): bionic gives the file's realpath, which code
// in apps builds the paths of the libraries next to it from (Gecko finds
// libmozavcodec.so beside the library that defines its malloc). The path as
// given when it cannot be resolved, made absolute.
std::string AbsolutePath(const char* path) {
  if (char* resolved = realpath(path, nullptr)) {
    std::string out = resolved;
    std::free(resolved);
    return out;
  }
  if (path[0] == '/') return path;
  char cwd[4096];
  if (getcwd(cwd, sizeof(cwd)) == nullptr) return path;
  std::string out = cwd;
  if (out.empty() || out.back() != '/') out += '/';
  return out + path;
}

// An object's file, open for mapping its segments, and a read-only view of
// all of it (program and section headers, the %fs rewrite's metadata). The
// view is the file's page cache: nothing of it is copied or charged to commit,
// and it is unmapped once the object is loaded. For an object stored in a
// range of a larger file (LoadFileRange), `data` and `size` are that range,
// which starts at `offset` in the file.
struct FileImage {
  int fd = -1;
  std::optional<ImageIdentity> id;
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint64_t offset = 0;
  void* view = nullptr;
  std::vector<uint8_t> copy;  // when the file cannot be viewed

  FileImage() = default;
  FileImage(const FileImage&) = delete;
  FileImage& operator=(const FileImage&) = delete;
  ~FileImage() {
    if (view != nullptr) UnmapViewOfFile(view);
    if (fd >= 0) close(fd);
  }
};

// `length` 0: the whole file. Otherwise the object is the `length` bytes at
// `offset`, which must lie within the file. `fd` >= 0: the file is that
// descriptor (a duplicate of it is used), already open; `path` names it.
// A whole file gets its identity (device and file index), which loads are
// deduplicated on; a range does not: several objects share its file, and
// LoadFileRange deduplicates them by path.
bool OpenImage(const char* path, FileImage* image, std::string* error, uint64_t offset = 0,
               uint64_t length = 0, int fd = -1) {
  image->fd = fd >= 0 ? dup(fd) : open(path, O_RDONLY);
  if (image->fd < 0) {
    Fail(error, std::string("cannot open ") + path);
    return false;
  }
  struct stat st {};
  if (fstat(image->fd, &st) != 0 || st.st_size <= 0) {
    Fail(error, std::string("cannot stat ") + path);
    return false;
  }
  const uint64_t file_size = static_cast<uint64_t>(st.st_size);
  if (length == 0) {
    offset = 0;
    length = file_size;
  } else if (offset > file_size || length > file_size - offset) {
    Fail(error, std::string("the object's range lies outside ") + path);
    return false;
  }
  image->offset = offset;
  image->size = static_cast<size_t>(length);
  if (offset != 0 || length != file_size) return true;
#ifdef _WIN32
  FILE_ID_INFO file_id{};
  HANDLE file = reinterpret_cast<HANDLE>(_get_osfhandle(image->fd));
  if (file != INVALID_HANDLE_VALUE &&
      GetFileInformationByHandleEx(file, FileIdInfo, &file_id, sizeof(file_id))) {
    ImageIdentity id{file_id.VolumeSerialNumber, {}, true};
    std::memcpy(id.index, file_id.FileId.Identifier, sizeof(id.index));
    if (id.index[0] != 0 || id.index[1] != 0) image->id = id;
    return true;
  }
#endif
  if (st.st_ino != 0) {
    image->id = ImageIdentity{static_cast<uint64_t>(st.st_dev),
                              {static_cast<uint64_t>(st.st_ino), 0}, false};
  }
  return true;
}

// Views the range OpenImage chose (image->offset, image->size).
bool MapImage(const char* path, FileImage* image, std::string* error) {
  const uint64_t offset = image->offset;
  // A view starts on an allocation-granularity (64 KiB) boundary.
  const uint64_t view_offset = offset & ~uint64_t{0xffff};
  HANDLE file = reinterpret_cast<HANDLE>(_get_osfhandle(image->fd));
  if (file != INVALID_HANDLE_VALUE) {
    if (HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
      image->view = MapViewOfFile(mapping, FILE_MAP_READ, static_cast<DWORD>(view_offset >> 32),
                                  static_cast<DWORD>(view_offset),
                                  static_cast<SIZE_T>(offset - view_offset + image->size));
      CloseHandle(mapping);  // the view keeps the section
    }
  }
  if (image->view != nullptr) {
    image->data = static_cast<const uint8_t*>(image->view) + (offset - view_offset);
    return true;
  }
  // Not viewable (not a disk file?): read it.
  image->copy.resize(image->size);
  size_t off = 0;
  while (off < image->size) {
    ssize_t n = pread(image->fd, image->copy.data() + off, image->size - off,
                      static_cast<off_t>(offset + off));
    if (n <= 0) {
      Fail(error, std::string("short read on ") + path);
      return false;
    }
    off += static_cast<size_t>(n);
  }
  image->data = image->copy.data();
  return true;
}

int ProtFor(uint32_t p_flags) {
  int prot = 0;
  if (p_flags & PF_R) prot |= PROT_READ;
  if (p_flags & PF_W) prot |= PROT_WRITE;
  if (p_flags & PF_X) prot |= PROT_EXEC;
  return prot;
}

// The protection a segment is mapped with before relocation, which is its
// final one (ProtectSegments): a guest aarch64 object's code is never
// host-executable, the translator reads it (ADR 0047).
int LoadProt(const Library* lib, uint32_t p_flags) {
  int prot = ProtFor(p_flags);
#if !defined(__aarch64__)
  if (lib->is_aarch64 && (prot & PROT_EXEC)) prot = (prot & ~PROT_EXEC) | PROT_READ;
#else
  (void)lib;
#endif
  return prot;
}

// Makes [addr, addr + n) of the mapping writable: pages of a read-only
// segment that a relocation (DT_TEXTREL) or .bss zeroing writes. Copy-on-
// write, so only such pages stop being the file's shared ones;
// ProtectSegments sets the final protection afterwards.
bool MakeWritable(Library* lib, uintptr_t addr, size_t n) {
  const auto base = reinterpret_cast<uintptr_t>(lib->base);
  const auto bias = reinterpret_cast<uintptr_t>(lib->load_bias);
  for (uintptr_t page = PageDown(addr); page < addr + n; page += kPageSize) {
    if (page < base || page >= base + lib->map_size) continue;  // not ours: as before
    if (lib->made_writable.count(page) != 0) continue;
    int prot = PROT_READ | PROT_WRITE;
    for (uint16_t i = 0; i < lib->file_phnum; ++i) {
      const Elf64_Phdr& ph = lib->file_phdr[i];
      if (ph.p_type == PT_LOAD && page >= bias + PageDown(ph.p_vaddr) &&
          page < bias + PageUp(ph.p_vaddr + ph.p_memsz)) {
        prot |= LoadProt(lib, ph.p_flags);  // code stays executable (IFUNC resolvers)
      }
    }
    if (mprotect(reinterpret_cast<void*>(page), kPageSize, prot) != 0) return false;
    lib->made_writable.insert(page);
  }
  return true;
}

inline bool EnsureWritable(Library* lib, const void* where, size_t n) {
  const auto a = reinterpret_cast<uintptr_t>(where);
  for (const auto& r : lib->writable) {
    if (a >= r.first && a + n <= r.second) return true;
  }
  return MakeWritable(lib, a, n);
}

bool ProtectSegments(Library* lib, const uint8_t* data, std::string* error);

// Makes the pages of [base, base + map_size) that no PT_LOAD segment covers
// inaccessible and uncommitted (an anonymous PROT_NONE mapping over them).
bool ProtectGaps(Library* lib, const Elf64_Phdr* phdr, int phnum, std::string* error) {
  std::vector<std::pair<uintptr_t, uintptr_t>> used;
  const auto bias = reinterpret_cast<uintptr_t>(lib->load_bias);
  for (int i = 0; i < phnum; ++i) {
    if (phdr[i].p_type != PT_LOAD) continue;
    used.emplace_back(bias + PageDown(phdr[i].p_vaddr),
                      bias + PageUp(phdr[i].p_vaddr + phdr[i].p_memsz));
  }
  std::sort(used.begin(), used.end());
  uintptr_t at = reinterpret_cast<uintptr_t>(lib->base);
  const uintptr_t end = at + lib->map_size;
  auto protect = [&](uintptr_t from, uintptr_t to) {
    if (from >= to) return true;
    void* p = reinterpret_cast<void*>(from);
    const size_t n = to - from;
    if (mmap(p, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == p) return true;
    return mprotect(p, n, PROT_NONE) == 0;  // at least inaccessible
  };
  for (const auto& r : used) {
    if (!protect(at, std::min(r.first, end))) {
      Fail(error, "cannot make the gaps between segments inaccessible");
      return false;
    }
    at = std::max(at, r.second);
  }
  if (!protect(at, end)) {
    Fail(error, "cannot make the gaps between segments inaccessible");
    return false;
  }
  return true;
}

// Gives the parts of the caller's reservation this object mapped over back
// as bionic does (soinfo_free: an anonymous PROT_NONE mapping, MAP_FIXED):
// still mapped, the caller's. gesher-base replaces each range under its lock
// in one step (it punches the range, then fills the same placeholder), so no
// other mapping can take it in between. If that fails, what of the object is
// left there is at least taken down: file views unmapped, other pages made
// inaccessible.
void GiveBackCallerRanges(Library* lib) {
  for (const auto& range : lib->caller_ranges) {
    void* p = range.first;
    if (mmap(p, range.second, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == p) {
      continue;
    }
    std::fprintf(stderr, "gesher elf: %s: cannot map [%p, %p) of the caller's reservation back "
                 "PROT_NONE (errno %d)\n", lib->name.c_str(), p,
                 static_cast<void*>(range.first + range.second), errno);
    for (uint8_t* at = range.first; at < range.first + range.second;) {
      MEMORY_BASIC_INFORMATION info;
      if (VirtualQuery(at, &info, sizeof(info)) != sizeof(info)) break;
      uint8_t* run_end = std::min(range.first + range.second,
                                  static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize);
      const size_t n = static_cast<size_t>(run_end - at);
      if (info.Type == MEM_MAPPED) {
        munmap(at, n);
      } else if (info.State == MEM_COMMIT && (info.Protect & 0xff) != PAGE_NOACCESS) {
        mprotect(at, n, PROT_NONE);
      }
      at = run_end;
    }
  }
  lib->caller_ranges.clear();
}

// Removes `lib` from the objects munmap looks for (g_reserved_objects).
void ForgetReservedObject(Library* lib) {
  std::lock_guard<std::mutex> lock(g_reserved_mutex);
  auto& v = g_reserved_objects;
  const size_t before = v.size();
  v.erase(std::remove(v.begin(), v.end(), lib), v.end());
  g_reserved_count -= before - v.size();
}

// Maps the PT_LOAD segments of the object into a fresh reservation. Fills
// base, load_bias, map_size. Returns false on error.
//
// With the file open (`fd`) and placeholder-based mmap, each segment is a
// private view of the file (MAP_PRIVATE | MAP_FIXED into the reservation, as
// bionic's linker maps them): code and read-only data stay the file's shared,
// demand-paged pages, which every process loading the object shares and
// nothing charges to commit; writable data is copy-on-write, private where
// written (relocations); .bss is anonymous zero pages. A segment whose file
// offset and address differ modulo the page size is copied into anonymous
// pages instead, and so is every segment of an object loaded from memory, or
// without placeholders, or whose segments share a page.
//
// With options.use_reserved (android_dlopen_ext's RESERVED_ADDRESS/_HINT), the
// span goes at the start of the caller's reservation when it fits, as bionic's
// ElfReader::ReserveAddressSpace places it: no reservation of the loader's own,
// every mapping MAP_FIXED over the caller's pages, which stay the caller's
// (mapped_by_caller; caller_ranges records what was mapped over). Pages of
// the span between segments keep what the caller mapped there with file
// views, and become PROT_NONE when the segments are copied (ProtectGaps). A
// span that does not fit, or reaches pages gesher-base does not track, fails
// the load before anything is mapped; with the hint, one that does not fit
// is loaded anywhere.
// `fd_offset`: where `data` starts in the file `fd` (LoadFileRange), page aligned.
bool MapSegments(Library* lib, const uint8_t* data, size_t size, int fd, uint64_t fd_offset,
                 const LoadOptions& options, std::string* error) {
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  if (ehdr->e_phoff > size || ehdr->e_phnum * sizeof(Elf64_Phdr) > size - ehdr->e_phoff) {
    Fail(error, "program headers outside the file");
    return false;
  }
  const auto* phdr = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);
  lib->file_phdr = phdr;
  lib->file_phnum = ehdr->e_phnum;

  // Span of all PT_LOAD segments, and whether their pages overlap (two
  // segments on one page cannot be two views).
  uint64_t min_vaddr = UINT64_MAX, max_vaddr = 0;
  bool can_view = fd >= 0 && gesher_mmap_placeholders() != 0;
  std::vector<std::pair<uint64_t, uint64_t>> pages;
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type != PT_LOAD) continue;
    if (phdr[i].p_filesz > phdr[i].p_memsz || phdr[i].p_offset > size ||
        phdr[i].p_filesz > size - phdr[i].p_offset) {
      Fail(error, "a PT_LOAD segment outside the file");
      return false;
    }
    min_vaddr = std::min(min_vaddr, phdr[i].p_vaddr);
    max_vaddr = std::max(max_vaddr, phdr[i].p_vaddr + phdr[i].p_memsz);
    pages.emplace_back(PageDown(phdr[i].p_vaddr), PageUp(phdr[i].p_vaddr + phdr[i].p_memsz));
  }
  if (min_vaddr == UINT64_MAX) {
    Fail(error, "no PT_LOAD segments");
    return false;
  }
  std::sort(pages.begin(), pages.end());
  bool shared_pages = false;
  for (size_t i = 1; i < pages.size(); ++i) {
    if (pages[i].first < pages[i - 1].second) shared_pages = true;
  }
  lib->overlapping_load_pages = shared_pages;
  if (shared_pages) can_view = false;
  min_vaddr = PageDown(min_vaddr);
  max_vaddr = PageUp(max_vaddr);
  lib->map_size = max_vaddr - min_vaddr;

  uint8_t* reserved = nullptr;
  if (options.use_reserved) {
    if (lib->map_size > options.reserved_size) {
      if (!options.reserved_hint) {
        // bionic's text, including its first number (reserved_size - load_size, negative).
        char message[256];
        // The name is the file's path, as bionic's ElfReader names it.
        std::snprintf(message, sizeof(message),
                      "reserved address space %zd smaller than %zd bytes needed for \"%s\"",
                      static_cast<ssize_t>(options.reserved_size - lib->map_size),
                      static_cast<ssize_t>(lib->map_size), lib->path.c_str());
        Fail(error, message);
        return false;
      }
      // Too small for a hint: anywhere, as without one.
    } else {
      // Only the span is used, whatever reserved_size says beyond it.
      const auto at = reinterpret_cast<uintptr_t>(options.reserved_addr);
      if (at == 0 || at % kPageSize != 0 || lib->map_size > UINTPTR_MAX - at) {
        // bionic would mmap MAP_FIXED there and fail; never map elsewhere.
        char message[600];
        std::snprintf(message, sizeof(message),
                      "reserved address %p is not a page-aligned address range for \"%s\"",
                      options.reserved_addr, lib->path.c_str());
        Fail(error, message);
        return false;
      }
      // bionic maps MAP_FIXED over whatever is there. gesher-base's MAP_FIXED
      // replaces only its own mappings, and each one within one mapping of
      // the caller's (gesher_mmap_fixed_replaces). Every mapping this load
      // will make is checked first, so a span reaching address space that is
      // free, not gesher-base's, or a mapping crossing from one of the
      // caller's mappings into another fails here, before anything is mapped.
      std::vector<std::pair<uint8_t*, size_t>> planned;
      uint8_t* bias = static_cast<uint8_t*>(options.reserved_addr) - min_vaddr;
      if (!can_view) {
        planned.emplace_back(static_cast<uint8_t*>(options.reserved_addr), lib->map_size);
      } else {
        for (int i = 0; i < ehdr->e_phnum; ++i) {
          const Elf64_Phdr& ph = phdr[i];
          if (ph.p_type != PT_LOAD) continue;
          uint8_t* seg_page = bias + PageDown(ph.p_vaddr);
          uint8_t* seg_end = bias + PageUp(ph.p_vaddr + ph.p_memsz);
          uint8_t* file_page_end = bias + PageUp(ph.p_vaddr + ph.p_filesz);
          if (ph.p_filesz > 0) planned.emplace_back(seg_page, file_page_end - seg_page);
          uint8_t* anon_start = ph.p_filesz > 0 ? file_page_end : seg_page;
          if (seg_end > anon_start) planned.emplace_back(anon_start, seg_end - anon_start);
        }
      }
      for (const auto& range : planned) {
        if (gesher_mmap_fixed_replaces(range.first, range.second) != 0) continue;
        char message[700];
        std::snprintf(message, sizeof(message),
                      "reserved address space [%p, %p) needed for \"%s\" is not one mapping "
                      "of the caller's at [%p, %p)",
                      options.reserved_addr,
                      static_cast<void*>(static_cast<uint8_t*>(options.reserved_addr) + lib->map_size),
                      lib->path.c_str(), static_cast<void*>(range.first),
                      static_cast<void*>(range.first + range.second));
        Fail(error, message);
        return false;
      }
      reserved = static_cast<uint8_t*>(options.reserved_addr);
    }
  }

  if (!can_view) {
    // Copy while writable, then give each segment its requested protection,
    // just like file views. IFUNC resolvers can run during relocation, before
    // the final protection pass; leaving copied code RW would make that path
    // non-executable (including every LoadFromMemory request).
    if (reserved != nullptr) {
      // From here on a failure gives the span back PROT_NONE (DiscardLibrary):
      // a failed MAP_FIXED may already have replaced the caller's pages.
      lib->base = reserved;
      lib->mapped_by_caller = true;
      lib->caller_ranges.emplace_back(reserved, lib->map_size);
    }
    void* reservation = mmap(reserved, lib->map_size, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | (reserved ? MAP_FIXED : 0), -1, 0);
    if (reservation == MAP_FAILED || (reserved != nullptr && reservation != reserved)) {
      Fail(error, reserved ? "mapping into the reserved address space failed"
                           : "mmap reservation failed");
      return false;
    }
    lib->base = static_cast<uint8_t*>(reservation);
    lib->load_bias = lib->base - min_vaddr;
    for (int i = 0; i < ehdr->e_phnum; ++i) {
      if (phdr[i].p_type != PT_LOAD) continue;
      uint8_t* seg = lib->load_bias + phdr[i].p_vaddr;
      if (phdr[i].p_filesz > 0) {
        std::memcpy(seg, data + phdr[i].p_offset, phdr[i].p_filesz);
      }
      // .bss (p_memsz > p_filesz) stays zero from the anonymous mapping.
    }
    if (!ProtectSegments(lib, data, error)) return false;
    // Pages of the span between segments: inaccessible and uncommitted, as
    // they are in a file-view load (and as bionic leaves a reservation's).
    if (!ProtectGaps(lib, phdr, ehdr->e_phnum, error)) return false;
    // With overlapping segments the last protection wins. Do not mark a
    // whole segment writable in that case: EnsureWritable checks each page.
    if (!shared_pages) {
      for (int i = 0; i < ehdr->e_phnum; ++i) {
        if (phdr[i].p_type != PT_LOAD || !(phdr[i].p_flags & PF_W)) continue;
        lib->writable.emplace_back(
            reinterpret_cast<uintptr_t>(lib->load_bias + PageDown(phdr[i].p_vaddr)),
            reinterpret_cast<uintptr_t>(lib->load_bias + PageUp(phdr[i].p_vaddr + phdr[i].p_memsz)));
      }
    }
    return true;
  }

  // The reservation: inaccessible and uncommitted; the segments replace parts
  // of it, and the gaps between them stay so. The caller's, when it gave one.
  if (reserved != nullptr) {
    lib->base = reserved;
    lib->mapped_by_caller = true;
  } else {
    void* reservation = mmap(nullptr, lib->map_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reservation == MAP_FAILED) {
      Fail(error, "mmap reservation failed");
      return false;
    }
    lib->base = static_cast<uint8_t*>(reservation);
  }
  lib->load_bias = lib->base - min_vaddr;

  size_t viewed = 0, copied = 0;
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    const Elf64_Phdr& ph = phdr[i];
    if (ph.p_type != PT_LOAD) continue;
    const int prot = LoadProt(lib, ph.p_flags);
    uint8_t* seg_page = lib->load_bias + PageDown(ph.p_vaddr);
    uint8_t* seg_end = lib->load_bias + PageUp(ph.p_vaddr + ph.p_memsz);
    uint8_t* file_end = lib->load_bias + ph.p_vaddr + ph.p_filesz;  // end of the file's bytes
    uint8_t* file_page_end = lib->load_bias + PageUp(ph.p_vaddr + ph.p_filesz);
    if (prot & PROT_WRITE) {
      lib->writable.emplace_back(reinterpret_cast<uintptr_t>(seg_page),
                                 reinterpret_cast<uintptr_t>(seg_end));
    }
    if (ph.p_filesz > 0) {
      const size_t len = static_cast<size_t>(file_page_end - seg_page);
      bool mapped = false;
      if (lib->mapped_by_caller) lib->caller_ranges.emplace_back(seg_page, len);
      if (ph.p_vaddr % kPageSize == ph.p_offset % kPageSize) {
        mapped = mmap(seg_page, len, prot, MAP_PRIVATE | MAP_FIXED, fd,
                      static_cast<off_t>(fd_offset + PageDown(ph.p_offset))) == seg_page;
      }
      if (mapped) {
        viewed += len;
      } else {
        // Not mappable at this address: the file's bytes copied into
        // anonymous pages, as for an object in memory.
        if (mmap(seg_page, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
                 -1, 0) != seg_page) {
          Fail(error, "mapping a segment failed");
          return false;
        }
        std::memcpy(lib->load_bias + ph.p_vaddr, data + ph.p_offset, ph.p_filesz);
        if (prot != (PROT_READ | PROT_WRITE) && mprotect(seg_page, len, prot) != 0) {
          Fail(error, "mprotect of a segment failed");
          return false;
        }
        copied += len;
      }
      // .bss that starts inside the last file page: the file's bytes after
      // p_filesz on that page (the next segment's) read as zeros.
      if (ph.p_memsz > ph.p_filesz && file_end < file_page_end) {
        uint8_t* zero_end = std::min(file_page_end, lib->load_bias + ph.p_vaddr + ph.p_memsz);
        if (!EnsureWritable(lib, file_end, static_cast<size_t>(zero_end - file_end))) {
          Fail(error, "cannot zero the start of a segment's .bss");
          return false;
        }
        std::memset(file_end, 0, static_cast<size_t>(zero_end - file_end));
      }
    }
    // The rest of .bss: anonymous zero pages.
    uint8_t* anon_start = ph.p_filesz > 0 ? file_page_end : seg_page;
    if (seg_end > anon_start && lib->mapped_by_caller) {
      lib->caller_ranges.emplace_back(anon_start, static_cast<size_t>(seg_end - anon_start));
    }
    if (seg_end > anon_start &&
        mmap(anon_start, static_cast<size_t>(seg_end - anon_start), prot,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != anon_start) {
      Fail(error, "mapping a segment's .bss failed");
      return false;
    }
  }
  if (copied != 0) {
    std::fprintf(stderr, "gesher elf: %s: 0x%zx bytes of segments mapped, 0x%zx copied\n",
                 lib->name.c_str(), viewed, copied);
  }
  return true;
}

// Set each segment's requested protection when copied and after relocation.
// For a guest aarch64
// object, executable segments are made readable but NOT executable: the host
// never runs guest code, the translator reads it (ADR 0047).
bool ProtectSegments(Library* lib, const uint8_t* data, std::string* error) {
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  const auto* phdr = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type != PT_LOAD) continue;
    uint8_t* start = lib->load_bias + PageDown(phdr[i].p_vaddr);
    size_t len = PageUp(phdr[i].p_vaddr + phdr[i].p_memsz) - PageDown(phdr[i].p_vaddr);
    if (mprotect(start, len, LoadProt(lib, phdr[i].p_flags)) != 0) {
      Fail(error, "mprotect of a segment failed");
      return false;
    }
  }
  return true;
}

// Registers a guest aarch64 object's executable segments with the translator,
// so branches into them run as guest code.
void RegisterGuestCode(Library* lib, const uint8_t* data) {
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  const auto* phdr = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type != PT_LOAD || !(phdr[i].p_flags & PF_X)) continue;
    uint8_t* start = lib->load_bias + PageDown(phdr[i].p_vaddr);
    size_t len = PageUp(phdr[i].p_vaddr + phdr[i].p_memsz) - PageDown(phdr[i].p_vaddr);
    const std::string& name = lib->soname.empty() ? lib->name : lib->soname;
    gesher::arm64::AddCode(start, len, name.c_str());
  }
}

// Resolves an on-disk dynamic string without reading past DT_STRSZ or the
// file-backed part of its PT_LOAD segment.
std::optional<std::string_view> DynamicString(const Library& lib, const uint8_t* data,
                                              uint64_t offset) {
  if (lib.strtab == nullptr || offset >= lib.strtab_size) return std::nullopt;
  const uintptr_t table = reinterpret_cast<uintptr_t>(lib.strtab) -
                          reinterpret_cast<uintptr_t>(lib.load_bias);
  for (size_t i = 0; i < lib.file_phnum; ++i) {
    const auto& ph = lib.file_phdr[i];
    if (ph.p_type != PT_LOAD || table < ph.p_vaddr) continue;
    const uint64_t table_offset = table - ph.p_vaddr;
    if (table_offset >= ph.p_filesz || offset >= ph.p_filesz - table_offset) continue;
    const size_t remaining =
        std::min<uint64_t>(lib.strtab_size - offset, ph.p_filesz - table_offset - offset);
    const char* start = reinterpret_cast<const char*>(data + ph.p_offset + table_offset + offset);
    if (const void* end = std::memchr(start, 0, remaining)) {
      return std::string_view(start, static_cast<const char*>(end) - start);
    }
  }
  return std::nullopt;
}

// Parses PT_DYNAMIC and PT_TLS.
bool ParseDynamic(Library* lib, const uint8_t* data, bool main_executable,
                  std::string_view* runpath, std::string* error) {
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  const auto* phdr = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);
  const Elf64_Dyn* dyn = nullptr;

  // The program headers as mapped: PT_PHDR, else the PT_LOAD holding e_phoff.
  lib->phnum = ehdr->e_phnum;
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type == PT_PHDR) {
      lib->phdr = reinterpret_cast<const Elf64_Phdr*>(lib->load_bias + phdr[i].p_vaddr);
    }
  }
  for (int i = 0; i < ehdr->e_phnum && lib->phdr == nullptr; ++i) {
    if (phdr[i].p_type == PT_LOAD && phdr[i].p_offset <= ehdr->e_phoff &&
        ehdr->e_phoff + ehdr->e_phnum * sizeof(Elf64_Phdr) <= phdr[i].p_offset + phdr[i].p_filesz) {
      lib->phdr = reinterpret_cast<const Elf64_Phdr*>(lib->load_bias + phdr[i].p_vaddr +
                                                      (ehdr->e_phoff - phdr[i].p_offset));
    }
  }

  if (ehdr->e_entry != 0) lib->entry = lib->load_bias + ehdr->e_entry;
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type == PT_INTERP) lib->has_interp = true;
    if (phdr[i].p_type == PT_DYNAMIC) {
      dyn = reinterpret_cast<const Elf64_Dyn*>(lib->load_bias + phdr[i].p_vaddr);
    } else if (phdr[i].p_type == PT_TLS) {
      lib->tls.present = true;
      lib->tls.init_image = lib->load_bias + phdr[i].p_vaddr;
      lib->tls.init_size = phdr[i].p_filesz;
      lib->tls.total_size = phdr[i].p_memsz;
      lib->tls.align = phdr[i].p_align ? phdr[i].p_align : 1;
    }
  }
  if (dyn == nullptr) return true;

  size_t pltrel_size = 0;
  for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; ++d) {
    uint64_t v = d->d_un.d_val;
    uint8_t* p = lib->load_bias + d->d_un.d_ptr;
    switch (d->d_tag) {
      case DT_SYMTAB: lib->symtab = reinterpret_cast<const Elf64_Sym*>(p); break;
      case DT_STRTAB: lib->strtab = reinterpret_cast<const char*>(p); break;
      case DT_STRSZ: lib->strtab_size = v; break;
      case DT_SONAME: /* resolved after strtab is known */ break;
      case DT_HASH: {
        const uint32_t* h = reinterpret_cast<const uint32_t*>(p);
        lib->has_sysv_hash = true;
        lib->sysv_nbucket = h[0];
        lib->sysv_nchain = h[1];
        lib->sysv_buckets = h + 2;
        lib->sysv_chain = h + 2 + lib->sysv_nbucket;
        break;
      }
      case DT_GNU_HASH: {
        const uint32_t* h = reinterpret_cast<const uint32_t*>(p);
        lib->has_gnu_hash = true;
        lib->gnu_nbucket = h[0];
        lib->gnu_symndx = h[1];
        lib->gnu_maskwords = h[2];
        lib->gnu_shift2 = h[3];
        lib->gnu_bloom = reinterpret_cast<const uint64_t*>(h + 4);
        lib->gnu_buckets = reinterpret_cast<const uint32_t*>(lib->gnu_bloom + lib->gnu_maskwords);
        lib->gnu_chain = lib->gnu_buckets + lib->gnu_nbucket;
        break;
      }
      case DT_RELA: lib->rela = reinterpret_cast<const Elf64_Rela*>(p); break;
      case DT_RELASZ: lib->rela_count = v / sizeof(Elf64_Rela); break;
      case DT_JMPREL: lib->jmprel = reinterpret_cast<const Elf64_Rela*>(p); break;
      case DT_PLTRELSZ: pltrel_size = v; break;
      case DT_RELR: lib->relr = reinterpret_cast<const Elf64_Relr*>(p); break;
      case DT_RELRSZ: lib->relr_count = v / sizeof(Elf64_Relr); break;
      case DT_ANDROID_RELR: lib->relr = reinterpret_cast<const Elf64_Relr*>(p); break;
      case DT_ANDROID_RELRSZ: lib->relr_count = v / sizeof(Elf64_Relr); break;
      case DT_ANDROID_RELA: lib->android_rela = p; break;
      case DT_ANDROID_RELASZ: lib->android_rela_size = v; break;
      case DT_TEXTREL: lib->text_relocations = true; break;
      case DT_SYMBOLIC: lib->symbolic_lookup = true; break;
      case DT_FLAGS:
        lib->text_relocations |= (v & DF_TEXTREL) != 0;
        lib->symbolic_lookup |= (v & DF_SYMBOLIC) != 0;
        break;
      case DT_FLAGS_1:
        lib->relocation_global |= (v & DF_1_GLOBAL) != 0;
        if ((v & DF_1_NODELETE) != 0) {
          lib->keep_resident = true;
          lib->resident_reason = "DF_1_NODELETE";
        }
        break;
      case DT_INIT: lib->init_func = reinterpret_cast<void (SYSV*)()>(p); break;
      case DT_FINI: lib->fini_func = reinterpret_cast<void (SYSV*)()>(p); break;
      case DT_INIT_ARRAY: lib->init_array = reinterpret_cast<void (SYSV**)()>(p); break;
      case DT_INIT_ARRAYSZ: lib->init_array_count = v / sizeof(void*); break;
      case DT_FINI_ARRAY: lib->fini_array = reinterpret_cast<void (SYSV**)()>(p); break;
      case DT_FINI_ARRAYSZ: lib->fini_array_count = v / sizeof(void*); break;
      case DT_PREINIT_ARRAY: lib->preinit_array = reinterpret_cast<void (SYSV**)()>(p); break;
      case DT_PREINIT_ARRAYSZ: lib->preinit_array_count = v / sizeof(void*); break;
      default: break;
    }
  }
  lib->jmprel_count = pltrel_size / sizeof(Elf64_Rela);

  // Dynamic strings now that strtab is set.
  for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; ++d) {
    if (d->d_tag == DT_SONAME && lib->strtab) {
      lib->soname = lib->strtab + d->d_un.d_val;
    } else if (d->d_tag == DT_NEEDED && lib->strtab) {
      lib->needed.emplace_back(lib->strtab + d->d_un.d_val);
    } else if (d->d_tag == DT_RUNPATH) {
      auto path = DynamicString(*lib, data, d->d_un.d_val);
      if (!path) {
        Fail(error, lib->name + ": invalid DT_RUNPATH string");
        return false;
      }
      *runpath = *path;
    }
  }
  // Bionic kept basename lookup for applications targeting pre-M. A modern
  // object with no DT_SONAME is still accessible through its file identity.
  const uint32_t target_sdk = ApplicationTargetSdkVersion();
  if (lib->soname.empty() && !main_executable && target_sdk != 0 && target_sdk < 23) {
    const size_t slash = lib->path.find_last_of("/\\");
    lib->soname = slash == std::string::npos ? lib->path : lib->path.substr(slash + 1);
  }
  return true;
}

// Applies one RELA relocation. Returns false and sets *error if a needed symbol
// is missing.
bool ApplyRela(Library* lib, const Elf64_Rela& r, std::string* error) {
  uint32_t type = ELF64_R_TYPE(r.r_info);
  uint32_t sym_index = ELF64_R_SYM(r.r_info);
  uint64_t* where = reinterpret_cast<uint64_t*>(lib->load_bias + r.r_offset);
  if (!EnsureWritable(lib, where, sizeof(*where))) {
    Fail(error, lib->name + ": cannot make a relocated page writable");
    return false;
  }

  auto resolve = [&](ResolvedSymbol* rs) -> bool {
    const Elf64_Sym* sym = &lib->symtab[sym_index];
    *rs = ResolveForReloc(lib, sym);
    if (!rs->found) {
      const char* name = lib->strtab + sym->st_name;
      // A weak undefined symbol resolves to 0.
      if (ELF64_ST_BIND(sym->st_info) == STB_WEAK) {
        rs->address = nullptr;
        rs->found = true;
        return true;
      }
      // An unresolved function: a stub that reports the call, so imports the
      // object never calls do not stop it loading.
      if (lib->stub_unresolved &&
          (type == R_X86_64_JUMP_SLOT || ELF64_ST_TYPE(sym->st_info) == STT_FUNC)) {
        rs->address = MakeUnresolvedStub(lib, name);
        rs->found = rs->address != nullptr;
        if (rs->found) {
          NoteLoad(lib, "gesher elf: %s: '%s' is not implemented (stubbed)\n",
                   lib->name.c_str(), name);
          return true;
        }
      }
      // An unresolved data object: an inaccessible placeholder (above).
      if (lib->stub_unresolved && (type == R_X86_64_GLOB_DAT || type == R_X86_64_64)) {
        rs->address = MakeUnresolvedData(lib, name);
        rs->found = rs->address != nullptr;
        if (rs->found) {
          NoteLoad(lib,
                   "gesher elf: %s: data '%s' is not provided (a placeholder that faults "
                   "if used)\n",
                   lib->name.c_str(), name);
          return true;
        }
      }
      Fail(error, lib->name + ": unresolved symbol '" + name + "'");
      return false;
    }
    return true;
  };

  switch (type) {
    case R_X86_64_RELATIVE:
    case R_X86_64_RELATIVE64:
      *where = reinterpret_cast<uint64_t>(lib->load_bias) + r.r_addend;
      break;
    case R_X86_64_GLOB_DAT:
    case R_X86_64_JUMP_SLOT: {
      ResolvedSymbol rs;
      if (!resolve(&rs)) return false;
      *where = reinterpret_cast<uint64_t>(rs.address) + r.r_addend;
      break;
    }
    case R_X86_64_64: {
      ResolvedSymbol rs;
      if (!resolve(&rs)) return false;
      *where = reinterpret_cast<uint64_t>(rs.address) + r.r_addend;
      break;
    }
    case R_X86_64_IRELATIVE: {
      void* addr = ResolveIfunc(lib->load_bias + r.r_addend);
      *where = reinterpret_cast<uint64_t>(addr);
      break;
    }
    case R_X86_64_DTPMOD64: {
      // Dynamic TLS: module id of the defining object.
      if (sym_index == 0) {
        *where = lib->tls.module_id;
      } else {
        ResolvedSymbol rs;
        if (!resolve(&rs)) return false;
        *where = rs.lib ? const_cast<Library*>(rs.lib)->tls.module_id : lib->tls.module_id;
      }
      break;
    }
    case R_X86_64_DTPOFF64: {
      // DTPMOD64 and DTPOFF64 must describe the same defining object's TLS.
      // An importing symbol has st_value zero even when its definition has
      // a nonzero offset in the dependency's private initialization image.
      uint64_t sym_value = 0;
      if (sym_index != 0) {
        ResolvedSymbol rs;
        if (!resolve(&rs)) return false;
        sym_value = rs.sym ? rs.sym->st_value : 0;
      }
      *where = sym_value + r.r_addend;
      break;
    }
    case R_X86_64_TPOFF64: {
      // Initial-exec: offset from the thread pointer (negative, variant II).
      const Library* def = lib;
      uint64_t sym_value = 0;
      if (sym_index != 0) {
        ResolvedSymbol rs;
        if (!resolve(&rs)) return false;
        if (rs.lib) def = rs.lib;
        sym_value = rs.sym ? rs.sym->st_value : 0;
      }
      if (!def->tls.is_static) {
        Fail(error, lib->name + ": initial-exec TLS of " + def->name +
                        ", whose TLS did not fit the static TLS reserve");
        return false;
      }
      int64_t tp_off = TlsTpOffset(def->tls) + static_cast<int64_t>(sym_value) + r.r_addend;
      *where = static_cast<uint64_t>(tp_off);
      break;
    }
    default:
      Fail(error, lib->name + ": unsupported relocation type " + std::to_string(type));
      return false;
  }
  return true;
}

// Applies one RELA relocation for a guest aarch64 object. A function symbol
// that resolves to a host (shim) address is bound to a guest trampoline so the
// guest's call crosses the ABI boundary (ADR 0047); data and guest-internal
// symbols keep their real (shared-address-space) address.
bool ApplyRelaAarch64(Library* lib, const Elf64_Rela& r, std::string* error) {
  uint32_t type = ELF64_R_TYPE(r.r_info);
  uint32_t sym_index = ELF64_R_SYM(r.r_info);
  uint64_t* where = reinterpret_cast<uint64_t*>(lib->load_bias + r.r_offset);
  if (!EnsureWritable(lib, where,
                      type == R_AARCH64_TLSDESC ? 2 * sizeof(*where) : sizeof(*where))) {
    Fail(error, lib->name + ": cannot make a relocated page writable");
    return false;
  }

  auto resolve_value = [&](bool as_function, uint64_t* out) -> bool {
    const Elf64_Sym* sym = &lib->symtab[sym_index];
    const char* name = lib->strtab + sym->st_name;
    ResolvedSymbol rs = ResolveForReloc(lib, sym);
    if (!rs.found || rs.lib == nullptr) {
      // A libc interface whose host (shim) version has an x86-64-specific
      // layout or numbering (struct stat, epoll_event, syscall, setjmp...):
      // the translator's guest definition (ADR 0047).
      if (void* g = gesher::arm64::GuestSymbol(name)) {
        *out = reinterpret_cast<uint64_t>(g);
        return true;
      }
    }
    if (!rs.found) {
      if (ELF64_ST_BIND(sym->st_info) == STB_WEAK) { *out = 0; return true; }
      if (lib->stub_unresolved) {
        // An unresolved import: a host stub that reports the call, bound to a
        // guest trampoline so the guest can call it.
        void* stub = MakeUnresolvedStub(lib, name);
        void* bound = stub ? gesher::arm64::BindHostFunction(stub) : nullptr;
        if (bound == nullptr) {
          Fail(error, lib->name + ": cannot allocate unresolved import '" + name + "'");
          return false;
        }
        *out = reinterpret_cast<uint64_t>(bound);
        NoteLoad(lib, "gesher elf: %s: '%s' is not implemented (stubbed)\n",
                 lib->name.c_str(), name);
        return true;
      }
      Fail(error, lib->name + ": unresolved symbol '" + name + "'");
      return false;
    }
    bool is_func = as_function || ELF64_ST_TYPE(sym->st_info) == STT_FUNC ||
                   ELF64_ST_TYPE(sym->st_info) == STT_GNU_IFUNC;
    if (is_func && rs.lib == nullptr) {
      // A host function: bind a guest trampoline the guest calls (SVC bridge).
      *out = reinterpret_cast<uint64_t>(gesher::arm64::BindHostFunction(rs.address));
      if (*out == 0) {
        Fail(error, lib->name + ": cannot bind host import '" + name + "'");
        return false;
      }
    } else {
      // A guest function, or any data object (shared address space).
      *out = reinterpret_cast<uint64_t>(rs.address);
    }
    return true;
  };

  switch (type) {
    case R_AARCH64_RELATIVE:
      *where = reinterpret_cast<uint64_t>(lib->load_bias) + r.r_addend;
      break;
    case R_AARCH64_JUMP_SLOT: {
      uint64_t v;
      if (!resolve_value(true, &v)) return false;
      *where = v;
      break;
    }
    case R_AARCH64_GLOB_DAT:
    case R_AARCH64_ABS64: {
      uint64_t v;
      if (!resolve_value(false, &v)) return false;
      *where = v + r.r_addend;
      break;
    }
    case R_AARCH64_IRELATIVE: {
      // The resolver is guest code; it returns the resolved guest address.
      *where = gesher::arm64::CallIfuncResolver(lib->load_bias + r.r_addend);
      break;
    }
    case R_AARCH64_TLS_TPREL64:
    case R_AARCH64_TLSDESC: {
      // Initial-exec (TPREL: the offset from the thread pointer, TPIDR_EL0) and
      // TLSDESC (general dynamic, what -fPIC code uses on arm64): both resolve
      // to a static offset, since every guest TLS module is in the static
      // area; a TLSDESC's resolver returns its second word.
      const Library* def = lib;
      uint64_t sym_value = 0;
      if (sym_index != 0) {
        const Elf64_Sym* sym = &lib->symtab[sym_index];
        if (sym->st_shndx != SHN_UNDEF) {
          sym_value = sym->st_value;
        } else {
          ResolvedSymbol rs = ResolveForReloc(lib, sym);
          if (!rs.found || rs.lib == nullptr || rs.sym == nullptr) {
            Fail(error, lib->name + ": unresolved TLS symbol '" + (lib->strtab + sym->st_name) + "'");
            return false;
          }
          def = rs.lib;
          sym_value = rs.sym->st_value;
        }
      }
      if (!def->tls.present || !def->tls.is_static) {
        Fail(error, lib->name + ": TLS relocation against a module without static TLS");
        return false;
      }
      uint64_t offset = static_cast<uint64_t>(def->tls.tp_offset) + sym_value + r.r_addend;
      if (type == R_AARCH64_TLSDESC) {
        where[0] = reinterpret_cast<uint64_t>(gesher::arm64::TlsDescStatic());
        where[1] = offset;
      } else {
        *where = offset;
      }
      break;
    }
    default:
      Fail(error, lib->name + ": unsupported aarch64 relocation type " + std::to_string(type));
      return false;
  }
  return true;
}

bool ApplyRelr(Library* lib, std::string* error) {
  // DT_RELR: a compact encoding of R_X86_64_RELATIVE relocations.
  uint64_t* where = nullptr;
  auto writable = [&](uint64_t* w) {
    if (EnsureWritable(lib, w, sizeof(*w))) return true;
    Fail(error, lib->name + ": cannot make a relocated page writable");
    return false;
  };
  for (size_t i = 0; i < lib->relr_count; ++i) {
    Elf64_Relr entry = lib->relr[i];
    if ((entry & 1) == 0) {
      where = reinterpret_cast<uint64_t*>(lib->load_bias + entry);
      if (!writable(where)) return false;
      *where += reinterpret_cast<uint64_t>(lib->load_bias);
      ++where;
    } else {
      // A bitmap of the next 63 words.
      uint64_t bits = entry >> 1;
      for (uint64_t* w = where; bits != 0; bits >>= 1, ++w) {
        if (bits & 1) {
          if (!writable(w)) return false;
          *w += reinterpret_cast<uint64_t>(lib->load_bias);
        }
      }
      where += 63;
    }
  }
  return true;
}

// DT_ANDROID_RELA: "APS2", then SLEB128s: the count, the first r_offset, and
// groups (size, flags, the fields the flags say the group shares, then each
// relocation's own fields). bionic's linker/linker_reloc_iterators.h. NDK
// libraries linked with --pack-dyn-relocs=android carry all their non-PLT
// relocations here (libwaze.so: 281843; their GOT, .init_array and
// .data.rel.ro are zeros in the file until these are applied).
// Validation checks every group and encoded field without materializing its
// relocations. The application pass may only consume that same owned, validated
// snapshot; it reconstructs values once and calls the visitor in wire order.
bool PackedSegmentExtent(const Library* lib, const Elf64_Phdr& ph, uintptr_t first_vaddr,
                         size_t& start, size_t& end) {
  if (ph.p_type != PT_LOAD || ph.p_vaddr < first_vaddr) return false;
  const uint64_t offset = ph.p_vaddr - first_vaddr;
  if (offset > lib->map_size || ph.p_memsz > lib->map_size - offset) return false;
  start = offset;
  end = offset + ph.p_memsz;
  return true;
}

bool PackedProtectionReadable(const Library* lib, uint32_t flags) {
  // Writable mappings are readable on Windows. LoadProt also grants read
  // access to guest code that the translator reads as data.
  return (LoadProt(lib, flags) & (PROT_READ | PROT_WRITE)) != 0;
}

bool PackedPageReadable(const Library* lib, uintptr_t base, uintptr_t first_vaddr, size_t page) {
  if (lib->made_writable.count(base + page) != 0) return true;
  // ProtectSegments applies headers in file order, so the last owner controls
  // a copied page shared by overlapping PT_LOAD segments.
  for (uint16_t i = lib->file_phnum; i > 0; --i) {
    const Elf64_Phdr& ph = lib->file_phdr[i - 1];
    size_t start, end;
    if (PackedSegmentExtent(lib, ph, first_vaddr, start, end) &&
        PageDown(start) <= page && page < PageUp(end)) {
      return PackedProtectionReadable(lib, ph.p_flags);
    }
  }
  return false;
}

bool ReadablePackedRange(const Library* lib, const uint8_t* data, size_t size) {
  const uintptr_t base = reinterpret_cast<uintptr_t>(lib->base);
  uintptr_t cursor = reinterpret_cast<uintptr_t>(data);
  if (lib->base == nullptr || lib->map_size > UINTPTR_MAX - base ||
      cursor < base || cursor - base > lib->map_size ||
      size > lib->map_size - (cursor - base) || size > UINTPTR_MAX - cursor) return false;
  const uintptr_t end = cursor + size;
  // Work relative to the reservation, including nonzero ELF virtual bases
  // whose load bias is represented by unsigned address subtraction.
  const uintptr_t first_vaddr = base - reinterpret_cast<uintptr_t>(lib->load_bias);
  while (cursor < end) {
    uintptr_t covered = cursor;
    // Keep writable mappings and declared readable byte extents as coverage
    // sources. The unassigned gaps in a reservation supply no coverage.
    for (const auto& range : lib->writable) {
      if (range.first <= cursor && cursor < range.second) covered = std::max(covered, range.second);
    }
    for (uint16_t i = 0; i < lib->file_phnum; ++i) {
      const Elf64_Phdr& ph = lib->file_phdr[i];
      size_t start, limit;
      if (PackedSegmentExtent(lib, ph, first_vaddr, start, limit) &&
          base + start <= cursor && cursor < base + limit && PackedProtectionReadable(lib, ph.p_flags)) {
        covered = std::max(covered, base + limit);
      }
    }
    // A reservation alone does not make gaps between file views readable.
    if (covered == cursor) return false;
    if (lib->overlapping_load_pages) {
      const size_t page = PageDown(cursor - base);
      if (!PackedPageReadable(lib, base, first_vaddr, page)) return false;
      const size_t page_remaining = kPageSize - (cursor - base - page);
      covered = cursor + std::min<uintptr_t>(covered - cursor, page_remaining);
    }
    cursor = std::min(covered, end);
  }
  return true;
}

template <bool ValidateOnly, typename Visit>
bool DecodeAndroidRela(const uint8_t* p, size_t size, Visit&& visit, std::string* error) {
  if (size < 4 || std::memcmp(p, "APS2", 4) != 0) {
    Fail(error, "DT_ANDROID_RELA is not APS2-packed");
    return false;
  }
  const uint8_t* end = p + size;
  p += 4;
  bool ok = true;
  auto sleb = [&]() -> uint64_t {
    uint64_t value = 0;
    unsigned shift = 0;
    uint8_t byte = 0;
    do {
      if constexpr (ValidateOnly) {
        if (p >= end) {
          ok = false;
          return 0;
        }
      }
      byte = *p++;
      if (shift < 64) value |= static_cast<uint64_t>(byte & 0x7f) << shift;
      shift += 7;
    } while (byte & 0x80);
    if (shift < 64 && (byte & 0x40)) value |= ~uint64_t{0} << shift;
    return value;
  };
  constexpr uint64_t kGroupedByInfo = 1, kGroupedByOffsetDelta = 2, kGroupedByAddend = 4,
                     kGroupHasAddend = 8;
  const uint64_t count = sleb();
  Elf64_Rela r{};
  r.r_offset = sleb();
  uint64_t decoded = 0;
  while (ok && decoded < count) {
    const uint64_t group_size = sleb();
    const uint64_t flags = sleb();
    if (!ok || group_size == 0 || group_size > count - decoded) {
      ok = false;
      break;
    }
    const uint64_t delta = (flags & kGroupedByOffsetDelta) ? sleb() : 0;
    if (flags & kGroupedByInfo) r.r_info = sleb();
    if ((flags & kGroupHasAddend) && (flags & kGroupedByAddend)) {
      r.r_addend = static_cast<int64_t>(static_cast<uint64_t>(r.r_addend) + sleb());
    } else if (!(flags & kGroupHasAddend)) {
      r.r_addend = 0;
    }
    if constexpr (ValidateOnly) {
      // Each member has the same number of ungrouped SLEB128 fields. Only
      // their terminating bytes matter to validation: no offsets or addends
      // need to be decoded twice. Fully grouped members have no encoded
      // fields, so even a large group is validated in constant work.
      const uint64_t fields = !(flags & kGroupedByOffsetDelta) +
                              !(flags & kGroupedByInfo) +
                              ((flags & kGroupHasAddend) && !(flags & kGroupedByAddend));
      if (fields != 0) {
        if (group_size > static_cast<uint64_t>(end - p) / fields) {
          ok = false;
          break;
        }
        uint64_t left = group_size * fields;
        while (left != 0 && p < end) left -= (*p++ & 0x80) == 0;
        if (left != 0) {
          ok = false;
          break;
        }
      }
      decoded += group_size;
      continue;
    }
    for (uint64_t i = 0; ok && i < group_size; ++i) {
      r.r_offset += (flags & kGroupedByOffsetDelta) ? delta : sleb();
      if (!(flags & kGroupedByInfo)) r.r_info = sleb();
      if ((flags & kGroupHasAddend) && !(flags & kGroupedByAddend)) {
        r.r_addend = static_cast<int64_t>(static_cast<uint64_t>(r.r_addend) + sleb());
      }
      if (ok && !visit(r)) return false;
    }
    decoded += group_size;
  }
  if (!ok) {
    Fail(error, "malformed DT_ANDROID_RELA (APS2) relocations");
    return false;
  }
  return true;
}

bool RelocateObject(Library* lib, std::string* error);

// The unresolved-import notes of one object's relocation go out in one write:
// a write to the log can take tens of milliseconds (a process's stderr is a
// file shared by the app's processes), and libxul.so has some forty.
bool Relocate(Library* lib, std::string* error) {
  const bool ok = RelocateObject(lib, error);
  if (!lib->load_notes.empty()) {
    std::fwrite(lib->load_notes.data(), 1, lib->load_notes.size(), stderr);
    std::fflush(stderr);
    std::string().swap(lib->load_notes);
  }
  return ok;
}

bool RelocateObject(Library* lib, std::string* error) {
  // DT_RELR is arch-neutral (load-bias add).
  if (lib->relr && !ApplyRelr(lib, error)) return false;
  // Keep the original validate-before-apply and snapshot semantics. A regular
  // RELA, packed relocation or IFUNC may overwrite mapped APS2 metadata, and a
  // resolver may reenter this loader. Own only its compact bytes for this load;
  // do not retain an expanded 24-byte record for every relocation.
  std::vector<uint8_t> packed;
  if (lib->android_rela != nullptr) {
    // Preserve the old header-only rejection: an invalid signature must not
    // make us copy or inspect the rest of the claimed section.
    if (lib->android_rela_size < 4) {
      Fail(error, "DT_ANDROID_RELA is not APS2-packed");
      return false;
    }
    if (!ReadablePackedRange(lib, lib->android_rela, 4)) {
      Fail(error, "DT_ANDROID_RELA header is outside readable load segments");
      return false;
    }
    if (std::memcmp(lib->android_rela, "APS2", 4) != 0) {
      Fail(error, "DT_ANDROID_RELA is not APS2-packed");
      return false;
    }
    if (!ReadablePackedRange(lib, lib->android_rela, lib->android_rela_size)) {
      Fail(error, "DT_ANDROID_RELA is outside readable load segments");
      return false;
    }
    packed.assign(lib->android_rela, lib->android_rela + lib->android_rela_size);
    if (!DecodeAndroidRela<true>(packed.data(), packed.size(),
                                [](const Elf64_Rela&) { return true; }, error)) return false;
  }
  if (lib->is_aarch64) {
    for (size_t i = 0; i < lib->rela_count; ++i) {
      if (!ApplyRelaAarch64(lib, lib->rela[i], error)) return false;
    }
    if (!packed.empty() &&
        !DecodeAndroidRela<false>(packed.data(), packed.size(),
                                 [&](const Elf64_Rela& r) { return ApplyRelaAarch64(lib, r, error); },
                                 error)) return false;
    for (size_t i = 0; i < lib->jmprel_count; ++i) {
      if (!ApplyRelaAarch64(lib, lib->jmprel[i], error)) return false;
    }
    return true;
  }
  for (size_t i = 0; i < lib->rela_count; ++i) {
    if (!ApplyRela(lib, lib->rela[i], error)) return false;
  }
  if (!packed.empty() &&
      !DecodeAndroidRela<false>(packed.data(), packed.size(),
                               [&](const Elf64_Rela& r) { return ApplyRela(lib, r, error); },
                               error)) return false;
  for (size_t i = 0; i < lib->jmprel_count; ++i) {
    if (!ApplyRela(lib, lib->jmprel[i], error)) return false;
  }
  return true;
}

// What init functions get (SetInitArguments): bionic's linker calls them as
// (argc, argv, envp). Under g_mutex for writes; read when running init.
int g_init_argc = 0;
char** g_init_argv = nullptr;
char** g_init_envp = nullptr;

using InitFn = void (SYSV*)(int, char**, char**);

void CallInit(void (SYSV* f)()) {
  if (f == nullptr || f == reinterpret_cast<void (SYSV*)()>(-1)) return;
  LoaderMutex::AppCode app(g_mutex);
  reinterpret_cast<InitFn>(f)(g_init_argc, g_init_argv, g_init_envp);
}

void RunInit(Library* lib) {
  if (lib->init_done) return;
  lib->init_done = true;
  if (lib->is_aarch64) {
    // Init functions are guest code: run them through the translator with the
    // same (argc, argv, envp) arguments.
    uint64_t args[3] = {static_cast<uint64_t>(g_init_argc), reinterpret_cast<uint64_t>(g_init_argv),
                        reinterpret_cast<uint64_t>(g_init_envp)};
    auto guest_init = [&](void (SYSV* f)()) {
      if (f == nullptr || f == reinterpret_cast<void (SYSV*)()>(-1)) return;
      LoaderMutex::AppCode app(g_mutex);
      gesher::arm64::Call(reinterpret_cast<void*>(f), args, 3);
    };
    for (size_t i = 0; i < lib->preinit_array_count; ++i) guest_init(lib->preinit_array[i]);
    for (Library* dep : lib->dependencies) RunInit(dep);
    guest_init(lib->init_func);
    for (size_t i = 0; i < lib->init_array_count; ++i) guest_init(lib->init_array[i]);
    lib->init_order = ++g_init_order;
    return;
  }
  // An executable's DT_PREINIT_ARRAY runs before its other initializers.
  for (size_t i = 0; i < lib->preinit_array_count; ++i) CallInit(lib->preinit_array[i]);
  for (Library* dep : lib->dependencies) RunInit(dep);
  if (lib->init_func) CallInit(lib->init_func);
  for (size_t i = 0; i < lib->init_array_count; ++i) CallInit(lib->init_array[i]);
  lib->init_order = ++g_init_order;
}

// One reference for the caller, taken before a constructor may re-enter the
// loader. Null for an object whose finalizers this thread is running.
Library* OpenReferenceLocked(Library* lib, bool keep_resident, const char* reason = nullptr) {
  if (lib == nullptr || lib->is_closing) return nullptr;
  ++lib->open_references;
  if (keep_resident && !lib->keep_resident) {
    lib->keep_resident = true;
    lib->resident_reason = reason != nullptr ? reason : "RTLD_NODELETE";
  }
  RunInit(lib);
  return lib;
}

void ReleaseUnresolvedImports(Library* lib) {
  for (void* stub : lib->unresolved_functions) {
    if (lib->is_aarch64) gesher::arm64::UnbindHostFunction(stub);
  }
  for (uint8_t* page : lib->unresolved_pages) VirtualFree(page, 0, MEM_RELEASE);
  if (lib->unresolved_data != nullptr) {
    {
      std::lock_guard<std::mutex> lock(g_data_mutex);
      g_data_owners.erase(std::remove(g_data_owners.begin(), g_data_owners.end(), lib),
                          g_data_owners.end());
    }
    VirtualFree(lib->unresolved_data, 0, MEM_RELEASE);
  }
}

// A pending image has never been returned to application code. Withdraw every
// consumer of its storage before unmapping it; committed libraries retain their
// existing process lifetime (successful dlclose/unload is a separate concern).
void DiscardLibrary(Library* lib) {
  if (lib == nullptr) return;
  if (lib->guest_code_registered) gesher::arm64::RemoveCode(lib->base, lib->map_size);
  if (lib->tls.present) {
    if (lib->is_aarch64) {
      if (lib->tls.is_static) gesher::arm64::TlsRollback(lib->tls.tp_offset, lib->tls.total_size);
    } else if (lib->tls.module_id != 0) {
      TlsRollbackModule(&lib->tls);
    }
  }
  lib->rewrite_registration.reset();
  ReleaseUnresolvedImports(lib);
  if (lib->mapped_by_caller) {
    // The caller's reservation (android_dlopen_ext): what was mapped over it
    // becomes PROT_NONE again and stays the caller's.
    GiveBackCallerRanges(lib);
  } else if (lib->base != nullptr) {
    munmap(lib->base, lib->map_size);
  }
  delete lib;
}

using PendingLibrary = std::unique_ptr<Library, decltype(&DiscardLibrary)>;

// Nested IFUNC loads may load independent objects. A request for a still-pending
// outer object gets a diagnostic instead of an incomplete public handle. This
// is not a claim of Android's exact error behavior: the pinned Bionic path
// reaches an unread ElfReader precondition. See docs/native-load-transactions.md.
thread_local std::vector<const std::vector<Library*>*> g_pending_scopes;

// Another thread's collection is running finalizers or unmapping (only
// possible while it does not hold the loader lock): wait for it to finish,
// without the lock, then let the caller look again. Bionic serializes dlopen
// and dlclose under one lock, so an open never sees a half-unloaded library.
// The closer itself (a finalizer that opens) does not wait.
void WaitForCollectionLocked() {
  // Not from inside a load transaction (an IFUNC resolver's dlopen): its
  // unpublished graph must not be seen by another thread.
  while (g_collecting_closes && !t_collecting_closes && g_pending_scopes.empty()) {
    uint64_t finished;
    {
      std::lock_guard<std::mutex> lock(g_collection_mutex);
      finished = g_collections_finished;
    }
    const LoaderMutex::Held held = g_mutex.UnlockAll();
    {
      std::unique_lock<std::mutex> lock(g_collection_mutex);
      g_collection_cv.wait(lock, [finished] { return g_collections_finished != finished; });
    }
    g_mutex.Relock(held);
  }
}

bool IsPending(const std::string& name, const std::optional<ImageIdentity>& id) {
  for (const auto* scope : g_pending_scopes) {
    if (id) {
      if (FindFile(*scope, *id)) return true;
      continue;
    }
    for (Library* lib : *scope) {
      if (lib->name == name || lib->soname == name) return true;
    }
  }
  return false;
}

bool ExpandRunpathDirectory(std::string& directory, std::string_view origin) {
  const std::pair<std::string_view, std::string_view> tokens[] = {
      {"${ORIGIN}", origin}, {"$ORIGIN", origin}, {"${LIB}", "lib64"}, {"$LIB", "lib64"}};
  for (size_t pos = 0; (pos = directory.find('$', pos)) != std::string::npos;) {
    const auto suffix = std::string_view(directory).substr(pos);
    const auto* token = std::find_if(std::begin(tokens), std::end(tokens),
                                    [&](const auto& item) { return suffix.starts_with(item.first); });
    if (token == std::end(tokens)) {
      ++pos;
      continue;
    }
    if (token->second.empty()) return false;
    auto replacement = token->second;
    // "$ORIGIN/foo" at the filesystem root is "/foo". A double leading
    // slash would request UNC on Windows.
    if (replacement.ends_with('/') && suffix.substr(token->first.size()).starts_with('/')) {
      replacement.remove_suffix(1);
    }
    directory.replace(pos, token->first.size(), replacement);
    pos += replacement.size();
  }
  return true;
}

// Expand after splitting so a drive colon in the Windows location of the
// object remains in its path. Both supported guest ABIs use lib64.
std::vector<std::string> RunpathDirectories(std::string_view runpath, std::string_view origin) {
  std::vector<std::string> result;
  while (!runpath.empty()) {
    const size_t separator = runpath.find(':');
    std::string directory(runpath.substr(0, separator));
    if (!directory.empty() && ExpandRunpathDirectory(directory, origin)) {
      result.push_back(std::move(directory));
    }
    if (separator == std::string_view::npos) break;
    runpath.remove_prefix(separator + 1);
  }
  return result;
}

std::string FindDependencyPath(const std::string& name, const LoadOptions& options,
                               const std::vector<std::string>& runpaths) {
  for (const auto* paths : {&options.environment_search_paths, &runpaths, &options.search_paths}) {
    for (const auto& directory : *paths) {
      std::string candidate = directory + (directory.ends_with('/') ? "" : "/") + name;
      struct stat st {};
      if (stat(candidate.c_str(), &st) == 0) return candidate;
    }
  }
  return {};
}

class LoadTransaction {
 public:
  LoadTransaction() { g_pending_scopes.push_back(&scope_); }
  ~LoadTransaction() {
    // Registrations are withdrawn while their FileImages and other graph nodes
    // still exist. No finalizers run for objects whose constructors never ran.
    for (auto it = nodes_.rbegin(); it != nodes_.rend(); ++it) (*it)->library.reset();
    g_pending_scopes.pop_back();
    CollectClosedGroups();
  }

  // `path`: the root's file (null for an object loaded from memory).
  Library* Load(const char* name, const char* path, const FileImage* file,
                const uint8_t* data, size_t size,
                const LoadOptions& options, std::string* error) {
    Library* root = Stage(name, path, file, data, size, options, error, nullptr);
    if (root == nullptr) return nullptr;
    for (const auto& node : nodes_) {
      if (!Prepare(*node, error)) return nullptr;
    }
    CollectPendingGlobals(root);
    if (!Link(root, error)) return nullptr;
    for (const auto& node : nodes_) {
      Library* lib = node->library.get();
      if (!ProtectSegments(lib, node->data, error)) return nullptr;
      if (!lib->is_aarch64 && lib->fs.self_unpacking &&
          !DeferUnpackedCode(lib->name.c_str(), node->data, lib->load_bias, error)) return nullptr;
    }
    // Reserve before publication: there is no remaining recoverable operation
    // after TLS images become available to existing/new threads.
    Loaded().reserve(Loaded().size() + nodes_.size());
    for (const auto& node : nodes_) DebugMapReserveLocked(node->library.get());
    auto& global_group = RelocationGlobals();
    global_group.reserve(global_group.size() + pending_globals_.size());
    for (const auto& node : nodes_) {
      Library* lib = node->library.get();
      if (lib->tls.present) {
        if (lib->is_aarch64) {
          if (lib->tls.is_static) {
            gesher::arm64::TlsPublish(lib->tls.tp_offset, lib->tls.init_image,
                                     lib->tls.init_size, lib->tls.total_size);
          }
          lib->tls.ready = true;
        } else {
          TlsPublishModule(&lib->tls);
        }
      }
      lib->load_group_root = root;
      lib->load_scope = nullptr;
      lib->pending_globals = nullptr;
      lib->writable = {};
      lib->made_writable.clear();
      lib->file_phdr = nullptr;
      lib->file_phnum = 0;
      Loaded().push_back(lib);
      ++g_load_count;
      DebugMapAddLocked(lib, false);
      // An object in a caller's reservation is one munmap and MAP_FIXED look
      // for before its constructors run: a fork from another thread while
      // they run (LoaderMutex::AppCode) copies the complete tables.
      if (lib->mapped_by_caller) {
        std::lock_guard<std::mutex> lock(g_reserved_mutex);
        g_reserved_objects.push_back(lib);
        ++g_reserved_count;
      }
    }
    global_group.insert(global_group.end(), pending_globals_.begin(), pending_globals_.end());
    // The graph is complete before a constructor can re-enter the loader.
    for (const auto& node : nodes_) node->library.release();
    if (options.main_executable) return OpenReferenceLocked(root, true, "main executable");
    return OpenReferenceLocked(root, options.keep_resident);
  }

 private:
  enum class State { kMapped, kPrepared, kLinking, kLinked };
  struct Node {
    PendingLibrary library{nullptr, DiscardLibrary};
    std::unique_ptr<FileImage> image;
    const uint8_t* data = nullptr;
    size_t size = 0;
    LoadOptions options;
    State state = State::kMapped;
  };
  std::vector<std::unique_ptr<Node>> nodes_;
  std::vector<Library*> scope_;
  std::vector<Library*> pending_globals_;

  void CollectPendingGlobals(Library* root) {
    if (std::none_of(scope_.begin(), scope_.end(),
                     [](const Library* lib) { return lib->relocation_global; })) return;
    std::vector<Library*> pending{root};
    std::set<Library*> seen{root};
    for (size_t i = 0; i < pending.size(); ++i) {
      Library* library = pending[i];
      if (library->relocation_global) pending_globals_.push_back(library);
      for (Library* dependency : library->dependencies) {
        if (dependency->load_scope == &scope_ && seen.insert(dependency).second) {
          pending.push_back(dependency);
        }
      }
    }
  }

  // `file`: the object's file, or a range of one (file->offset: where `data`
  // starts in it, LoadFileRange); null for an object loaded from memory.
  Library* Stage(const char* name, const char* path, const FileImage* file,
                 const uint8_t* data, size_t size,
                 const LoadOptions& options, std::string* error,
                 std::unique_ptr<FileImage> image) {
    const auto id = file ? file->id : std::nullopt;
    if (IsPending(name, id)) {
      Fail(error, std::string(name) + ": recursive load while relocation is unfinished");
      return nullptr;
    }
    if (size < sizeof(Elf64_Ehdr)) {
      Fail(error, std::string(name) + ": too small to be ELF");
      return nullptr;
    }
    const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
    if (std::memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr->e_ident[EI_CLASS] != ELFCLASS64 || ehdr->e_ident[EI_DATA] != ELFDATA2LSB ||
        (ehdr->e_machine != EM_X86_64 && ehdr->e_machine != EM_AARCH64) ||
        ehdr->e_type != ET_DYN) {
      Fail(error, std::string(name) + ": not an ELF64 little-endian x86-64 or aarch64 shared object");
      return nullptr;
    }
    bool aarch64 = ehdr->e_machine == EM_AARCH64;
    if (aarch64 && !gesher::arm64::EnsureLoaded()) {
      Fail(error, std::string(name) + ": arm64 translator is not available");
      return nullptr;
    }
    auto node = std::make_unique<Node>();
    node->library.reset(new Library());
    Library* lib = node->library.get();
    lib->name = name;
    lib->path = path != nullptr ? AbsolutePath(path) : std::string(name);
    lib->file_id = id;
    lib->is_aarch64 = aarch64;
    // A file without a path of its own: a range of one (LoadFileRange).
    lib->from_file_range = path == nullptr && file != nullptr;
    lib->stub_unresolved = options.stub_unresolved_functions;
    lib->load_scope = &scope_;
    lib->pending_globals = &pending_globals_;
    lib->relocation_global = options.main_executable;
    node->data = data;
    node->size = size;
    node->options = options;
    node->image = std::move(image);
    if (!MapSegments(lib, data, size, file ? file->fd : -1, file ? file->offset : 0,
                     options, error)) return nullptr;
    std::string_view runpath;
    if (!ParseDynamic(lib, data, options.main_executable, &runpath, error)) return nullptr;
    std::string_view origin;
    if (path != nullptr) {
      const size_t slash = lib->path.find_last_of("/\\");
      if (slash != std::string::npos) origin = std::string_view(lib->path).substr(0, slash == 0 ? 1 : slash);
    }
    const auto runpaths = RunpathDirectories(runpath, origin);
    TraceMapping(*lib);
    nodes_.push_back(std::move(node));
    scope_.push_back(lib);
    // Discover every dependency before allocating TLS, rewriting code or
    // running any resolver. A cycle finds its already-mapped private node.
    for (const std::string& soname : lib->needed) {
      const bool by_name = soname.find_first_of("/\\") == std::string::npos;
      Library* dep = by_name ? FindSoname(Loaded(), soname) : nullptr;
      if (dep == nullptr && by_name) dep = FindSoname(scope_, soname);
      if (dep == nullptr) {
        const std::string found = by_name ? FindDependencyPath(soname, options, runpaths) : soname;
        if (found.empty()) {
          if (options.allow_shimmed_needed) continue;
          Fail(error, lib->name + ": cannot find needed library " + soname);
          return nullptr;
        }
        auto child_image = std::make_unique<FileImage>();
        if (!OpenImage(found.c_str(), child_image.get(), error)) return nullptr;
        if (child_image->id) {
          dep = FindFile(scope_, *child_image->id);
          if (dep == nullptr) dep = FindFile(Loaded(), *child_image->id);
        }
        if (dep != nullptr) {
          if (dep->is_closing) {
            Fail(error, lib->name + ": dependency is being unloaded: " + soname);
            return nullptr;
          }
          lib->dependencies.push_back(dep);
          continue;
        }
        if (!MapImage(found.c_str(), child_image.get(), error)) return nullptr;
        FileImage* source = child_image.get();
        LoadOptions child_options = options;
        child_options.main_executable = false;
        // The caller's reservation is the named object's alone
        // (ANDROID_DLEXT_RESERVED_ADDRESS_RECURSIVE is not supported).
        child_options.use_reserved = false;
        child_options.reserved_addr = nullptr;
        child_options.reserved_size = 0;
        child_options.reserved_hint = false;
        dep = Stage(soname.c_str(), found.c_str(), source, source->data, source->size,
                    child_options, error, std::move(child_image));
        if (dep == nullptr) return nullptr;
      }
      if (dep->is_closing) {
        Fail(error, lib->name + ": dependency is being unloaded: " + soname);
        return nullptr;
      }
      lib->dependencies.push_back(dep);
    }
    return lib;
  }

  bool Prepare(Node& node, std::string* error) {
    Library* lib = node.library.get();
    size_t executable_tls_size = 0;
    if (lib->tls.present) {
      if (lib->is_aarch64) {
        lib->tls.tp_offset = gesher::arm64::TlsRegister(lib->tls.total_size, lib->tls.align);
        lib->tls.is_static = lib->tls.tp_offset >= 0;
        if (!lib->tls.is_static) {
          Fail(error, lib->name + ": cannot reserve static ARM64 TLS");
          return false;
        }
      } else {
        bool executable = node.options.main_executable && lib->has_interp;
        if ((executable && lib->text_relocations) || !TlsAssignModule(&lib->tls, executable)) {
          Fail(error, lib->name + ": incompatible TLS layout or text relocations");
          return false;
        }
        if (executable) executable_tls_size = static_cast<size_t>(-lib->tls.tp_offset);
      }
    }
    if (lib->is_aarch64) {
      lib->guest_code_registered = true;
      RegisterGuestCode(lib, node.data);
    } else if (!RewriteFsAccesses(lib->name.c_str(), node.data,
                                  node.size, lib->load_bias,
                                  lib->base, lib->map_size, &lib->fs, error,
                                  executable_tls_size, &lib->rewrite_registration)) {
      return false;
    }
    node.state = State::kPrepared;
    return true;
  }

  bool Link(Library* lib, std::string* error) {
    Node* node = nullptr;
    for (const auto& candidate : nodes_) {
      if (candidate->library.get() == lib) { node = candidate.get(); break; }
    }
    if (node == nullptr || node->state == State::kLinked || node->state == State::kLinking)
      return true;  // a committed dependency or an edge closing a cycle
    node->state = State::kLinking;
    for (Library* dep : lib->dependencies) if (!Link(dep, error)) return false;
    if (!Relocate(lib, error)) return false;
    if (lib->tls.present && lib->mapped_by_caller && lib->tls.init_size != 0) {
      // The caller may unmap its reservation while the library is loaded
      // (ForgetReservedMappings); its TLS module, which stays registered,
      // must not initialize new threads from those pages. A loader-owned
      // copy of the relocated image, aligned as the image is.
      const size_t align = lib->tls.align > 1 ? lib->tls.align : 1;
      lib->tls_image_copy.reset(new (std::nothrow) uint8_t[lib->tls.init_size + align]);
      if (lib->tls_image_copy == nullptr) {
        Fail(error, lib->name + ": cannot copy its TLS initialization image");
        return false;
      }
      auto at = reinterpret_cast<uintptr_t>(lib->tls_image_copy.get());
      at = (at + align - 1) & ~(uintptr_t{align} - 1);
      std::memcpy(reinterpret_cast<void*>(at), lib->tls.init_image, lib->tls.init_size);
      lib->tls.init_image = reinterpret_cast<const void*>(at);
    }
    if (lib->tls.present) {
      const bool prepared = lib->is_aarch64
          ? gesher::arm64::TlsPrepare(lib->tls.tp_offset, lib->tls.init_image,
                                     lib->tls.init_size, lib->tls.total_size)
          : TlsPrepareModule(&lib->tls);
      if (!prepared) {
        Fail(error, lib->name + ": cannot prepare relocated TLS image");
        return false;
      }
    }
    node->state = State::kLinked;
    return true;
  }

};

Library* LoadCommon(const char* name, const char* path, const FileImage* file,
                    const uint8_t* data, size_t size,
                    std::string* error, const LoadOptions& options) {
  LoadTransaction transaction;
  return transaction.Load(name, path, file, data, size, options, error);
}

}  // namespace

void SetUnresolvedHandler(UnresolvedHandler handler) { g_unresolved_handler = handler; }
void SetUnloadObserver(UnloadObserver observer) { g_unload_observer.store(observer); }

int ForEachLoaded(const std::function<int(const PhdrInfo&)>& fn) {
  std::vector<std::pair<PhdrInfo, const Library*>> infos;
  {
    std::lock_guard<LoaderMutex> lock(g_mutex);
    for (Library* lib : Loaded()) {
      if (lib->is_closed || lib->phdr == nullptr) continue;
      PhdrInfo info;
      info.addr = reinterpret_cast<uintptr_t>(lib->load_bias);
      info.name = (lib->soname.empty() ? lib->name : lib->soname).c_str();
      info.path = lib->path.c_str();
      info.phdr = lib->phdr;
      info.phnum = lib->phnum;
      info.tls_modid = lib->tls.present ? lib->tls.module_id : 0;
      info.adds = g_load_count;
      info.subs = g_unload_count;
      infos.emplace_back(info, lib);
    }
  }
  // The callback may re-enter the loader. The retirement flag excludes an
  // image withdrawn after this snapshot, and the callback pin keeps the
  // mapped headers live through a concurrent ordinary close.
  // Undone when the callback returns or is unwound through this frame's
  // destructors. A longjmp out of the callback skips them (gesher's longjmp
  // runs no host cleanups) and leaves the count raised (docs/native-libs.md).
  struct CallbackScope {
    Library* lib;
    bool listed = false;
    explicit CallbackScope(Library* l) : lib(l) {
      ++t_callback_depth;
      if (lib == nullptr) return;
      if (t_callback_libs_count > 0 && t_callback_libs[t_callback_libs_count - 1].lib == lib) {
        ++t_callback_libs[t_callback_libs_count - 1].count;
        listed = true;
      } else if (t_callback_libs_count < kCallbackStack) {
        t_callback_libs[t_callback_libs_count++] = {lib, 1};
        listed = true;
      }
    }
    ~CallbackScope() {
      --t_callback_depth;
      if (listed && --t_callback_libs[t_callback_libs_count - 1].count == 0) --t_callback_libs_count;
      if (lib == nullptr) return;
      {
        std::lock_guard<std::mutex> lock(g_callbacks_mutex);
        // Never below zero (an unlisted callback in a forked child).
        int n = lib->in_callback.load();
        while (n > 0 && !lib->in_callback.compare_exchange_weak(n, n - 1)) {
        }
      }
      g_callbacks_cv.notify_all();
      if (lib->retired.load()) {
        std::lock_guard<LoaderMutex> lock(g_mutex);
        ReclaimRetiredImage(lib);
      }
    }
  };
  for (const auto& entry : infos) {
    Library* lib = const_cast<Library*>(entry.second);
    if (lib != nullptr) {
      // Counted before the check, so ForgetReservedMappings either sees this
      // callback (and may wait for it before the pages go) or this sees
      // retired.
      lib->in_callback.fetch_add(1);
    }
    CallbackScope scope(lib);
    if (lib != nullptr && lib->retired.load()) continue;
    if (int r = fn(entry.first)) return r;
  }
  return 0;
}

bool FindAddress(const void* addr, AddressInfo* info) {
  auto a = reinterpret_cast<const uint8_t*>(addr);
  std::lock_guard<LoaderMutex> lock(g_mutex);
  for (Library* lib : Loaded()) {
    if (a < lib->base || a >= lib->base + lib->map_size) continue;
    info->soname = lib->soname.c_str();
    info->path = lib->path.c_str();
    info->base = lib->base;
    info->symbol = nullptr;
    info->symbol_addr = nullptr;
    // The symbol count: SysV hash's nchain, else scan the GNU hash chains.
    size_t count = lib->has_sysv_hash ? lib->sysv_nchain : 0;
    if (count == 0 && lib->has_gnu_hash) {
      uint32_t last = 0;
      for (uint32_t b = 0; b < lib->gnu_nbucket; ++b) last = std::max(last, lib->gnu_buckets[b]);
      if (last >= lib->gnu_symndx) {
        while ((lib->gnu_chain[last - lib->gnu_symndx] & 1) == 0) ++last;
      }
      count = last + 1;
    }
    const uint8_t* best = nullptr;
    for (size_t i = 1; i < count; ++i) {
      const Elf64_Sym* sym = &lib->symtab[i];
      if (sym->st_shndx == SHN_UNDEF || sym->st_value == 0) continue;
      int t = ELF64_ST_TYPE(sym->st_info);
      if (t != STT_FUNC && t != STT_OBJECT && t != STT_GNU_IFUNC) continue;
      const uint8_t* s = lib->load_bias + sym->st_value;
      if (s <= a && (a < s + std::max<uint64_t>(sym->st_size, 1) || sym->st_size == 0) &&
          (best == nullptr || s > best)) {
        best = s;
        info->symbol = lib->strtab + sym->st_name;
        info->symbol_addr = const_cast<uint8_t*>(s);
      }
    }
    return true;
  }
  return false;
}

void SetBionicResolver(SymbolResolver resolver) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  g_resolver = std::move(resolver);
}

void SetBionicSymbolLister(SymbolLister lister) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  g_lister = std::move(lister);
}

void ForEachBionicSymbol(const std::function<void(const char* name, void* address)>& fn) {
  SymbolLister lister;
  {
    std::lock_guard<LoaderMutex> lock(g_mutex);
    lister = g_lister;
  }
  if (lister) lister(fn);
}

bool AddPlatformImage(const void* base, size_t size, const char* path, bool first) {
  const auto* image = static_cast<const uint8_t*>(base);
  if (image == nullptr || path == nullptr || size < sizeof(Elf64_Ehdr)) return false;
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(image);
  if (std::memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 || ehdr->e_type != ET_DYN ||
      ehdr->e_machine != EM_AARCH64 || ehdr->e_phentsize != sizeof(Elf64_Phdr) ||
      ehdr->e_phoff > size || ehdr->e_phnum > (size - ehdr->e_phoff) / sizeof(Elf64_Phdr)) {
    return false;
  }
  auto lib = std::make_unique<Library>();
  lib->name = lib->path = path;
  lib->base = lib->load_bias = const_cast<uint8_t*>(image);
  lib->map_size = size;
  lib->phdr = reinterpret_cast<const Elf64_Phdr*>(image + ehdr->e_phoff);
  lib->phnum = ehdr->e_phnum;
  lib->is_aarch64 = true;
  lib->platform_image = true;
  lib->keep_resident = true;
  lib->init_done = true;
  auto inside = [size](uint64_t offset, uint64_t length) {
    return offset <= size && length <= size - offset;
  };
  const Elf64_Dyn* dynamic = nullptr;
  size_t dynamic_count = 0;
  for (uint16_t i = 0; i < lib->phnum; ++i) {
    const Elf64_Phdr& p = lib->phdr[i];
    if (p.p_type != PT_DYNAMIC) continue;
    if (!inside(p.p_vaddr, p.p_memsz) || p.p_vaddr % alignof(Elf64_Dyn) != 0) return false;
    dynamic = reinterpret_cast<const Elf64_Dyn*>(image + p.p_vaddr);
    dynamic_count = p.p_memsz / sizeof(Elf64_Dyn);
  }
  uint64_t soname = 0, hash = 0, symtab = 0, strtab = 0, strsz = 0;
  bool has_soname = false;
  for (size_t i = 0; i < dynamic_count && dynamic[i].d_tag != DT_NULL; ++i) {
    const uint64_t v = dynamic[i].d_un.d_val;
    switch (dynamic[i].d_tag) {
      case DT_SONAME: soname = v; has_soname = true; break;
      case DT_HASH: hash = v; break;
      case DT_SYMTAB: symtab = v; break;
      case DT_STRTAB: strtab = v; break;
      case DT_STRSZ: strsz = v; break;
      default: break;
    }
  }
  if (hash != 0) {
    if (symtab == 0 || strtab == 0 || strsz == 0 || !inside(strtab, strsz) ||
        image[strtab + strsz - 1] != '\0' || !inside(hash, 2 * sizeof(uint32_t)) ||
        hash % alignof(uint32_t) != 0 || symtab % alignof(Elf64_Sym) != 0) {
      return false;
    }
    const auto* words = reinterpret_cast<const uint32_t*>(image + hash);
    const uint64_t nbucket = words[0], nchain = words[1];
    if (nbucket == 0 || !inside(hash, (2 + nbucket + nchain) * sizeof(uint32_t)) ||
        !inside(symtab, nchain * sizeof(Elf64_Sym))) {
      return false;
    }
    for (uint64_t i = 0; i < nbucket + nchain; ++i) {
      if (words[2 + i] >= nchain) return false;
    }
    lib->symtab = reinterpret_cast<const Elf64_Sym*>(image + symtab);
    lib->strtab = reinterpret_cast<const char*>(image + strtab);
    lib->strtab_size = strsz;
    for (uint64_t i = 1; i < nchain; ++i) {
      if (lib->symtab[i].st_name >= strsz) return false;
    }
    lib->has_sysv_hash = true;
    lib->sysv_nbucket = static_cast<uint32_t>(nbucket);
    lib->sysv_nchain = static_cast<uint32_t>(nchain);
    lib->sysv_buckets = words + 2;
    lib->sysv_chain = words + 2 + nbucket;
  }
  if (has_soname && lib->strtab != nullptr && soname < strsz) {
    lib->soname = lib->strtab + soname;
  } else {
    const char* slash = std::strrchr(path, '/');
    lib->soname = slash != nullptr ? slash + 1 : path;
  }
  std::lock_guard<LoaderMutex> lock(g_mutex);
  auto& loaded = Loaded();
  // Platform images stay ahead of loaded objects (Android maps the program
  // and libc before any library); `first` puts this one ahead of the others.
  auto at = loaded.begin();
  if (!first) {
    while (at != loaded.end() && (*at)->platform_image) ++at;
  }
  loaded.insert(at, lib.get());
  ++g_load_count;
  DebugMapAddLocked(lib.get(), first);
  lib.release();
  return true;
}

void* DebugMap() { return &g_debug_map; }

void SetDebugMapBreak(uintptr_t r_brk) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  g_debug_map.r_brk = r_brk;
}

// Gesher's ELF loader under Android's name, /system/bin/linker64
// (compat/posix/src/system_linker.cc, ADR 0096): an ELF64 file whose PT_NOTE
// holds a "Gesher" note of type 1. It is this process's dynamic linker, not a
// library: it has no code and no symbols, so dlopen refuses it instead of
// returning an empty object.
bool IsGesherLinkerImage(const uint8_t* data, size_t size) {
  if (size < sizeof(Elf64_Ehdr)) return false;
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  if (std::memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 || ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
      ehdr->e_phentsize != sizeof(Elf64_Phdr) || ehdr->e_phoff > size ||
      ehdr->e_phnum > (size - ehdr->e_phoff) / sizeof(Elf64_Phdr)) {
    return false;
  }
  const auto* phdr = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type != PT_NOTE || phdr[i].p_offset > size || phdr[i].p_filesz < 20 ||
        phdr[i].p_filesz > size - phdr[i].p_offset) {
      continue;
    }
    const uint8_t* note = data + phdr[i].p_offset;
    uint32_t namesz, type;
    std::memcpy(&namesz, note, 4);
    std::memcpy(&type, note + 8, 4);
    if (namesz == 7 && type == 1 && std::memcmp(note + 12, "Gesher", 7) == 0) return true;
  }
  return false;
}

Library* Load(const char* path, std::string* error, const LoadOptions& options) {
  std::lock_guard<LoaderMutex> operation(g_mutex);
  WaitForCollectionLocked();
  // Name the object by its file base name.
  const char* slash = std::strrchr(path, '/');
  const char* bslash = std::strrchr(path, '\\');
  const char* base = slash && (!bslash || slash > bslash) ? slash : bslash;
  std::string name = base ? base + 1 : path;
  FileImage image;
  if (!OpenImage(path, &image, error)) return nullptr;
  if (image.id && !(options.no_load && options.reject_loaded_file)) {
    if (Library* existing = FindFile(Loaded(), *image.id)) {
      if (options.reject_loaded_file) {
        Fail(error, "ANDROID_DLEXT_FORCE_LOAD of an already loaded file is not supported");
        return nullptr;
      }
      if (existing->is_closing) {
        Fail(error, std::string(path) + " is being unloaded by its own finalizers");
        return nullptr;
      }
      return OpenReferenceLocked(existing, options.keep_resident);
    }
  }
  if (options.no_load) {
    Fail(error, std::string("library \"") + path + "\" wasn't loaded and RTLD_NOLOAD prevented it");
    return nullptr;
  }
  if (!MapImage(path, &image, error)) return nullptr;
  if (IsGesherLinkerImage(image.data, image.size)) {
    Fail(error, std::string(path) +
                    " is Gesher's ELF loader (/system/bin/linker64): the process's own dynamic "
                    "linker, not a library to load");
    return nullptr;
  }
  return LoadCommon(name.c_str(), path, &image, image.data, image.size, error, options);
}

Library* LoadFromMemory(const char* name, const void* data, size_t size, std::string* error,
                        const LoadOptions& options) {
  std::lock_guard<LoaderMutex> operation(g_mutex);
  WaitForCollectionLocked();
  if (Library* existing = FindLocked(name)) {
    if (existing->is_closing) {
      Fail(error, std::string(name) + " is being unloaded by its own finalizers");
      return nullptr;
    }
    return OpenReferenceLocked(existing, options.keep_resident);
  }
  return LoadCommon(name, nullptr, nullptr, static_cast<const uint8_t*>(data), size, error, options);
}

Library* FindFileRange(const char* path) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  // Known by the realpath-based path string (bionic matches the file's
  // device, inode and offset instead).
  for (Library* lib : Loaded()) {
    if (lib->from_file_range && lib->name == path) return lib;
  }
  return nullptr;
}

Library* LoadFileRange(const char* path, int fd, uint64_t offset, uint64_t size,
                       std::string* error, const LoadOptions& options, bool* was_loaded) {
  std::lock_guard<LoaderMutex> operation(g_mutex);
  WaitForCollectionLocked();
  // Already loaded from this path: the same object, with another reference
  // (checked and loaded under one hold of the loader's lock).
  if (was_loaded != nullptr) *was_loaded = false;
  if (Library* existing = FindFileRange(path)) {
    if (was_loaded != nullptr) *was_loaded = true;
    if (options.reject_loaded_file) {
      Fail(error, "ANDROID_DLEXT_FORCE_LOAD of an already loaded file is not supported");
      return nullptr;
    }
    if (existing->is_closing) {
      Fail(error, std::string(path) + " is being unloaded by its own finalizers");
      return nullptr;
    }
    return OpenReferenceLocked(existing, options.keep_resident);
  }
  if (options.no_load) {
    Fail(error, std::string("library \"") + path + "\" wasn't loaded and RTLD_NOLOAD prevented it");
    return nullptr;
  }
  if (offset % kPageSize != 0 || size == 0) {
    Fail(error, std::string(path) + ": not a page-aligned range of its file");
    return nullptr;
  }
  FileImage image;
  if (!OpenImage(path, &image, error, offset, size, fd)) return nullptr;
  if (!MapImage(path, &image, error)) return nullptr;
  if (IsGesherLinkerImage(image.data, image.size)) {
    Fail(error, std::string(path) +
                    " is Gesher's ELF loader (/system/bin/linker64): the process's own dynamic "
                    "linker, not a library to load");
    return nullptr;
  }
  // Named by the whole path, which is also what it reports (dladdr,
  // dl_iterate_phdr) and, without a DT_SONAME, its soname: no bare name
  // finds it, as bionic finds no library without DT_SONAME by a bare name.
  return LoadCommon(path, nullptr, &image, image.data, image.size, error, options);
}

void* Lookup(Library* library, const char* name) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  if (library == nullptr || name == nullptr || library->retired) return nullptr;
  uint32_t gh = GnuHash(name), sh = SysvHash(name);
  const Elf64_Sym* sym = FindDefinedSymbol(library, name, gh, sh);
  if (sym != nullptr) return SymbolAddress(library, sym);
  // Bionic searches the complete DT_NEEDED graph breadth first: a direct
  // dependency wins over a grandchild even when that child's parent was
  // loaded first. A shared descendant or dependency cycle is visited once.
  // Most handles have a small dependency graph. Keep its queue and visited
  // identities on this invocation's stack; nothing is cached across lookups
  // or IFUNC callbacks. Larger graphs retain the vector/set traversal below.
  constexpr size_t kInlineDependencies = 16;
  Library* inline_pending[kInlineDependencies];
  size_t inline_count = 0;
  std::vector<Library*> pending;
  std::set<Library*> seen;  // empty until the inline queue overflows
  auto enqueue = [&](Library* owner) {
    for (Library* dep : owner->dependencies) {
      if (seen.empty()) {
        if (dep == library || std::find(inline_pending, inline_pending + inline_count, dep) !=
                                  inline_pending + inline_count) continue;
        if (inline_count < kInlineDependencies) {
          inline_pending[inline_count++] = dep;
          continue;
        }
        seen.insert(library);
        seen.insert(inline_pending, inline_pending + inline_count);
        pending.assign(inline_pending, inline_pending + inline_count);
      }
      if (seen.insert(dep).second) pending.push_back(dep);
    }
  };
  enqueue(library);
  for (size_t i = 0; i < (seen.empty() ? inline_count : pending.size()); ++i) {
    Library* dep = seen.empty() ? inline_pending[i] : pending[i];
    const Elf64_Sym* s = FindDefinedSymbol(dep, name, gh, sh);
    if (s != nullptr) return SymbolAddress(dep, s);
    enqueue(dep);
  }
  return nullptr;
}

void* LookupGlobal(const char* name) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  return LookupGlobalLocked(name, nullptr, nullptr);
}

bool IsAarch64(Library* library) { return library != nullptr && library->is_aarch64; }

void* ResolveBionic(const char* name) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  return g_resolver ? g_resolver(name) : nullptr;
}

Library* OpenLoaded(const char* name, bool keep_resident) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  WaitForCollectionLocked();
  return OpenReferenceLocked(FindSoname(Loaded(), name), keep_resident);
}

Library* Find(const char* name) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  return FindLocked(name);
}

const char* Soname(Library* library) { return library ? library->soname.c_str() : ""; }

namespace {

void RunFinalizers(Library* library) {
  auto finish = [library](void (SYSV* function)()) {
    if (function == nullptr || function == reinterpret_cast<void (SYSV*)()>(-1)) return;
    LoaderMutex::AppCode app(g_mutex);
    if (library->is_aarch64) {
      gesher::arm64::Call(reinterpret_cast<void*>(function), nullptr, 0);
    } else {
      function();
    }
  };
  for (size_t i = library->fini_array_count; i-- > 0;) {
    finish(library->fini_array[i]);
  }
  finish(library->fini_func);
}

// Takes `library` out of every list: lookups, dl_iterate_phdr, dladdr, the
// arm64 translator's code ranges, the lazy %fs rewrite, the caches keyed by
// its code addresses (the unload observer). Runs none of its code. For an
// object in a caller's reservation (ForgetReservedMappings), its TLS module
// stays registered, initialized from the loader-owned copy of its image
// (tls_image_copy), and its unresolved-import stubs and placeholders stay
// allocated (a few pages; code elsewhere could still hold their addresses).
// An ordinary object retired by its last dlclose gives back its TLS, stubs
// and placeholders with its pages (ReclaimRetiredImage).
void RetireLocked(Library* library) {
  library->retired = true;  // first: ForEachLoaded's snapshots check it
  // No cache keyed by one of its code addresses may serve what is mapped
  // there next (the JNI entry stubs: a recycled or other-architecture entry).
  if (UnloadObserver observer = g_unload_observer.load()) {
    observer(library->base, library->map_size);
  }
  ++g_unload_count;
  auto& loaded = Loaded();
  loaded.erase(std::remove(loaded.begin(), loaded.end(), library), loaded.end());
  DebugMapRemoveLocked(library);
  auto& global_group = RelocationGlobals();
  global_group.erase(std::remove(global_group.begin(), global_group.end(), library), global_group.end());
  if (library->guest_code_registered) {
    gesher::arm64::RemoveCode(library->base, library->map_size);
    library->guest_code_registered = false;
  }
  library->rewrite_registration.reset();
  // The handle stays valid memory (the app may still hold it) but names
  // nothing: Lookup finds nothing in it, and it is in no list.
  library->is_closed = true;
  library->symtab = nullptr;
  library->phdr = nullptr;
  library->caller_ranges.clear();
}

// Gives back a retired ordinary object's TLS, as bionic's unload frees its
// TLS module: no thread copies its image now, its static range is cleared in
// every thread and free for a later module, and dynamic copies are freed. A
// reload is a new module, initialized from the new image in every thread,
// including threads that were alive across the unload. Before the unmap: the
// image is read by threads set up while the module is registered. False if
// the module is still registered (its image must then stay mapped).
bool RetireTls(Library* library) {
  if (!library->tls.present) return true;
  if (library->is_aarch64) {
    if (!library->tls.is_static || !library->tls.ready) return true;
    if (!gesher::arm64::TlsRetire(library->tls.tp_offset, library->tls.total_size)) return false;
    library->tls.ready = false;
    return true;
  }
  return library->tls.module_id == 0 || TlsRetireModule(&library->tls);
}

// Unmaps a retired ordinary object once nothing reads its pages: no
// dl_iterate_phdr callback is running for it and no lifetime pin (a
// thread_local destructor its own finalizer registered, which may still use
// its TLS) remains. Its TLS goes first (RetireTls).
void ReclaimRetiredImage(Library* library) {
  if (!library->reclaim_when_idle || library->in_callback.load() != 0 ||
      library->lifetime_pins != 0) return;
  library->reclaim_when_idle = false;
  if (!RetireTls(library)) {
    // New threads still copy its TLS image: keep the pages, and say so.
    std::fprintf(stderr, "gesher dl: %s: its TLS could not be retired; it stays mapped\n",
                 library->name.c_str());
    return;
  }
  if (munmap(library->base, library->map_size) != 0) {
    // The pages are still there. Keep the record that describes them, so
    // nothing takes the range for free, and say so.
    std::fprintf(stderr, "gesher dl: %s: its image could not be unmapped (errno %d); it stays "
                         "mapped\n", library->name.c_str(), errno);
    return;
  }
  ReleaseUnresolvedImports(library);
  // Drop auxiliary allocations while preserving the opaque handle's identity
  // and names already returned by dladdr or an iteration snapshot.
  library->base = nullptr;
  library->needed = std::vector<std::string>();
  library->dependencies = std::vector<Library*>();
  library->relocation_dependencies = std::vector<Library*>();
  library->unresolved_functions = std::vector<void*>();
  library->unresolved_pages = std::vector<uint8_t*>();
  library->unresolved_data_names = std::vector<const char*>();
  library->load_notes = std::string();
}

Library* LibraryForAddressLocked(const void* address) {
  const uintptr_t value = reinterpret_cast<uintptr_t>(address);
  for (Library* lib : Loaded()) {
    const uintptr_t base = reinterpret_cast<uintptr_t>(lib->base);
    if (value >= base && value - base < lib->map_size) return lib;
  }
  return nullptr;
}

// Under the loader lock, before a collection decides what is live.
void ApplyResidentAddressesLocked() {
  std::vector<const void*> addresses;
  {
    std::lock_guard<std::mutex> lock(g_resident_mutex);
    addresses.swap(g_resident_addresses);
  }
  for (const void* address : addresses) {
    if (Library* owner = LibraryForAddressLocked(address); owner && !owner->keep_resident) {
      owner->keep_resident = true;
      owner->resident_reason = "a process-lifetime atexit/atfork callback";
    }
  }
}

// Why an object is live by itself, or null.
const char* RootReason(const Library* lib) {
  if (lib->open_references != 0) return "open references";
  if (lib->lifetime_pins != 0) return "pinned by a runtime callback";
  if (lib->keep_resident) return lib->resident_reason != nullptr ? lib->resident_reason : "nodelete";
  // A reservation stays the caller's to unmap (ForgetReservedMappings), with
  // its TLS initialized from tls_image_copy. An ordinary object's TLS goes
  // with it (RetireTls).
  if (lib->mapped_by_caller) return "reserved mapping (android_dlopen_ext)";
  return nullptr;
}

// Why a collection keeps an object: by itself (`by` null) or for `by`.
struct KeptBy {
  const Library* by;
  const char* why;
};

// Objects in a caller's reservation that the caller unmapped while handles to
// them were open (ForgetReservedMappings): Close still accepts those handles.
std::vector<Library*>& ForgottenReservedObjects() {  // under g_mutex
  static std::vector<Library*> libraries;
  return libraries;
}

// The objects whose last reference or pin went since the previous collection
// (GESHER_TRACE_DL names what each one's unload kept and why).
std::vector<Library*> g_traced_closes;  // under g_mutex

void TraceCollection(const std::map<Library*, KeptBy>& live,
                     const std::vector<Library*>& retired) {
  // What the closed objects' graphs (DT_NEEDED and relocation bindings)
  // reach: the libraries this dlclose could have unloaded.
  std::vector<Library*> reached;
  std::set<Library*> seen;
  auto reach = [&](Library* lib) {
    if (lib != nullptr && !lib->retired && seen.insert(lib).second) reached.push_back(lib);
  };
  for (Library* lib : g_traced_closes) reach(lib);
  for (size_t i = 0; i < reached.size(); ++i) {
    for (Library* dep : reached[i]->dependencies) reach(dep);
    for (Library* dep : reached[i]->relocation_dependencies) reach(dep);
  }
  for (Library* lib : retired) {
    if (!seen.contains(lib)) reached.push_back(lib);
  }
  for (Library* lib : reached) {
    auto kept = live.find(lib);
    if (kept == live.end()) {
      std::fprintf(stderr, "gesher dl: dlclose: unloading %s (no reference, pin or dependent "
                           "remains)\n", lib->name.c_str());
    } else if (kept->second.by == nullptr) {
      std::fprintf(stderr, "gesher dl: dlclose: keeping %s: %s", lib->name.c_str(),
                   kept->second.why);
      if (lib->open_references != 0) std::fprintf(stderr, " (%zu)", lib->open_references);
      if (lib->lifetime_pins != 0) std::fprintf(stderr, " (%zu)", lib->lifetime_pins);
      std::fprintf(stderr, "\n");
    } else {
      std::fprintf(stderr, "gesher dl: dlclose: keeping %s: %s %s\n", lib->name.c_str(),
                   kept->second.why, kept->second.by->name.c_str());
    }
  }
}

// Unloads every load group that nothing keeps: no open reference, lifetime
// pin or resident flag of its own, no reservation, and no live object
// whose DT_NEEDED or relocations reach it (a member of a group that is in use
// keeps its group, as bionic counts references on the group's root). Their
// finalizers run in reverse order of initialization, all before any of them
// is withdrawn; then their pages go, as bionic's soinfo_unload does. Only one
// collection runs under the recursive loader lock (a finalizer's dlclose is
// collected by the running one). Pending objects can take new bindings while
// their IFUNCs call dlclose, so collection waits until their complete
// relocation transaction has published or rolled back.
void CollectClosedGroups() {
  if (!g_closes_pending || g_collecting_closes || !g_pending_scopes.empty()) return;
  g_collecting_closes = true;
  t_collecting_closes = true;
  ApplyResidentAddressesLocked();
  while (g_closes_pending) {
    g_closes_pending = false;
    std::map<Library*, KeptBy> live;
    std::vector<Library*> queue;
    auto visit = [&](Library* lib, const Library* by, const char* why) {
      if (lib != nullptr && !lib->retired && live.emplace(lib, KeptBy{by, why}).second) {
        queue.push_back(lib);
      }
    };
    for (Library* lib : Loaded()) {
      if (const char* why = RootReason(lib)) visit(lib, nullptr, why);
    }
    for (size_t i = 0; i < queue.size(); ++i) {
      Library* lib = queue[i];
      visit(lib->load_group_root, lib, "a member of its load group is in use:");
      for (Library* dep : lib->dependencies) visit(dep, lib, "DT_NEEDED by");
      for (Library* dep : lib->relocation_dependencies) {
        visit(dep, lib, "relocation-dependent: bound by");
      }
    }
    std::vector<Library*> retired;
    for (Library* lib : Loaded()) {
      if (!live.contains(lib)) retired.push_back(lib);
    }
    if (TraceDl()) TraceCollection(live, retired);
    g_traced_closes.clear();
    if (retired.empty()) break;
    std::sort(retired.begin(), retired.end(), [](Library* a, Library* b) {
      return a->init_order > b->init_order;
    });
    for (Library* lib : retired) lib->is_closing = true;
    for (Library* lib : retired) {
      if (lib->init_done && !lib->retired) RunFinalizers(lib);
    }
    for (Library* lib : retired) {
      if (lib->retired) continue;
      RetireLocked(lib);
      lib->reclaim_when_idle = true;
      ReclaimRetiredImage(lib);
    }
  }
  g_traced_closes.clear();
  g_collecting_closes = false;
  t_collecting_closes = false;
  {
    std::lock_guard<std::mutex> lock(g_collection_mutex);
    ++g_collections_finished;
  }
  g_collection_cv.notify_all();
}

// In a forked child (ElfForkChild): another thread was unloading (its
// finalizers run while a fork may take place, LoaderMutex::AppCode). That
// thread does not exist here: the child's collections must not wait for it,
// and the objects it had claimed may have run some of their finalizers. They
// stay loaded for good and are never finalized again. A fork from the
// closer's own finalizer continues its collection in the child instead.
[[maybe_unused]] void ResetCollectionAfterFork() {
  if (!g_collecting_closes || t_collecting_closes) return;
  g_collecting_closes = false;
  g_traced_closes.clear();
  for (Library* lib : Loaded()) {
    if (!lib->is_closing) continue;
    lib->is_closing = false;
    lib->keep_resident = true;
    lib->resident_reason = "partially finalized when the process forked";
  }
}

void NoteReleaseLocked(Library* library) {
  g_closes_pending = true;
  if (TraceDl()) g_traced_closes.push_back(library);
}

}  // namespace

bool Close(Library* library) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  if (library == nullptr) return false;
  // A library whose reservation the caller unmapped while it was open is
  // gone already; its handles still close.
  auto& forgotten = ForgottenReservedObjects();
  if (std::find(forgotten.begin(), forgotten.end(), library) != forgotten.end()) {
    if (library->open_references == 0) return false;
    --library->open_references;
    return true;
  }
  if (std::find(Loaded().begin(), Loaded().end(), library) == Loaded().end() ||
      library->open_references == 0) return false;
  if (--library->open_references != 0) {
    if (TraceDl()) {
      std::fprintf(stderr, "gesher dl: dlclose(%s): keeping it: %zu open reference(s) remain\n",
                   library->name.c_str(), library->open_references);
    }
    return true;
  }
  NoteReleaseLocked(library);
  CollectClosedGroups();
  return true;
}

Library* RetainForAddress(const void* address) {
  if (address == nullptr) return nullptr;
  std::lock_guard<LoaderMutex> lock(g_mutex);
  Library* owner = LibraryForAddressLocked(address);
  if (owner != nullptr) ++owner->lifetime_pins;
  return owner;
}

void ReleaseLifetimePin(Library* library) {
  if (library == nullptr) return;
  std::lock_guard<LoaderMutex> lock(g_mutex);
  if (library->lifetime_pins == 0 || --library->lifetime_pins != 0) return;
  // Already retired while pinned: only its image was waiting for this.
  if (library->retired) {
    ReclaimRetiredImage(library);
    return;
  }
  NoteReleaseLocked(library);
  CollectClosedGroups();
}

void KeepResidentForAddress(const void* address) {
  if (address == nullptr) return;
  // Not the loader lock: atexit and atfork registrations come from any thread,
  // including one a constructor is waiting for. The next collection applies it.
  std::lock_guard<std::mutex> lock(g_resident_mutex);
  if (g_resident_addresses.empty() || g_resident_addresses.back() != address) {
    g_resident_addresses.push_back(address);
  }
}

void ForgetReservedMappings(const void* addr, size_t length) {
  if (g_reserved_count.load() == 0 || length == 0) return;
  const auto begin = reinterpret_cast<uintptr_t>(addr);
  const uintptr_t end = length > UINTPTR_MAX - begin ? UINTPTR_MAX : begin + length;
  std::vector<Library*> hit;
  {
    std::lock_guard<std::mutex> lock(g_reserved_mutex);
    for (Library* lib : g_reserved_objects) {
      const auto base = reinterpret_cast<uintptr_t>(lib->base);
      if (base < end && begin < base + lib->map_size) hit.push_back(lib);
    }
  }
  if (hit.empty()) return;
  {
    std::lock_guard<LoaderMutex> operation(g_mutex);
    for (Library* lib : hit) {
      if (lib->retired) continue;
      if (std::getenv("GESHER_TRACE_DL") != nullptr) {
        std::fprintf(stderr,
                     "gesher dl: %s: its reservation was unmapped or mapped over; it is no "
                     "longer looked up (none of its code runs)\n",
                     lib->name.c_str());
      }
      RetireLocked(lib);
      ForgetReservedObject(lib);
      if (lib->open_references != 0) ForgottenReservedObjects().push_back(lib);
    }
  }
  // No dl_iterate_phdr callback starts for these objects now; one already
  // running on another thread may still read their program headers. As
  // bionic's dl_iterate_phdr holds the loader lock while dlclose unmaps, the
  // pages go only once those callbacks are done - waited for without
  // g_mutex, since a callback may look symbols up. Not when this thread is
  // itself inside a dl_iterate_phdr callback or holds g_mutex (a constructor,
  // an IFUNC resolver): waiting there could deadlock with a callback that
  // unmaps in turn or needs g_mutex, where bionic's single lock serializes
  // them. Then the pages go at once, and a callback still running on another
  // thread for that object may read them afterwards (a fault in it).
  if (t_callback_depth > 0 || LoaderMutex::HeldByThisThread()) return;
  std::unique_lock<std::mutex> lock(g_callbacks_mutex);
  for (Library* lib : hit) {
    g_callbacks_cv.wait(lock, [lib] { return lib->in_callback.load() == 0; });
  }
}

bool SetupThreadTls() { return TlsSetupThread(); }


bool GetExecutableInfo(Library* library, ExecutableInfo* info) {
  if (library == nullptr || info == nullptr) return false;
  info->entry = library->entry;
  info->phdr = library->phdr;
  info->phnum = library->phnum;
  info->base = library->base;
  info->has_interp = library->has_interp;
  info->aarch64 = library->is_aarch64;
  return true;
}

void SetInitArguments(int argc, char** argv, char** envp) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  g_init_argc = argc;
  g_init_argv = argv;
  g_init_envp = envp;
}

FsRewriteCounts FsRewrites(Library* library) {
  FsRewriteCounts c;
  if (library == nullptr) return c;
  c.stack_guard = library->fs.stack_guard;
  c.thread_pointer = library->fs.thread_ptr;
  c.stubbed = library->fs.stubbed;
  c.trapped = library->fs.trapped;
  c.decode_errors = library->fs.decode_errors;
  c.bytes_decoded = library->fs.bytes_decoded;
  c.used_unwind_info = library->fs.used_fdes;
  c.syscalls = library->fs.syscalls;
  c.self_unpacking = library->fs.self_unpacking;
  return c;
}

}  // namespace gesher::elf

#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): the list of loaded objects is complete in a forked
// child. The set holds the loader's tables (LoaderMutex's busy lock), not a
// whole operation: another thread's constructor may be waiting for this fork.
// A fork from a library constructor holds the recursive lock in outer
// frames: the child's thread is given it at that depth.
namespace gesher {
template <>
struct ForkLockTraits<elf::LoaderMutex> {
  static bool TryLock(void* l) { return static_cast<elf::LoaderMutex*>(l)->TryForFork(); }
  static void Unlock(void* l) { static_cast<elf::LoaderMutex*>(l)->UnlockForFork(); }
  static void Child(void* l) { static_cast<elf::LoaderMutex*>(l)->ChildAfterFork(); }
};
}  // namespace gesher
GESHER_FORK_LOCK(gesher::kForkOrderLoader, gesher::elf::LoaderMutex, gesher::elf::g_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLoader, std::mutex, gesher::elf::g_data_mutex);
// Objects in a caller's reservation (munmap and MAP_FIXED look them up), and
// the wait for their callbacks.
GESHER_FORK_LOCK(gesher::kForkOrderLoader, std::mutex, gesher::elf::g_reserved_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLoader, std::mutex, gesher::elf::g_callbacks_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLeaf, std::condition_variable, gesher::elf::g_callbacks_cv);
// Resident registrations (KeepResidentForAddress), and the wait of an open for
// another thread's collection (WaitForCollectionLocked).
GESHER_FORK_LOCK(gesher::kForkOrderLoader, std::mutex, gesher::elf::g_resident_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLoader, std::mutex, gesher::elf::g_collection_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLeaf, std::condition_variable, gesher::elf::g_collection_cv);
// In a forked child only the forking thread exists: each reserved object's
// count of running dl_iterate_phdr callbacks becomes this thread's own (the
// other threads' callbacks will never end, and an unmap of the reservation
// would wait for them for ever).
namespace {
bool ElfForkTry(void*) { return true; }
void ElfForkUnlock(void*) {}
void ElfForkChild(void*) {
  using namespace gesher::elf;
  auto own = [](Library* lib) {
    int n = 0;
    for (int i = 0; i < t_callback_libs_count; ++i) {
      if (t_callback_libs[i].lib == lib) n += t_callback_libs[i].count;
    }
    return n;
  };
  for (Library* lib : Loaded()) lib->in_callback.store(own(lib));
  for (Library* lib : g_reserved_objects) lib->in_callback.store(own(lib));
  ResetCollectionAfterFork();
}
const gesher::ForkLockOps kElfForkOps = {&ElfForkTry, &ElfForkUnlock, &ElfForkChild};
int g_elf_fork_anchor = 0;
const gesher::ForkLockRegistration g_fork_elf_callbacks(gesher::kForkOrderLeaf, "ELF callback counts",
                                                        []() -> void* { return &g_elf_fork_anchor; },
                                                        &kElfForkOps);
}  // namespace
#endif
