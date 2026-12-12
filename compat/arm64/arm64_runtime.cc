// gesher: the loader-side front end to gesher_arm64.dll (arm64_runtime.h,
// docs/arm64.md, ADR 0047). Loads the translator DLL and forwards to its
// gesher_arm64_api; provides the host callbacks it needs (symbol lookup and
// address description) over the ELF loader.

#include <gesher/arm64_runtime.h>

#include <gesher/arm64_libc.h>
#include <gesher/arm64_translator.h>
#include <gesher/arm64_vdso.h>
#include <gesher/elf_loader.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// The auxiliary vector an arm64 guest sees (compat/posix/src/procfs.cc).
extern "C" void gesher_auxv_set_arm64_guest(uint64_t hwcap, uint64_t hwcap2, const void* vdso);
extern "C" void gesher_auxv_set_arm64_images(const void* phdr, uint64_t phnum, const void* libc,
                                             size_t libc_size, const char* libc_path);
extern "C" const char* gesher_auxv_execfn(void);

namespace gesher::arm64 {

bool InitDynarmicBridge(const gesher_arm64_host* host, const gesher_arm64_api** out_api,
                        void* (**out_bind)(void*));

namespace {

const gesher_arm64_api* g_api = nullptr;
void* (*g_bind)(void*) = nullptr;
std::once_flag g_once;
bool g_ok = false;
// The vDSO page (InstallVdso), which guest_libc.cc's getauxval(AT_SYSINFO_EHDR)
// asks for by the reserved name below.
std::atomic<const void*> g_vdso{nullptr};
// The libc.so image's thunk for each function (InstallLibc): written once
// before arm64 code runs, read without a lock after.
const std::unordered_map<std::string, void*>* g_libc_thunks = nullptr;
constexpr std::string_view kLibcThunkPrefix = "__gesher_arm64_libc:";
// The main program's headers (InstallLibc), which guest_libc.cc's
// getauxval(AT_PHDR) asks for by the reserved name below.
std::atomic<const void*> g_program_phdr{nullptr};

// Host callback: the host (bionic shim) definition of a libc symbol, which the
// translator wraps or calls (guest_libc.cc); else any loaded object's.
void* HostResolve(const char* name) {
  if (std::strcmp(name, "__gesher_arm64_vdso") == 0) {
    return const_cast<void*>(g_vdso.load(std::memory_order_acquire));
  }
  if (std::strcmp(name, "__gesher_arm64_phdr") == 0) {
    return const_cast<void*>(g_program_phdr.load(std::memory_order_acquire));
  }
  // The libc.so image's entry for a function (guest_libc.cc's dlsym).
  if (std::string_view(name).starts_with(kLibcThunkPrefix)) {
    if (g_libc_thunks == nullptr) return nullptr;
    auto it = g_libc_thunks->find(std::string(name).substr(kLibcThunkPrefix.size()));
    return it != g_libc_thunks->end() ? it->second : nullptr;
  }
  if (void* a = gesher::elf::ResolveBionic(name)) return a;
  return gesher::elf::LookupGlobal(name);
}

// Host callback: describe an address for a guest crash report.
int HostDescribe(const void* addr, const char** object, const void** object_base,
                 const char** symbol, const void** symbol_addr) {
  gesher::elf::AddressInfo info;
  if (!gesher::elf::FindAddress(addr, &info)) return 0;
  if (object) *object = info.soname;
  if (object_base) *object_base = info.base;
  if (symbol) *symbol = info.symbol;
  if (symbol_addr) *symbol_addr = info.symbol_addr;
  return 1;
}

// The vDSO arm64 Linux maps into every process (arm64_vdso.h): one page,
// read-only to the host and guest code to the translator, named in the
// auxiliary vector (AT_SYSINFO_EHDR) and in /proc/self/maps ([vdso]) together
// with the CPU the translator offers (compat/posix/src/procfs.cc).
void InstallVdso() {
  void* page = VirtualAlloc(nullptr, kVdsoImageSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  const void* vdso = nullptr;
  if (page != nullptr) {
    size_t text_offset = 0, text_size = 0;
    BuildVdsoImage(static_cast<uint8_t*>(page), &text_offset, &text_size);
    DWORD old_protect = 0;
    if (VirtualProtect(page, kVdsoImageSize, PAGE_READONLY, &old_protect)) {
      g_api->add_code(static_cast<uint8_t*>(page) + text_offset, text_size, "linux-vdso.so.1");
      vdso = page;
    } else {
      VirtualFree(page, 0, MEM_RELEASE);
    }
  }
  if (vdso == nullptr) std::fprintf(stderr, "gesher arm64: no memory for the vDSO\n");
  g_vdso.store(vdso, std::memory_order_release);
  gesher_auxv_set_arm64_guest(kGuestHwcap, 0, vdso);
}

bool HostExecutable(const void* address) {
  MEMORY_BASIC_INFORMATION info;
  if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info) || info.State != MEM_COMMIT) {
    return false;
  }
  return (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                          PAGE_EXECUTE_WRITECOPY)) != 0;
}

// Maps `size` bytes built by `build`, or nullptr: read-only to the host,
// which translates the code (as the loader maps arm64 code, LoadProt), or
// executable where the host runs arm64 code itself.
template <typename Build>
uint8_t* MapImage(size_t size, Build build) {
  auto* page = static_cast<uint8_t*>(
      VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  if (page == nullptr) return nullptr;
  build(page);
  DWORD old_protect = 0;
#if defined(__aarch64__)
  constexpr DWORD kProtect = PAGE_EXECUTE_READ;
#else
  constexpr DWORD kProtect = PAGE_READONLY;
#endif
  if (!VirtualProtect(page, size, kProtect, &old_protect)) {
    VirtualFree(page, 0, MEM_RELEASE);
    return nullptr;
  }
  return page;
}

// The arm64 libc.so (arm64_libc.h): an entry for each libc function, which
// arm64 objects' imports and dlsym give and which an inline hook can patch;
// and the main program's headers, whose DT_DEBUG leads to the debug map that
// lists libc and every arm64 object (gesher::elf::DebugMap). Their addresses
// go to /proc/self/auxv (AT_PHDR) and /proc/self/maps.
void InstallLibc() {
  std::vector<std::pair<std::string, void*>> symbols;
  gesher::elf::ForEachBionicSymbol(
      [&](const char* name, void* address) { symbols.emplace_back(name, address); });
  std::sort(symbols.begin(), symbols.end());
  std::vector<LibcFunction> functions;
  functions.reserve(symbols.size());
  // Names of one implementation (libc's aliases: lockf64 is lockf on LP64)
  // share one thunk, so their addresses compare equal as on a device.
  std::unordered_map<void*, int> first_by_target;
  for (const auto& [name, host] : symbols) {
    // Functions only: data (environ, __fe_dfl_env, ...) keeps its address,
    // as imports of it bind. Gesher's own entry points (__gesher_*) are not
    // libc's.
    if (host == nullptr || !HostExecutable(host) || name.rfind("__gesher_", 0) == 0) continue;
    // The translator's own definition where the host's does not fit arm64
    // (struct layouts, setjmp, syscall numbers), as an import would bind.
    void* target = g_api->guest_symbol(name.c_str());
    if (target == nullptr) target = g_bind(host);
    if (target == nullptr) continue;
    LibcFunction f;
    f.name = name;
    auto [first, added] = first_by_target.emplace(target, static_cast<int>(functions.size()));
    if (!added) {
      f.alias = first->second;
      functions.push_back(std::move(f));
      continue;
    }
    // A translator trampoline (`SVC #n; RET`, n > 0) is copied; anything
    // else (guest code, or a host function an arm64 host runs directly) is
    // branched to. A copy stays valid because the trampolines of these
    // functions are never unbound (only unresolved-import stubs are), so
    // their numbers are never reused.
    const auto* words = static_cast<const uint32_t*>(target);
    if (!HostExecutable(target) && (words[0] & 0xffe0001fu) == 0xd4000001u &&
        words[0] != 0xd4000001u && words[1] == 0xd65f03c0u) {
      f.svc = words[0];
    } else {
      f.target = reinterpret_cast<uint64_t>(target);
    }
    functions.push_back(std::move(f));
  }

  size_t text_offset = 0, text_size = 0;
  std::vector<size_t> entries;
  const size_t libc_size = LibcImageSize(functions);
  uint8_t* libc = MapImage(libc_size, [&](uint8_t* out) {
    BuildLibcImage(functions, out, &text_offset, &text_size, &entries);
  });
  if (libc == nullptr) {
    std::fprintf(stderr, "gesher arm64: no memory for the libc.so image\n");
    return;
  }
  g_api->add_code(libc + text_offset, text_size, kLibcSoname);
  if (!gesher::elf::AddPlatformImage(libc, libc_size, kLibcPath, true)) std::abort();
  auto* thunks = new std::unordered_map<std::string, void*>();
  thunks->reserve(functions.size());
  for (size_t i = 0; i < functions.size(); ++i) {
    (*thunks)[functions[i].name] = libc + entries[i];
  }
  g_libc_thunks = thunks;

  size_t phdr_offset = 0, ret_offset = 0;
  const auto r_debug = reinterpret_cast<uint64_t>(gesher::elf::DebugMap());
  uint8_t* program = MapImage(kProgramImageSize, [&](uint8_t* out) {
    BuildProgramImage(out, r_debug, &phdr_offset, &ret_offset);
  });
  const void* phdr = nullptr;
  if (program != nullptr) {
    g_api->add_code(program + ret_offset, 4, "program");
    if (!gesher::elf::AddPlatformImage(program, kProgramImageSize, gesher_auxv_execfn(), true)) {
      std::abort();
    }
    gesher::elf::SetDebugMapBreak(reinterpret_cast<uintptr_t>(program + ret_offset));
    phdr = program + phdr_offset;
    g_program_phdr.store(phdr, std::memory_order_release);
  } else {
    std::fprintf(stderr, "gesher arm64: no memory for the program headers\n");
  }
  gesher_auxv_set_arm64_images(phdr, phdr != nullptr ? kProgramPhnum : 0, libc, libc_size, kLibcPath);
}

void Load() {
  static gesher_arm64_host host = {GESHER_ARM64_API_VERSION, HostResolve, HostDescribe};
  if (InitDynarmicBridge(&host, &g_api, &g_bind)) {
    InstallVdso();
    InstallLibc();
    g_ok = true;
    return;
  }
  HMODULE dll = LoadLibraryA(GESHER_ARM64_DLL);
  if (dll == nullptr) {
    std::fprintf(stderr, "gesher arm64: %s not found; arm64 libraries cannot be loaded\n",
                 GESHER_ARM64_DLL);
    return;
  }
  auto init = reinterpret_cast<gesher_arm64_init_fn>(
      reinterpret_cast<void*>(GetProcAddress(dll, GESHER_ARM64_INIT_SYMBOL)));
  g_bind = reinterpret_cast<void* (*)(void*)>(
      reinterpret_cast<void*>(GetProcAddress(dll, "gesher_arm64_bind")));
  if (init == nullptr || g_bind == nullptr) {
    std::fprintf(stderr, "gesher arm64: %s lacks its entry points\n", GESHER_ARM64_DLL);
    return;
  }
  g_api = init(&host);
  if (g_api == nullptr || g_api->version != GESHER_ARM64_API_VERSION) {
    // The DLL also refuses an API version it does not implement; any other
    // refusal is reported by the DLL itself just before this.
    std::fprintf(stderr, "gesher arm64: %s failed to initialize or has a different API version\n",
                 GESHER_ARM64_DLL);
    g_api = nullptr;
    return;
  }
  InstallVdso();
  InstallLibc();
  g_ok = true;
}

}  // namespace

bool EnsureLoaded() {
  std::call_once(g_once, Load);
  return g_ok;
}

bool Available() { return g_ok; }

void AddCode(const void* start, size_t size, const char* name) {
  if (g_api) g_api->add_code(start, size, name);
}

void RemoveCode(const void* mapping_base, size_t mapping_size) {
  if (g_api) g_api->remove_code(mapping_base, mapping_size);
}

void* BindHostFunction(void* host_fn) { return g_bind ? g_bind(host_fn) : nullptr; }

void UnbindHostFunction(void* host_fn) {
  if (g_api) g_api->unbind_host_function(host_fn);
}

void* HostEntry(const void* fn) { return g_api ? g_api->host_entry(fn) : nullptr; }

uint64_t Call(const void* fn, const uint64_t* args, size_t nargs) {
  return g_api ? g_api->call(fn, args, nargs) : 0;
}

int64_t TlsRegister(size_t total_size, size_t align) {
  return g_api ? g_api->tls_register(total_size, align) : -1;
}

bool TlsPrepare(int64_t offset, const void* image, size_t image_size, size_t total_size) {
  return g_api && g_api->tls_prepare(offset, image, image_size, total_size) != 0;
}

void TlsPublish(int64_t offset, const void* image, size_t image_size, size_t total_size) {
  if (g_api) g_api->tls_publish(offset, image, image_size, total_size);
}

bool TlsRollback(int64_t offset, size_t total_size) {
  return g_api && g_api->tls_rollback(offset, total_size) != 0;
}

bool TlsRetire(int64_t offset, size_t total_size) {
  return g_api && g_api->tls_retire(offset, total_size) != 0;
}

void AddVaListFunction(const void* fn, int index) {
  if (g_api) g_api->add_va_list_function(fn, index);
}

bool IsGuestCode(const void* addr) { return g_api && g_api->is_guest_code(addr); }

uint64_t RunProgram(const void* entry, const uint64_t* block, size_t words) {
  return g_api ? g_api->run_program(entry, block, words) : 0;
}

void* GuestSymbol(const char* name) { return g_api ? g_api->guest_symbol(name) : nullptr; }

void* TlsDescStatic() { return g_api ? g_api->tlsdesc_static() : nullptr; }

uint64_t CallIfuncResolver(const void* resolver) {
  // bionic's arm64 IFUNC resolvers take (hwcap | _IFUNC_ARG_HWCAP, &arg), with
  // the capabilities the translator implements (getauxval's AT_HWCAP).
  struct IfuncArg {
    uint64_t size;
    uint64_t hwcap;
    uint64_t hwcap2;
  };
  static IfuncArg arg = {sizeof(IfuncArg), kGuestHwcap, 0};
  uint64_t args[2] = {kGuestHwcap | (1ull << 62), reinterpret_cast<uint64_t>(&arg)};
  return Call(resolver, args, 2);
}

}  // namespace gesher::arm64
