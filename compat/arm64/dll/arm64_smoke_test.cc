// gesher arm64 translator smoke test (Phase 7, step 1). Loads gesher_arm64.dll
// the way the real loader does (LoadLibrary + gesher_arm64_init) and runs
// hand-assembled AArch64 functions in writable, executable guest memory:
//  - host -> guest through call() and through a host_entry() System V stub;
//  - guest -> host through a bound trampoline (the guest calls a host function
//    that adds its two arguments), so the whole ABI round trip is exercised.
//
// Prints "arm64_smoke_test all passed" and exits 0 on success. No NDK or AOSP.

#include <gesher/arm64_translator.h>
#include "guest_counter.h"

#include <windows.h>

#include <boost/icl/interval_map.hpp>
#include <boost/icl/interval_set.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

int failures = 0;
void Check(const char* what, bool ok, const char* detail = "") {
  std::printf("%-52s %s%s%s\n", what, ok ? "ok" : "FAIL", *detail ? "  " : "", detail);
  if (!ok) ++failures;
}

// Resource failure or a stuck guest must fail the standalone smoke executable,
// including arm64.yml's direct invocation, rather than leave it waiting forever.
void RequireHarness(bool ok, const char* what) {
  if (ok) return;
  std::fprintf(stderr, "FAIL  arm64 smoke harness: %s\n", what);
  std::fflush(stderr);
  ExitProcess(1);
}

// A host function the guest calls: System V, two integer arguments.
extern "C" __attribute__((sysv_abi)) uint64_t host_add(uint64_t a, uint64_t b) { return a + b; }
// A host function with a double argument and double return.
extern "C" __attribute__((sysv_abi)) double host_scale(double x, uint64_t n) { return x * n; }

// A host function that calls back a callback (System V), like qsort's
// comparator: when the callback is guest code, the call faults (DEP) and the
// translator redirects it into the guest.
using Callback = uint64_t(__attribute__((sysv_abi))*)(uint64_t);
extern "C" __attribute__((sysv_abi)) uint64_t host_apply(Callback cb, uint64_t x) {
  return cb(x);
}
extern "C" __attribute__((sysv_abi)) uint64_t host_write_stack(uint64_t* p) {
  MEMORY_BASIC_INFORMATION mbi = {};
  if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
    return 0;  // CallHost failed to pre-commit the guest stack down to SP
  }
  *p = 0x5A5A1234ULL;
  return *p;
}

// Host functions (System V) whose arguments and results use what the calling
// conventions share beyond scalars in the low half of a register: 128-bit
// SSE values (bionic's binary128 long double, a vector), a pair of doubles
// returned in two registers, a pair of integers, and stack arguments.
typedef uint64_t Vector128 __attribute__((vector_size(16)));
struct DoublePair { double first, second; };
struct IntegerPair { uint64_t first, second; };
extern "C" __attribute__((sysv_abi)) Vector128 host_vector_mix(Vector128 a, Vector128 b, double c,
                                                               Vector128 d) {
  Vector128 r = a ^ b;
  r[0] += static_cast<uint64_t>(c);
  r[1] ^= d[0] + d[1];
  return r;
}
extern "C" __attribute__((sysv_abi)) DoublePair host_double_pair(double x, double y) {
  return {x + 1.5, y * 2};
}
extern "C" __attribute__((sysv_abi)) IntegerPair host_integer_pair(uint64_t x, uint64_t y) {
  return {x + 3, y ^ 0xFFFF};
}
extern "C" __attribute__((sysv_abi)) uint64_t host_twelve(uint64_t a, uint64_t b, uint64_t c,
                                                          uint64_t d, uint64_t e, uint64_t f,
                                                          uint64_t g, uint64_t h, uint64_t i,
                                                          uint64_t j, uint64_t k, uint64_t l) {
  return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h + 9 * i + 10 * j + 11 * k +
         12 * l;
}

// AArch64 instruction encodings (little-endian 32-bit words).
constexpr uint32_t kRet = 0xD65F03C0;         // ret
uint32_t MovzX(int rd, uint16_t imm) {         // movz xRd, #imm
  return 0xD2800000u | (uint32_t(imm) << 5) | (rd & 31);
}
uint32_t AddX(int rd, int rn, int rm) {        // add xRd, xRn, xRm
  return 0x8B000000u | ((rm & 31) << 16) | ((rn & 31) << 5) | (rd & 31);
}
constexpr uint32_t kBlrX16 = 0xD63F0200;      // blr x16

void* GuestPage(const uint32_t* code, size_t n) {
  void* p = VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
  std::memcpy(p, code, n * 4);
  FlushInstructionCache(GetCurrentProcess(), p, n * 4);
  return p;
}

// Like GuestPage but readable and NOT executable, as the real ELF loader maps a
// guest object's code: a host call to it faults (DEP) and the translator's
// vectored handler redirects it into the guest.
void* GuestPageNX(const uint32_t* code, size_t n) {
  void* p = VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  std::memcpy(p, code, n * 4);
  return p;
}

int g_test_errno = 0;
extern "C" __attribute__((sysv_abi)) int* test_errno() { return &g_test_errno; }

// Write faults at addresses in [g_watch_start, g_watch_end), seen by a
// vectored handler placed ahead of the translator's (it only counts).
std::atomic<uintptr_t> g_watch_start{0}, g_watch_end{0};
std::atomic<unsigned> g_watched_write_faults{0};
LONG CALLBACK CountWatchedWriteFaults(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD* r = info->ExceptionRecord;
  if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 &&
      r->ExceptionInformation[0] == 1 && r->ExceptionInformation[1] >= g_watch_start.load() &&
      r->ExceptionInformation[1] < g_watch_end.load()) {
    g_watched_write_faults.fetch_add(1);
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

// The host side of the guest's mapping calls, which the translator wraps
// (guest_libc.cc: GuestMmap, GuestMunmap, GuestMprotect, GuestMremap) to keep
// its record of guest code current. In Gesher these are the bionic shim's;
// this standalone test has no shim, so whole Windows allocations stand in for
// them: every mapping below is one 64 KiB allocation, mapped, moved and
// unmapped as a unit. The translator never asks for an executable host page.
constexpr int kProtWrite = 2, kProtExec = 4;
constexpr int kMapPrivate = 2, kMapFixed = 0x10, kMapAnonymous = 0x20;
constexpr int kMremapMayMove = 1, kMremapFixed = 2;
constexpr size_t kMapSize = 0x10000;
DWORD HostProtection(int prot) {
  return prot == 0 ? PAGE_NOACCESS : (prot & kProtWrite) != 0 ? PAGE_READWRITE : PAGE_READONLY;
}
extern "C" __attribute__((sysv_abi)) void* test_mmap(void* addr, size_t len, int prot, int flags,
                                                     int, int64_t) {
  if ((flags & kMapFixed) != 0) VirtualFree(addr, 0, MEM_RELEASE);
  // The whole allocation is reserved, `len` of it committed: mremap can grow
  // a shorter mapping in place.
  void* p = VirtualAlloc(addr, kMapSize, MEM_RESERVE, PAGE_NOACCESS);
  if (p == nullptr && addr != nullptr && (flags & kMapFixed) == 0) {
    p = VirtualAlloc(nullptr, kMapSize, MEM_RESERVE, PAGE_NOACCESS);
  }
  if (p != nullptr && VirtualAlloc(p, len, MEM_COMMIT, HostProtection(prot)) == nullptr) {
    VirtualFree(p, 0, MEM_RELEASE);
    p = nullptr;
  }
  if (p == nullptr) {
    g_test_errno = 12;  // ENOMEM
    return reinterpret_cast<void*>(-1);
  }
  return p;
}
extern "C" __attribute__((sysv_abi)) int test_munmap(void* addr, size_t) {
  if (VirtualFree(addr, 0, MEM_RELEASE)) return 0;
  g_test_errno = 22;  // EINVAL
  return -1;
}
extern "C" __attribute__((sysv_abi)) int test_mprotect(void* addr, size_t len, int prot) {
  DWORD old;
  if (VirtualProtect(addr, len, HostProtection(prot), &old)) return 0;
  g_test_errno = 12;
  return -1;
}
extern "C" __attribute__((sysv_abi)) void* test_mremap(void* addr, size_t old_size, size_t new_size,
                                                       int flags, void* target) {
  MEMORY_BASIC_INFORMATION info;
  if (VirtualQuery(addr, &info, sizeof(info)) == 0) {
    g_test_errno = 22;
    return reinterpret_cast<void*>(-1);
  }
  if ((flags & kMremapMayMove) == 0) {  // in place, within the allocation
    if (new_size > kMapSize || new_size < old_size ||
        VirtualAlloc(static_cast<uint8_t*>(addr) + old_size, new_size - old_size, MEM_COMMIT,
                     info.Protect) == nullptr) {
      g_test_errno = 12;
      return reinterpret_cast<void*>(-1);
    }
    return addr;
  }
  if ((flags & kMremapFixed) != 0) VirtualFree(target, 0, MEM_RELEASE);
  void* p = VirtualAlloc((flags & kMremapFixed) != 0 ? target : nullptr, kMapSize, MEM_RESERVE,
                         PAGE_NOACCESS);
  if (p != nullptr) p = VirtualAlloc(p, new_size, MEM_COMMIT, PAGE_READWRITE);
  if (p == nullptr) {
    g_test_errno = 12;
    return reinterpret_cast<void*>(-1);
  }
  std::memcpy(p, addr, old_size < new_size ? old_size : new_size);
  DWORD old;
  VirtualProtect(p, new_size, info.Protect, &old);
  VirtualFree(addr, 0, MEM_RELEASE);
  return p;
}

void* g_resolve(const char* name) {
  if (std::strcmp(name, "__errno") == 0) return reinterpret_cast<void*>(&test_errno);
  if (std::strcmp(name, "mmap") == 0) return reinterpret_cast<void*>(&test_mmap);
  if (std::strcmp(name, "munmap") == 0) return reinterpret_cast<void*>(&test_munmap);
  if (std::strcmp(name, "mprotect") == 0) return reinterpret_cast<void*>(&test_mprotect);
  if (std::strcmp(name, "mremap") == 0) return reinterpret_cast<void*>(&test_mremap);
  return nullptr;
}
int g_describe(const void*, const char**, const void**, const char**, const void**) { return 0; }

// The interval containers dynarmic keeps its translated blocks and pending
// invalidations in, used the way it uses them (block_range_information.cpp,
// a64_interface.cpp) and compared with a model that has no tree: for each
// address the set of blocks that cover it, for a range the blocks that
// overlap it. This file is compiled with the DLL's own flags
// (CMakeLists.txt), so a standard library whose map bounds do not suit
// these containers fails here, not as guest code that outlives a rewrite.
struct IntervalChecks {
  unsigned coverage = 0, queries = 0, sets = 0, maps = 0;
};
IntervalChecks CheckIntervalContainers() {
  using Interval = boost::icl::discrete_interval<uint64_t>;
  constexpr uint64_t kSpan = 96;
  IntervalChecks wrong;
  uint64_t seed = 0x9E3779B97F4A7C15ull;
  auto next = [&seed](uint64_t bound) {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed % bound;
  };
  for (unsigned round = 0; round < 300; ++round) {
    boost::icl::interval_map<uint64_t, std::set<unsigned>> map;
    boost::icl::interval_set<uint64_t> set;
    std::set<unsigned> covering[kSpan];
    bool in_set[kSpan] = {};
    uint64_t first[24], last[24];
    // Round 0: a function body, a loop head inside it that runs past its
    // end, and a block entered between the two (it overlaps both segments).
    const unsigned blocks = round == 0 ? 3 : 2 + static_cast<unsigned>(next(22));
    for (unsigned block = 0; block < blocks; ++block) {
      if (round == 0) {
        const uint64_t fixed[3][2] = {{0, 63}, {32, 95}, {16, 79}};
        first[block] = fixed[block][0];
        last[block] = fixed[block][1];
      } else {
        first[block] = next(kSpan);
        last[block] = first[block] + next(kSpan - first[block]);
      }
      map.add(std::make_pair(Interval::closed(first[block], last[block]), std::set<unsigned>{block}));
      set.add(Interval::closed(first[block], last[block]));
      for (uint64_t at = first[block]; at <= last[block]; ++at) {
        covering[at].insert(block);
        in_set[at] = true;
      }
    }
    bool map_wrong = false;
    for (uint64_t at = 0; at < kSpan; ++at) {
      const auto found = map.find(at);
      const std::set<unsigned> recorded = found == map.end() ? std::set<unsigned>{} : found->second;
      if (recorded != covering[at]) {
        ++wrong.coverage;
        map_wrong = true;
      }
      if (boost::icl::contains(set, at) != in_set[at]) ++wrong.sets;
    }
    if (map_wrong) ++wrong.maps;
    for (unsigned query = 0; query < 50; ++query) {
      const uint64_t from = next(kSpan), to = from + next(kSpan - from);
      std::set<unsigned> want, got;
      for (unsigned block = 0; block < blocks; ++block) {
        if (first[block] <= to && from <= last[block]) want.insert(block);
      }
      const auto range = map.equal_range(Interval::closed(from, to));
      for (auto it = range.first; it != range.second; ++it) got.insert(it->second.begin(), it->second.end());
      if (got != want) ++wrong.queries;
    }
  }
  return wrong;
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  HMODULE dll = LoadLibraryA(GESHER_ARM64_DLL);
  Check("gesher_arm64.dll loaded", dll != nullptr);
  if (!dll) {
    std::printf("\n%d check(s) failed\n", failures);
    return 1;
  }
  auto init = reinterpret_cast<gesher_arm64_init_fn>(
      reinterpret_cast<void*>(GetProcAddress(dll, GESHER_ARM64_INIT_SYMBOL)));
  Check("gesher_arm64_init found", init != nullptr);
  auto bind = reinterpret_cast<void* (*)(void*)>(
      reinterpret_cast<void*>(GetProcAddress(dll, "gesher_arm64_bind")));
  Check("gesher_arm64_bind found", bind != nullptr);
  if (!init || !bind) {
    std::printf("\n%d check(s) failed\n", failures);
    return 1;
  }

  {
    const IntervalChecks wrong = CheckIntervalContainers();
    char detail[160];
    std::snprintf(detail, sizeof(detail),
                  "%u address(es) in %u map(s), %u range queries and %u set members differ from "
                  "the model", wrong.coverage, wrong.maps, wrong.queries, wrong.sets);
    const bool ok = wrong.coverage == 0 && wrong.queries == 0 && wrong.sets == 0;
    Check("interval containers record and find every overlapping block", ok, ok ? "" : detail);
  }

  gesher_arm64_host host = {GESHER_ARM64_API_VERSION, g_resolve, g_describe};
  Check("null host rejected before initialization", init(nullptr) == nullptr);
  for (uint32_t version : {0u, 1u, 2u, 3u, 4u, GESHER_ARM64_API_VERSION + 1u}) {
    gesher_arm64_host incompatible = {version, g_resolve, g_describe};
    Check("incompatible host va_list ABI rejected", init(&incompatible) == nullptr);
  }
  const gesher_arm64_api* api = init(&host);
  Check("translator initialised", api != nullptr && api->version == GESHER_ARM64_API_VERSION);
  if (!api) {
    std::printf("\n%d check(s) failed\n", failures);
    return 1;
  }

  // No private DNS bridges are supplied by this host. Exercise the actual
  // guest bindings and ensure they fail before touching caller-owned memory.
  for (const char* name : {"ns_name_ntop", "ns_name_uncompress", "dn_expand"}) {
    void* fn = api->guest_symbol(name);
    unsigned char guard[16];
    std::memset(guard, 0xa5, sizeof(guard));
    uint64_t args[] = {reinterpret_cast<uint64_t>(guard),
                       reinterpret_cast<uint64_t>(guard),
                       reinterpret_cast<uint64_t>(guard),
                       reinterpret_cast<uint64_t>(guard), sizeof(guard), 0};
    g_test_errno = 0;
    uint64_t result = fn ? api->call(fn, args, 6) : 0;
    bool intact = true;
    for (unsigned char byte : guard) intact &= byte == 0xa5;
    Check(name, fn && result == UINT64_MAX && g_test_errno == 38 && intact,
          "missing ARM64 DNS bridge must fail with ENOSYS");
  }

  // Guest fork clones the process through the bionic shim's __gesher_fork
  // (ADR 0092; tests/native/arm64_fork_exec.c runs real children). This host
  // has no shim: the actual guest bindings must return pid_t(-1) with ENOSYS
  // and leave the caller running, never fabricate a child.
  for (const char* name : {"fork", "vfork", "_Fork"}) {
    void* fn = api->guest_symbol(name);
    g_test_errno = 0;
    uint64_t result = fn ? api->call(fn, nullptr, 0) : 0;
    Check(name, fn && static_cast<int32_t>(result) == -1 && g_test_errno == 38,
          "guest fork without the shim's clone must fail with ENOSYS");
  }

  // `arm64_smoke_test crash-segv|crash-ill|crash-jump`: a faulting guest, which
  // must end the process with an Android-style "Fatal signal" report rather
  // than hang (tracks/47-arm64.ps1 runs these with a timeout).
  if (argc > 1) {
    std::string mode = argv[1];
    uint32_t segv[] = {MovzX(1, 0), 0xF9400020u /* ldr x0, [x1] */, kRet};
    uint32_t ill[] = {0x00000000u /* udf #0 */, kRet};
    uint32_t jump[] = {MovzX(16, 0x40), kBlrX16, kRet};
    const uint32_t* code = mode == "crash-segv" ? segv : mode == "crash-ill" ? ill : jump;
    size_t n = mode == "crash-segv" ? 3 : mode == "crash-ill" ? 2 : 3;
    void* fn = GuestPage(code, n);
    api->add_code(fn, n * 4, "crash");
    api->call(fn, nullptr, 0);
    std::printf("the faulting guest returned (it should not have)\n");
    return 3;
  }

  // Exercise the same arithmetic used by the DLL at the 32-bit frequency
  // boundary and with products that overflow 64 bits, even on a low-rate host.
  using gesher_arm64::GuestCounterFrequency;
  using gesher_arm64::GuestCounterValue;
  Check("ordinary QPC frequency and ticks remain direct",
        GuestCounterFrequency(10000000) == 10000000 &&
        GuestCounterValue(UINT64_MAX, 10000000) == UINT64_MAX);
  Check("largest representable QPC frequency remains direct",
        GuestCounterFrequency(0xffffffffULL) == 0xffffffffu &&
        GuestCounterValue(UINT64_MAX, 0xffffffffULL) == UINT64_MAX);
  Check("wide QPC frequency has a representable 1 GHz rate",
        GuestCounterFrequency(0x100000000ULL) == 1000000000u);
  Check("wide QPC conversion floors fractions consistently",
        GuestCounterValue(0xffffffffULL, 0x100000000ULL) == 999999999ULL &&
        GuestCounterValue(0x100000000ULL, 0x100000000ULL) == 1000000000ULL &&
        GuestCounterValue(0x100000001ULL, 0x100000000ULL) == 1000000000ULL);
  Check("wide QPC multiplication does not overflow",
        GuestCounterValue(UINT64_MAX, 0x100000000ULL) == 4294967295999999999ULL);
  Check("full-width QPC numerator and denominator stay exact",
        GuestCounterValue(UINT64_MAX, UINT64_MAX) == 1000000000ULL &&
        GuestCounterValue(UINT64_MAX - 1, UINT64_MAX) == 999999999ULL);
  Check("wide QPC zero and integral seconds are exact",
        GuestCounterValue(0, 5000000000ULL) == 0 &&
        GuestCounterValue(15000000000ULL, 5000000000ULL) == 3000000000ULL);
  {
    uint32_t frequency_code[] = {0xD53BE000u, kRet};  // mrs x0, cntfrq_el0
    uint32_t counter_code[] = {0xD53BE020u, kRet};    // mrs x0, cntpct_el0
    void* frequency_fn = GuestPage(frequency_code, 2);
    void* counter_fn = GuestPage(counter_code, 2);
    api->add_code(frequency_fn, sizeof(frequency_code), "counter_frequency");
    api->add_code(counter_fn, sizeof(counter_code), "counter_value");
    LARGE_INTEGER frequency, before, after;
    RequireHarness(QueryPerformanceFrequency(&frequency) != 0, "read QPC frequency");
    const uint64_t host_frequency = static_cast<uint64_t>(frequency.QuadPart);
    Check("CNTFRQ advertises the guest counter's actual rate",
          api->call(frequency_fn, nullptr, 0) == GuestCounterFrequency(host_frequency));
    RequireHarness(QueryPerformanceCounter(&before) != 0, "read QPC lower bound");
    uint64_t counter = api->call(counter_fn, nullptr, 0);
    RequireHarness(QueryPerformanceCounter(&after) != 0, "read QPC upper bound");
    Check("CNTPCT is within the sampled advertised-clock bounds",
          counter >= GuestCounterValue(static_cast<uint64_t>(before.QuadPart), host_frequency) &&
          counter <= GuestCounterValue(static_cast<uint64_t>(after.QuadPart), host_frequency));
    // CNTVCT_EL0, the count Linux user space reads (SQLCipher), is the same clock.
    uint32_t virtual_code[] = {0xD53BE040u, kRet};    // mrs x0, cntvct_el0
    void* virtual_fn = GuestPage(virtual_code, 2);
    api->add_code(virtual_fn, sizeof(virtual_code), "counter_virtual");
    RequireHarness(QueryPerformanceCounter(&before) != 0, "read QPC lower bound");
    const uint64_t virtual_counter = api->call(virtual_fn, nullptr, 0);
    RequireHarness(QueryPerformanceCounter(&after) != 0, "read QPC upper bound");
    Check("CNTVCT reads the same clock within the sampled bounds",
          virtual_counter >= GuestCounterValue(static_cast<uint64_t>(before.QuadPart), host_frequency) &&
          virtual_counter <= GuestCounterValue(static_cast<uint64_t>(after.QuadPart), host_frequency));
  }

  // 1. host -> guest: a guest function returning 42.
  {
    uint32_t code[] = {MovzX(0, 42), kRet};
    void* fn = GuestPage(code, 2);
    api->add_code(fn, sizeof(code), "ret42");
    uint64_t r = api->call(fn, nullptr, 0);
    Check("guest returns a constant (movz x0,#42; ret)", r == 42,
          r == 42 ? "" : "wrong result");
  }

  // 2. host -> guest with arguments: add x0, x0, x1.
  {
    uint32_t code[] = {AddX(0, 0, 1), kRet};
    void* fn = GuestPage(code, 2);
    api->add_code(fn, sizeof(code), "add");
    uint64_t args[2] = {40, 2};
    uint64_t r = api->call(fn, args, 2);
    Check("guest adds two arguments (add x0,x0,x1; ret)", r == 42);
  }

  // 3. host -> guest through a host_entry System V stub, called as a function.
  {
    uint32_t code[] = {AddX(0, 0, 1), kRet};
    void* fn = GuestPage(code, 2);
    api->add_code(fn, sizeof(code), "add_entry");
    auto stub = reinterpret_cast<uint64_t(__attribute__((sysv_abi))*)(uint64_t, uint64_t)>(
        api->host_entry(fn));
    Check("host_entry returns a stub", stub != nullptr);
    uint64_t r = stub ? stub(100, 23) : 0;
    Check("host_entry stub enters the guest (100+23)", r == 123);
  }

  // 4. guest -> host: the guest calls host_add through a bound trampoline.
  //    x16 = trampoline address (passed in x2); blr x16 with x0,x1 set.
  {
    void* tramp = bind(reinterpret_cast<void*>(&host_add));
    Check("import bound to a guest trampoline", tramp != nullptr);
    // guest: save x30, call the trampoline in x2, restore x30, return:
    //   sub sp,sp,#16; str x30,[sp]; mov x16,x2; blr x16; ldr x30,[sp];
    //   add sp,sp,#16; ret
    uint32_t code[] = {0xD10043FFu, 0xF90003FEu, 0xAA0203F0u, kBlrX16,
                       0xF94003FEu, 0x910043FFu, kRet};
    void* fn = GuestPage(code, 7);
    api->add_code(fn, sizeof(code), "call_host");
    uint64_t args[3] = {30, 12, reinterpret_cast<uint64_t>(tramp)};
    uint64_t r = api->call(fn, args, 3);
    Check("guest calls a host function through a trampoline (30+12)", r == 42);
  }

  // 5. Host -> guest callback via the DEP-fault redirect: a host function calls
  //    a guest callback pointer directly (as qsort calls its comparator). The
  //    guest's pages are non-executable, so the call faults and the translator
  //    enters the guest. The guest callback here doubles its argument.
  {
    uint32_t code[] = {0xD37FF800u /* lsl x0, x0, #1 */, kRet};
    void* cb = GuestPageNX(code, 2);
    api->add_code(cb, sizeof(code), "double_cb");
    uint64_t r = host_apply(reinterpret_cast<Callback>(cb), 21);
    Check("host->guest callback through the DEP-fault redirect (21*2)", r == 42);
  }

  // 5a. Linux arm64 EL0 CPU feature ID register emulation (MRS S3_0_C0_C*_*).
  {
    // mrs x0, id_aa64pfr1_el1; add x0, x0, #7; ret
    uint32_t pfr1_code[] = {0xD5380420u, 0x91001C00u, kRet};
    void* pfr1_fn = GuestPage(pfr1_code, 3);
    api->add_code(pfr1_fn, sizeof(pfr1_code), "mrs_pfr1");
    uint64_t r1 = api->call(pfr1_fn, nullptr, 0);
    Check("MRS ID_AA64PFR1_EL1 returns 0 and continues at PC+4", r1 == 7);

    // mrs x0, id_aa64isar0_el1; ret
    uint32_t isar0_code[] = {0xD5380600u, kRet};
    void* isar0_fn = GuestPage(isar0_code, 2);
    api->add_code(isar0_fn, sizeof(isar0_code), "mrs_isar0");
    uint64_t r2 = api->call(isar0_fn, nullptr, 0);
    Check("MRS ID_AA64ISAR0_EL1 matches advertised AT_HWCAP", r2 == 0x0000000000011120ULL);

    // Linux's user view of each emulated register (cpufeature.c): hidden
    // fields at their safe values, visible ones as AT_HWCAP describes them.
    struct { uint32_t mrs; uint64_t value; const char* what; } ids[] = {
        {0xD5380000u, 0, "MRS MIDR_EL1 names no implementer"},
        {0xD53800A0u, 0x80000000ull, "MRS MPIDR_EL1 is the kernel's safe value"},
        {0xD53800C0u, 0, "MRS REVIDR_EL1 is 0"},
        {0xD5380200u, 0, "MRS ID_ISAR0_EL1 (AArch32, CRm 2) is 0"},
        {0xD5380400u, 0x11, "MRS ID_AA64PFR0_EL1: EL0/EL1 AArch64, FP, AdvSIMD"},
        {0xD5380500u, 0x6, "MRS ID_AA64DFR0_EL1: DebugVer safe value"},
        {0xD5380620u, 0, "MRS ID_AA64ISAR1_EL1: nothing beyond the hwcaps"},
        {0xD5380700u, 0xff000000ull, "MRS ID_AA64MMFR0_EL1: TGran4/TGran64 safe values"},
    };
    for (const auto& id : ids) {
      uint32_t code[] = {id.mrs, kRet};
      void* fn = GuestPage(code, 2);
      api->add_code(fn, sizeof(code), "mrs_id");
      Check(id.what, api->call(fn, nullptr, 0) == id.value);
    }

    // mov x0, #99; mrs xzr, id_aa64pfr0_el1; ret
    uint32_t xzr_code[] = {0xD2800C60u, 0xD538041Fu, kRet};
    void* xzr_fn = GuestPage(xzr_code, 3);
    api->add_code(xzr_fn, sizeof(xzr_code), "mrs_xzr");
    uint64_t r3 = api->call(xzr_fn, nullptr, 0);
    Check("MRS XZR discards result and continues at PC+4", r3 == 99);
  }

  // 5b. Arguments and results beyond 64-bit scalars, both ways at once
  //     (roadmap N12). The host calls a guest function through its host_entry
  //     stub (System V -> AAPCS64); the guest function does nothing but
  //     tail-call a bound host function (AAPCS64 -> System V), which computes
  //     the result; it comes back through both conversions. What one
  //     conversion drops, the other cannot restore.
  {
    // guest: ldr x16, <the address below>; br x16; .quad trampoline
    auto forward_to = [&](void* host_fn) {
      const uint64_t trampoline = reinterpret_cast<uint64_t>(bind(host_fn));
      RequireHarness(trampoline != 0, "bind a host function for the guest forwarder");
      uint32_t code[] = {0x58000050u, 0xD61F0200u, static_cast<uint32_t>(trampoline),
                         static_cast<uint32_t>(trampoline >> 32)};
      void* fn = GuestPageNX(code, 4);
      api->add_code(fn, sizeof(code), "forwarder");
      void* stub = api->host_entry(fn);
      RequireHarness(stub != nullptr, "host_entry of the guest forwarder");
      return stub;
    };
    {
      auto through_guest = reinterpret_cast<Vector128(__attribute__((sysv_abi))*)(
          Vector128, Vector128, double, Vector128)>(
          forward_to(reinterpret_cast<void*>(&host_vector_mix)));
      const Vector128 a = {0x0123456789ABCDEFull, 0xFEDCBA9876543210ull};
      const Vector128 b = {0x1111111111111111ull, 0x8000000000000001ull};
      const Vector128 d = {0x00000000000000F0ull, 0x4000400000000000ull};  // high: 2.5L's
      const Vector128 want = host_vector_mix(a, b, 7.0, d);
      const Vector128 got = through_guest(a, b, 7.0, d);
      Check("128-bit arguments keep their high halves both ways",
            got[0] == want[0] && got[1] == want[1],
            got[1] == want[1] ? "" : got[0] == want[0] ? "the high 64 bits were lost" : "wrong");
    }
    {
      auto through_guest = reinterpret_cast<DoublePair(__attribute__((sysv_abi))*)(double, double)>(
          forward_to(reinterpret_cast<void*>(&host_double_pair)));
      const DoublePair got = through_guest(1.0, 21.0);
      Check("two doubles are returned in two registers both ways",
            got.first == 2.5 && got.second == 42.0,
            got.second == 42.0 ? "" : "the second result register was lost");
    }
    {
      auto through_guest =
          reinterpret_cast<IntegerPair(__attribute__((sysv_abi))*)(uint64_t, uint64_t)>(
              forward_to(reinterpret_cast<void*>(&host_integer_pair)));
      const IntegerPair got = through_guest(39, 0xF0F0);
      Check("two integers are returned in two registers both ways",
            got.first == 42 && got.second == 0x0F0F);
    }
    {
      auto through_guest = reinterpret_cast<uint64_t(__attribute__((sysv_abi))*)(
          uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
          uint64_t, uint64_t, uint64_t)>(forward_to(reinterpret_cast<void*>(&host_twelve)));
      Check("twelve integer arguments: six registers, X6/X7 and the stack, both ways",
            through_guest(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12) ==
                host_twelve(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12));
    }
  }

  // 6. Performance: a CPU-bound guest loop (sum of 0..n-1) timed against the
  //    same loop compiled natively, to record the translation overhead
  //    (docs/arm64.md). Reported as INFO; not a pass/fail gate.
  {
    // guest: x0 = n; sum 0..n-1 in a tight loop; returns the sum.
    //   mov x1,#0; mov x2,#0; L: cmp x2,x0; b.ge E; add x1,x1,x2;
    //   add x2,x2,#1; b L; E: mov x0,x1; ret
    uint32_t code[] = {0xD2800001u, 0xD2800002u, 0xEB00005Fu, 0x5400008Au,
                       0x8B020021u, 0x91000442u, 0x17FFFFFCu, 0xAA0103E0u, kRet};
    void* fn = GuestPage(code, 9);
    api->add_code(fn, sizeof(code), "sumloop");
    const uint64_t n = 200000000ull;
    uint64_t args[1] = {n};
    auto t0 = std::chrono::steady_clock::now();
    uint64_t g = api->call(fn, args, 1);
    auto t1 = std::chrono::steady_clock::now();
    // The same loop natively, kept in registers like the guest's (the empty
    // asm stops the compiler from folding it into a closed form; a volatile
    // accumulator would add a store per iteration and flatter the guest).
    uint64_t h = 0;
    for (uint64_t i = 0; i < n; ++i) {
      h += i;
      asm volatile("" : "+r"(h) : "r"(i));
    }
    auto t2 = std::chrono::steady_clock::now();
    double gms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double hms = std::chrono::duration<double, std::milli>(t2 - t1).count();
    Check("CPU-bound guest loop matches native result", g == h);
    std::printf("INFO  arm64 perf: %llu-iteration loop: guest %.1f ms, native %.1f ms, "
                "overhead x%.1f\n",
                static_cast<unsigned long long>(n), gms, hms, hms > 0 ? gms / hms : 0.0);
  }

  // 7. Atomics: an LL/SC increment loop (ldaxr/stlxr, what outline atomics
  //    and std::atomic compile to without LSE) on four threads at once. The
  //    store-exclusive goes through the global monitor and a host CAS.
  {
    //   L: ldaxr w2,[x0]; add w2,w2,#1; stlxr w3,w2,[x0]; cbnz w3,L;
    //      subs x1,x1,#1; b.ne L; ret
    uint32_t code[] = {0x885FFC02u, 0x11000442u, 0x8803FC02u, 0x35FFFFA3u,
                       0xF1000421u, 0x54FFFF61u, kRet};
    void* fn = GuestPage(code, 7);
    api->add_code(fn, sizeof(code), "atomic_inc");
    static uint32_t counter = 0;
    static void* s_fn = fn;
    static const gesher_arm64_api* s_api = api;
    auto worker = [](void*) -> DWORD {
      uint64_t args[2] = {reinterpret_cast<uint64_t>(&counter), 100000};
      s_api->call(s_fn, args, 2);
      return 0;
    };
    HANDLE th[4];
    for (HANDLE& h : th) {
      h = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
      RequireHarness(h != nullptr, "create LL/SC worker");
    }
    RequireHarness(WaitForMultipleObjects(4, th, TRUE, 60000) == WAIT_OBJECT_0,
                   "LL/SC workers completed within 60 seconds");
    for (HANDLE h : th) CloseHandle(h);
    Check("4 threads x 100000 guest LL/SC increments == 400000", counter == 400000);

    // 8. More guest threads than the monitor once had processor ids for (64):
    //    each thread's Jit must still have its own reservation and saved LDXR
    //    value. Two threads sharing an id overwrote each other's, and a
    //    store-exclusive then succeeded with the other thread's stale value:
    //    increments were lost.
    static uint32_t many = 0;
    static uint32_t warmup = 0;
    static std::atomic<int> ready{0};
    static HANDLE start = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    RequireHarness(start != nullptr, "create simultaneous LL/SC start event");
    auto many_worker = [](void*) -> DWORD {
      uint64_t warm[2] = {reinterpret_cast<uint64_t>(&warmup), 1};
      s_api->call(s_fn, warm, 2);  // this thread's Jit exists: all start together
      ready.fetch_add(1);
      RequireHarness(WaitForSingleObject(start, 120000) == WAIT_OBJECT_0,
                     "simultaneous LL/SC start was signalled within 120 seconds");
      uint64_t args[2] = {reinterpret_cast<uint64_t>(&many), 1000};
      s_api->call(s_fn, args, 2);
      return 0;
    };
    constexpr int kMany = 128;
    HANDLE mth[kMany];
    for (HANDLE& h : mth) {
      h = CreateThread(nullptr, 0, many_worker, nullptr, 0, nullptr);
      RequireHarness(h != nullptr, "create one of 128 LL/SC workers");
    }
    const ULONGLONG ready_deadline = GetTickCount64() + 120000;
    while (ready.load() < kMany) {
      RequireHarness(GetTickCount64() < ready_deadline, "128 LL/SC workers became ready within 120 seconds");
      Sleep(1);
    }
    RequireHarness(SetEvent(start) != 0, "release simultaneous LL/SC workers");
    for (int i = 0; i < kMany; i += MAXIMUM_WAIT_OBJECTS) {
      int n = kMany - i < MAXIMUM_WAIT_OBJECTS ? kMany - i : MAXIMUM_WAIT_OBJECTS;
      RequireHarness(WaitForMultipleObjects(n, mth + i, TRUE, 120000) == WAIT_OBJECT_0,
                     "128 LL/SC workers completed within their join deadline");
    }
    for (HANDLE h : mth) CloseHandle(h);
    CloseHandle(start);
    std::printf("INFO  %d threads x 1000 LL/SC increments: %u\n", kMany, many);
    Check("128 threads x 1000 guest LL/SC increments == 128000", many == kMany * 1000);
  }

  // 9. A WFE spin-wait (LDAXR; CBNZ; WFE; B) ends when another thread stores
  //    to the word with a plain store (no event: WFE's bounded wait), and
  //    sleeps rather than spins meanwhile.
  //   L: ldaxr w1,[x0]; cbnz w1,done; wfe; b L; done: mov w0,w1; ret
  {
    uint32_t code[] = {0x885FFC01u, 0x35000061u, 0xD503205Fu, 0x17FFFFFDu, 0x2A0103E0u, kRet};
    void* fn = GuestPage(code, 6);
    api->add_code(fn, sizeof(code), "wfe_wait");
    static volatile uint32_t flag = 0;
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    RequireHarness(done != nullptr, "create WFE completion event");
    HANDLE setter = CreateThread(
        nullptr, 0,
        [](void* done_event) -> DWORD {
          Sleep(300);
          flag = 7;
          RequireHarness(WaitForSingleObject(static_cast<HANDLE>(done_event), 5000) == WAIT_OBJECT_0,
                         "WFE guest returned within 5 seconds of release");
          return 0;
        },
        done, 0, nullptr);
    RequireHarness(setter != nullptr, "create WFE setter/watchdog");
    FILETIME c, e, k0, u0, k1, u1;
    RequireHarness(GetThreadTimes(GetCurrentThread(), &c, &e, &k0, &u0) != 0,
                   "read WFE starting CPU time");
    auto t0 = std::chrono::steady_clock::now();
    uint64_t args[1] = {reinterpret_cast<uint64_t>(&flag)};
    uint64_t r = api->call(fn, args, 1);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    RequireHarness(GetThreadTimes(GetCurrentThread(), &c, &e, &k1, &u1) != 0,
                   "read WFE ending CPU time");
    RequireHarness(SetEvent(done) != 0, "signal WFE completion");
    auto ticks = [](const FILETIME& f) {
      return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
    };
    double cpu_ms = static_cast<double>(ticks(u1) - ticks(u0) + ticks(k1) - ticks(k0)) / 1e4;
    RequireHarness(WaitForSingleObject(setter, 5000) == WAIT_OBJECT_0,
                   "WFE setter/watchdog completed within 5 seconds");
    CloseHandle(setter);
    CloseHandle(done);
    std::printf("INFO  WFE wait: %.0f ms elapsed, %.0f ms CPU\n", ms, cpu_ms);
    Check("WFE spin-wait ends on a plain store (returns 7)", r == 7 && ms < 5000);
    Check("WFE spin-wait mostly sleeps (CPU < half the wait)", cpu_ms < ms / 2);
  }

  // 10. Translation cache coherence (roadmap N13). The guest maps, unmaps,
  //     re-protects and moves memory through its own mmap/munmap/mprotect/
  //     mremap (the translator's wrappers around the host's). A translation
  //     must not outlive the mapping it was made from: code that runs at an
  //     address is the code that is there now.
  {
    void* guest_mmap = api->guest_symbol("mmap");
    void* guest_munmap = api->guest_symbol("munmap");
    void* guest_mprotect = api->guest_symbol("mprotect");
    void* guest_mremap = api->guest_symbol("mremap");
    RequireHarness(guest_mmap && guest_munmap && guest_mprotect && guest_mremap,
                   "the translator wraps the host's mapping calls");
    auto map = [&](void* addr, int prot, int flags) {
      uint64_t args[6] = {reinterpret_cast<uint64_t>(addr), kMapSize, static_cast<uint64_t>(prot),
                          static_cast<uint64_t>(flags | kMapPrivate | kMapAnonymous),
                          ~uint64_t{0}, 0};
      auto* p = reinterpret_cast<uint32_t*>(api->call(guest_mmap, args, 6));
      RequireHarness(p != reinterpret_cast<uint32_t*>(-1), "guest mmap");
      return p;
    };
    auto unmap = [&](void* addr) {
      uint64_t args[2] = {reinterpret_cast<uint64_t>(addr), kMapSize};
      RequireHarness(api->call(guest_munmap, args, 2) == 0, "guest munmap");
    };
    auto protect = [&](void* addr, int prot) {
      uint64_t args[3] = {reinterpret_cast<uint64_t>(addr), kMapSize, static_cast<uint64_t>(prot)};
      RequireHarness(api->call(guest_mprotect, args, 3) == 0, "guest mprotect");
    };
    auto returns = [](uint32_t* code, uint16_t value) {
      code[0] = MovzX(0, value);
      code[1] = kRet;
    };
    const int rwx = 1 | kProtWrite | kProtExec;
    const int rw = 1 | kProtWrite;

    // 10a. munmap. The address is free for anything else afterwards; what is
    //      mapped there next is not the guest's old code.
    uint32_t* jit = map(nullptr, rwx, 0);
    returns(jit, 1);
    Check("code in a guest PROT_EXEC mapping runs", api->is_guest_code(jit) == 1 &&
                                                    api->call(jit, nullptr, 0) == 1);
    unmap(jit);
    Check("an unmapped guest mapping is no longer guest code", api->is_guest_code(jit) == 0);

    // 10b. The loader maps an object's code where the guest's unmapped code
    //      was (a library loaded at a reused or reserved address): add_code.
    RequireHarness(VirtualAlloc(jit, kMapSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) == jit,
                   "reuse the unmapped guest address for loader-mapped code");
    returns(jit, 2);
    api->add_code(jit, 8, "reused_by_loader");
    {
      const uint64_t r = api->call(jit, nullptr, 0);
      Check("loader code at a reused address runs, not the old translation", r == 2,
            r == 1 ? "ran the unmapped mapping's translation" : "");
    }

    //      The same without an munmap: the guest keeps the address space as a
    //      PROT_NONE reservation (android_dlopen_ext's reserved address) and
    //      the loader maps the object's segments into it itself.
    {
      uint32_t* reserved = map(nullptr, rwx, 0);
      returns(reserved, 1);
      Check("code runs before its pages become a reservation", api->call(reserved, nullptr, 0) == 1);
      protect(reserved, 0);
      Check("pages the guest made PROT_NONE are not guest code", api->is_guest_code(reserved) == 0);
      DWORD old;
      RequireHarness(VirtualProtect(reserved, kMapSize, PAGE_READWRITE, &old) != 0,
                     "the loader maps a segment into the reservation");
      returns(reserved, 2);
      api->add_code(reserved, 8, "loaded_into_reservation");
      const uint64_t r = api->call(reserved, nullptr, 0);
      Check("loader code in a guest reservation runs, not the old translation", r == 2,
            r == 1 ? "ran the translation of the code the reservation replaced" : "");
    }

    // 10c. Host code is mapped where the guest's unmapped code was (another
    //      DLL, the host's own executable memory): a guest call of a pointer
    //      into it is a host call, as for any host function pointer.
    {
      uint32_t* old_code = map(nullptr, rwx, 0);
      returns(old_code, 1);
      uint32_t caller[] = {0xD10043FFu, 0xF90003FEu, 0xAA0203F0u, kBlrX16,
                           0xF94003FEu, 0x910043FFu, kRet};  // calls the pointer in x2
      void* call_pointer = GuestPage(caller, 7);
      api->add_code(call_pointer, sizeof(caller), "call_pointer");
      uint64_t args[3] = {0, 0, reinterpret_cast<uint64_t>(old_code)};
      Check("guest calls guest code through a pointer", api->call(call_pointer, args, 3) == 1);
      unmap(old_code);
      RequireHarness(VirtualAlloc(old_code, kMapSize, MEM_COMMIT | MEM_RESERVE,
                                  PAGE_EXECUTE_READWRITE) == old_code,
                     "reuse the unmapped guest address for host code");
      const uint8_t host_seven[] = {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};  // mov eax, 7; ret
      std::memcpy(old_code, host_seven, sizeof(host_seven));
      FlushInstructionCache(GetCurrentProcess(), old_code, sizeof(host_seven));
      const uint64_t r = api->call(call_pointer, args, 3);
      Check("host code at a reused address is called as host code", r == 7,
            r == 1 ? "ran the unmapped mapping's translation" : "");
    }

    // 10d. A host_entry stub and the DEP redirect follow the address: the
    //      guest's new mapping there runs its own code.
    {
      uint32_t twice[] = {0xD37FF800u /* lsl x0, x0, #1 */, kRet};
      uint32_t four_times[] = {0xD37EF400u /* lsl x0, x0, #2 */, kRet};
      uint32_t* callback = map(nullptr, rwx, 0);
      std::memcpy(callback, twice, sizeof(twice));
      using Entry = uint64_t(__attribute__((sysv_abi))*)(uint64_t);
      auto stub = reinterpret_cast<Entry>(api->host_entry(callback));
      Check("host_entry of code in a guest mapping (21*2)", stub != nullptr && stub(21) == 42 &&
            host_apply(reinterpret_cast<Callback>(callback), 21) == 42);
      unmap(callback);
      RequireHarness(map(callback, rwx, 0) == callback, "map new guest code at the same address");
      std::memcpy(callback, four_times, sizeof(four_times));
      // A stub names an address, not its contents: one the host kept (a
      // registered native method's entry) enters whatever the guest has there.
      Check("a kept host_entry stub runs the new code at its address (21*4)", stub(21) == 84);
      stub = reinterpret_cast<Entry>(api->host_entry(callback));
      Check("host_entry of new code at a reused address (21*4)", stub != nullptr && stub(21) == 84);
      Check("DEP redirect into new code at a reused address (21*4)",
            host_apply(reinterpret_cast<Callback>(callback), 21) == 84);
    }

    // 10e. A non-executable MAP_FIXED mapping replaces executable code: the
    //      pages are data until the guest makes them executable again.
    {
      uint32_t* code = map(nullptr, rwx, 0);
      returns(code, 1);
      Check("code runs before it is replaced by a data mapping", api->call(code, nullptr, 0) == 1);
      RequireHarness(map(code, rw, kMapFixed) == code, "MAP_FIXED data mapping over guest code");
      Check("a data mapping over guest code is not guest code", api->is_guest_code(code) == 0);
      returns(code, 2);
      protect(code, 1 | kProtExec);
      Check("the replacement runs once the guest makes it executable",
            api->is_guest_code(code) == 1 && api->call(code, nullptr, 0) == 2);
    }

    // 10f. mremap moves a writable, executable mapping (a JIT growing its
    //      buffer): it is executable at its new address and gone from the old.
    {
      uint32_t* code = map(nullptr, rwx, 0);
      returns(code, 5);
      Check("code runs before its mapping moves", api->call(code, nullptr, 0) == 5);
      uint64_t args[5] = {reinterpret_cast<uint64_t>(code), kMapSize, kMapSize, kMremapMayMove, 0};
      auto* moved = reinterpret_cast<uint32_t*>(api->call(guest_mremap, args, 5));
      RequireHarness(moved != reinterpret_cast<uint32_t*>(-1) && moved != code, "guest mremap moved");
      const bool executable = api->is_guest_code(moved) == 1;
      Check("a moved PROT_EXEC mapping is guest code at its new address", executable);
      Check("a moved PROT_EXEC mapping runs at its new address",
            executable && api->call(moved, nullptr, 0) == 5);
      Check("the address a mapping moved from is no longer guest code",
            api->is_guest_code(code) == 0);
    }

    // 10f2. mprotect without PROT_EXEC makes code data (a call there is
    //       SIGSEGV on a device); with it again, what is there now runs.
    {
      uint32_t* code = map(nullptr, rwx, 0);
      returns(code, 1);
      Check("code runs before the guest removes PROT_EXEC", api->call(code, nullptr, 0) == 1);
      protect(code, rw);
      Check("pages without PROT_EXEC are not guest code", api->is_guest_code(code) == 0);
      returns(code, 2);
      protect(code, 1 | kProtExec);
      Check("code rewritten while not executable runs once it is again",
            api->is_guest_code(code) == 1 && api->call(code, nullptr, 0) == 2);
    }

    // 10f3. An executable mapping grown in place by mremap: the new pages
    //       are executable too.
    {
      constexpr size_t kHalf = kMapSize / 2;
      uint64_t map_args[6] = {0, kHalf, static_cast<uint64_t>(rwx),
                              static_cast<uint64_t>(kMapPrivate | kMapAnonymous), ~uint64_t{0}, 0};
      auto* code = reinterpret_cast<uint32_t*>(api->call(guest_mmap, map_args, 6));
      RequireHarness(code != reinterpret_cast<uint32_t*>(-1), "guest mmap of half an allocation");
      returns(code, 3);
      Check("code runs in the mapping before it grows", api->call(code, nullptr, 0) == 3);
      uint64_t grow[5] = {reinterpret_cast<uint64_t>(code), kHalf, kMapSize, 0, 0};
      RequireHarness(api->call(guest_mremap, grow, 5) == reinterpret_cast<uint64_t>(code),
                     "guest mremap grew the mapping in place");
      uint32_t* tail = code + kHalf / 4;
      returns(tail, 4);
      const bool executable = api->is_guest_code(tail) == 1;
      Check("the pages an executable mapping grew by are guest code", executable);
      Check("code in the grown part runs", executable && api->call(tail, nullptr, 0) == 4);
    }

    // 10f4. One invalidated range, several translated functions in it: all
    //       of them are dropped, not the first one found.
    {
      uint32_t* code = map(nullptr, rwx, 0);
      constexpr int kFunctions = 6;
      constexpr size_t kStride = 0x400 / 4;  // 1 KiB apart, across two pages
      bool ran = true;
      for (int i = 0; i < kFunctions; ++i) returns(code + i * kStride, static_cast<uint16_t>(10 + i));
      for (int i = 0; i < kFunctions; ++i) ran &= api->call(code + i * kStride, nullptr, 0) == 10u + i;
      Check("several functions of one mapping run", ran);
      for (int i = 0; i < kFunctions; ++i) returns(code + i * kStride, static_cast<uint16_t>(20 + i));
      protect(code, 1 | kProtExec);  // written while writable: the whole range is dropped
      int stale = 0;
      for (int i = 0; i < kFunctions; ++i) stale += api->call(code + i * kStride, nullptr, 0) != 20u + i;
      char detail[64];
      std::snprintf(detail, sizeof(detail), "%d of %d still ran their old code", stale, kFunctions);
      Check("every function in an invalidated range runs its new code", stale == 0,
            stale == 0 ? "" : detail);
    }

    // 10f5. Overlapping translations: straight-line code entered at its
    //       start, then inside it past a cache line, then between the two.
    //       The third block overlaps both recorded segments. A rewrite of one
    //       instruction in the last line, with IC IVAU of that line only,
    //       must reach all three.
    {
      constexpr size_t kInstructions = 48;  // three 64-byte lines; the last is ret
      uint32_t body[kInstructions];
      for (size_t i = 0; i + 1 < kInstructions; ++i) body[i] = 0x91000400u;  // add x0, x0, #1
      body[kInstructions - 1] = kRet;
      auto* code = static_cast<uint32_t*>(GuestPage(body, kInstructions));
      api->add_code(code, sizeof(body), "overlapping_blocks");
      uint32_t flush_code[] = {0xD50B7520u /* ic ivau, x0 */, 0xD5033FDFu /* isb */, kRet};
      void* flush = GuestPage(flush_code, 3);
      api->add_code(flush, sizeof(flush_code), "flush_line");
      const size_t entries[3] = {0, 32, 16};  // instruction index: 0x00, 0x80, 0x40
      auto runs = [&](uint64_t extra) {
        int wrong = 0;
        for (size_t entry : entries) {
          uint64_t args[1] = {0};
          wrong += api->call(code + entry, args, 1) != kInstructions - 1 - entry + extra;
        }
        return wrong;
      };
      Check("code entered at three overlapping places runs", runs(0) == 0);
      code[40] = 0x91019000u;  // add x0, x0, #100, at 0xA0 in the third line
      uint64_t line[1] = {reinterpret_cast<uint64_t>(code + 40)};
      api->call(flush, line, 1);
      const int stale = runs(99);
      char detail[64];
      std::snprintf(detail, sizeof(detail), "%d of 3 entries still ran the old instruction", stale);
      Check("a rewrite in a line that three overlapping blocks share reaches each", stale == 0,
            stale == 0 ? "" : detail);
    }

    // 10g. One thread rewrites a function (store, IC IVAU, ISB) while others
    //      call it. A caller that starts after a version was published (after
    //      its IC IVAU and ISB) must run that version or a later one, and
    //      never go back to an older one.
    {
      static uint32_t* s_patched = map(nullptr, rwx, 0);
      returns(s_patched, 1);
      uint32_t flush_code[] = {0xD50B7520u /* ic ivau, x0 */, 0xD5033FDFu /* isb */, kRet};
      void* flush = GuestPage(flush_code, 3);
      api->add_code(flush, sizeof(flush_code), "flush");
      static const gesher_arm64_api* s_api = api;
      static std::atomic<uint32_t> published{1};
      static std::atomic<uint32_t> stale{0}, calls{0};
      static std::atomic<bool> stop{false};
      constexpr uint32_t kVersions = 4000;
      auto executor = [](void*) -> DWORD {
        uint64_t last = 1;
        while (!stop.load()) {
          const uint32_t expected = published.load();
          const uint64_t r = s_api->call(s_patched, nullptr, 0);
          if (r < expected || r < last || r > kVersions) stale.fetch_add(1);
          last = r;
          calls.fetch_add(1);
        }
        return 0;
      };
      HANDLE executors[3];
      for (HANDLE& h : executors) {
        h = CreateThread(nullptr, 0, executor, nullptr, 0, nullptr);
        RequireHarness(h != nullptr, "create a thread that runs the patched code");
      }
      const ULONGLONG deadline = GetTickCount64() + 120000;
      while (calls.load() < 100) {
        RequireHarness(GetTickCount64() < deadline, "the patched code ran on other threads");
        Sleep(1);
      }
      for (uint32_t version = 2; version <= kVersions; ++version) {
        __atomic_store_n(&s_patched[0], MovzX(0, static_cast<uint16_t>(version)), __ATOMIC_SEQ_CST);
        uint64_t args[1] = {reinterpret_cast<uint64_t>(s_patched)};
        api->call(flush, args, 1);
        published.store(version);
        if ((version & 0xFF) == 0) Sleep(1);  // let the callers run between versions
      }
      stop.store(true);
      RequireHarness(WaitForMultipleObjects(3, executors, TRUE, 120000) == WAIT_OBJECT_0,
                     "the threads running the patched code ended");
      for (HANDLE h : executors) CloseHandle(h);
      std::printf("INFO  %u versions patched under %u concurrent calls\n", kVersions, calls.load());
      Check("concurrent callers never run a version older than the published one",
            stale.load() == 0 && api->call(s_patched, nullptr, 0) == kVersions);
    }

    // 10h. A thread that never leaves guest code (no ISB, hint, host call or
    //      syscall of its own) is stopped by another thread's IC IVAU; ISB.
    {
      //   stp x29,x30,[sp,#-32]!; str x19,[sp,#16]; mov x19,x0;
      //   L: blr x19; cmp x0,#1; b.eq L; ldr x19,[sp,#16]; ldp x29,x30,[sp],#32; ret
      uint32_t spin_code[] = {0xA9BE7BFDu, 0xF9000BF3u, 0xAA0003F3u, 0xD63F0260u, 0xF100041Fu,
                              0x54FFFFC0u, 0xF9400BF3u, 0xA8C27BFDu, kRet};
      static void* s_spin = GuestPage(spin_code, 9);
      api->add_code(s_spin, sizeof(spin_code), "spin");
      static uint32_t* s_target = map(nullptr, rwx, 0);
      returns(s_target, 1);
      uint32_t flush_code[] = {0xD50B7520u, 0xD5033FDFu, kRet};
      void* flush = GuestPage(flush_code, 3);
      api->add_code(flush, sizeof(flush_code), "flush_spin");
      static const gesher_arm64_api* s_api = api;
      static std::atomic<uint64_t> saw{0};
      HANDLE spinner = CreateThread(
          nullptr, 0,
          [](void*) -> DWORD {
            uint64_t args[1] = {reinterpret_cast<uint64_t>(s_target)};
            saw.store(s_api->call(s_spin, args, 1));
            return 0;
          },
          nullptr, 0, nullptr);
      RequireHarness(spinner != nullptr, "create the spinning guest thread");
      Sleep(200);  // it is inside the guest loop (or reaches it: either order must end)
      __atomic_store_n(&s_target[0], MovzX(0, 2), __ATOMIC_SEQ_CST);
      uint64_t args[1] = {reinterpret_cast<uint64_t>(s_target)};
      api->call(flush, args, 1);
      RequireHarness(WaitForSingleObject(spinner, 60000) == WAIT_OBJECT_0,
                     "a thread spinning in guest code ran the rewritten function within 60 seconds");
      CloseHandle(spinner);
      Check("a thread spinning in guest code runs another thread's rewrite", saw.load() == 2);
    }
  }

  // 11. Lazy guest stack commit: initial commit is small (< 1 MiB of the 8 MiB
  //     reservation), deep guest frames grow on demand, and CallHost commits
  //     untouched guest stack frames down to SP before host code touches them.
  {
    // Return current SP: add x0, sp, #0; ret
    uint32_t get_sp_code[] = {0x910003E0u, kRet};
    void* get_sp_fn = GuestPage(get_sp_code, 2);
    api->add_code(get_sp_fn, sizeof(get_sp_code), "get_sp");
    uint64_t sp = api->call(get_sp_fn, nullptr, 0);
    auto state = [](uint64_t a) {
      MEMORY_BASIC_INFORMATION m = {};
      return VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof(m)) != 0 ? m.State : 0;
    };
    auto protection = [](uint64_t a) {
      MEMORY_BASIC_INFORMATION m = {};
      return VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof(m)) != 0 ? m.Protect : 0;
    };
    Check("guest stack: SP is committed, 1 MiB below it only reserved",
          state(sp) == MEM_COMMIT && state(sp - (1u << 20)) == MEM_RESERVE);
    const uint64_t deep = sp - (512u << 10);
    const bool deep_reserved = state(deep) == MEM_RESERVE;

    // Touch 512 KiB below SP:
    //   sub sp, sp, #128, lsl #12
    //   movz x1, #0x1234
    //   str x1, [sp]
    //   ldr x0, [sp]
    //   add sp, sp, #128, lsl #12
    //   ret
    uint32_t deep_code[] = {0xD14203FFu, MovzX(1, 0x1234), 0xF90003E1u, 0xF94003E0u,
                            0x914203FFu, kRet};
    void* deep_fn = GuestPage(deep_code, 6);
    api->add_code(deep_fn, sizeof(deep_code), "deep_stack");
    uint64_t r = api->call(deep_fn, nullptr, 0);
    Check("guest stack grows lazily across 512 KiB frame",
          deep_reserved && r == 0x1234 && state(deep) == MEM_COMMIT);

    // Allocate 1 MiB frame without touching [sp], pass sp to host_write_stack:
    //   stp x29, x30, [sp, #-16]!
    //   sub sp, sp, #256, lsl #12
    //   add x0, sp, #0
    //   mov x16, x1 (orr x16, xzr, x1 = 0xAA0103F0)
    //   blr x16
    //   add sp, sp, #256, lsl #12
    //   ldp x29, x30, [sp], #16
    //   ret
    void* host_tramp = bind(reinterpret_cast<void*>(&host_write_stack));
    uint32_t host_stack_code[] = {0xA9BF7BFDu, 0xD14403FFu, 0x910003E0u, 0xAA0103F0u,
                                  kBlrX16,     0x914403FFu, 0xA8C17BFDu, kRet};
    void* host_stack_fn = GuestPage(host_stack_code, 8);
    api->add_code(host_stack_fn, sizeof(host_stack_code), "host_deep_stack");
    uint64_t args[2] = {0, reinterpret_cast<uint64_t>(host_tramp)};
    uint64_t hr = api->call(host_stack_fn, args, 2);
    Check("CallHost commits untouched 1 MiB guest stack frame", hr == 0x5A5A1234ULL);

    // A page the guest protected while it was only reserved (the mman shim
    // commits it no-access for mprotect(PROT_NONE)) keeps its protection when
    // the stack grows past it: a guard of the app's own still faults.
    const uint64_t guard_page = (sp - (2u << 20)) & ~uint64_t{0xFFF};
    const bool guard_set =
        state(guard_page) == MEM_RESERVE &&
        VirtualAlloc(reinterpret_cast<void*>(guard_page), 0x1000, MEM_COMMIT, PAGE_NOACCESS) !=
            nullptr;
    //   sub sp, sp, #768, lsl #12  (3 MiB)
    //   movz x1, #0x77
    //   str x1, [sp]
    //   ldr x0, [sp]
    //   add sp, sp, #768, lsl #12
    //   ret
    uint32_t past_guard_code[] = {0xD14C03FFu, MovzX(1, 0x77), 0xF90003E1u, 0xF94003E0u,
                                  0x914C03FFu, kRet};
    void* past_guard_fn = GuestPage(past_guard_code, 6);
    api->add_code(past_guard_fn, sizeof(past_guard_code), "past_app_guard");
    uint64_t pr = api->call(past_guard_fn, nullptr, 0);
    Check("guest stack growth keeps an app's PROT_NONE page no-access",
          guard_set && pr == 0x77 && protection(guard_page) == PAGE_NOACCESS &&
              state(guard_page - 0x1000) == MEM_COMMIT);

    // Another thread writes into this thread's guest stack where it was never
    // touched (a buffer handed over before use): the page is committed for it.
    const uint64_t foreign = sp - (5u << 20);
    const bool foreign_reserved = state(foreign) == MEM_RESERVE;
    uint64_t foreign_value = 0;
    std::thread writer([&] {
      *reinterpret_cast<volatile uint64_t*>(foreign) = 0xF0F0;
      foreign_value = *reinterpret_cast<volatile uint64_t*>(foreign);
    });
    writer.join();
    Check("another thread's write commits untouched guest stack",
          foreign_reserved && foreign_value == 0xF0F0 && state(foreign) == MEM_COMMIT);
  }

  // Acquire loads (LDAR, LDARH, LDARB) of a page the guest may only read, as
  // V8 reads its read-only heap and R-X code and Dart its VM isolate: the
  // values, and no host write fault on the way (a locked read-modify-write
  // faulted there, and each fault cost an exception dispatch and
  // VirtualQuery calls in the translator's handler).
  {
    //   ldar x1, [x0]; ldar w2, [x0]; ldarh w3, [x0]; ldarb w4, [x0]
    //   eor x0, x1, x2; eor x0, x0, x3; eor x0, x0, x4; ret
    uint32_t code[] = {0xC8DFFC01u, 0x88DFFC02u, 0x48DFFC03u, 0x08DFFC04u,
                       0xCA020020u, 0xCA030000u, 0xCA040000u, kRet};
    void* fn = GuestPageNX(code, 8);
    api->add_code(fn, sizeof(code), "acquire_loads_read_only");
    auto* data = static_cast<uint64_t*>(
        VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    RequireHarness(data != nullptr, "allocate the read-only data page");
    const uint64_t v = 0x8899AABBCCDDEEF1ull;
    data[8] = v;
    DWORD old = 0;
    RequireHarness(VirtualProtect(data, 0x1000, PAGE_READONLY, &old) != 0,
                   "make the data page read-only");
    g_watch_start.store(reinterpret_cast<uintptr_t>(data));
    g_watch_end.store(reinterpret_cast<uintptr_t>(data) + 0x1000);
    void* watcher = AddVectoredExceptionHandler(1, CountWatchedWriteFaults);
    RequireHarness(watcher != nullptr, "add the fault-counting handler");
    uint64_t args[1] = {reinterpret_cast<uint64_t>(&data[8])};
    const uint64_t r = api->call(fn, args, 1);
    RemoveVectoredExceptionHandler(watcher);
    const uint64_t expected = v ^ static_cast<uint32_t>(v) ^ static_cast<uint16_t>(v) ^
                              static_cast<uint8_t>(v);
    Check("LDAR/LDARH/LDARB of a read-only page", r == expected && data[8] == v);
    char detail[64];
    std::snprintf(detail, sizeof(detail), "%u write fault(s)", g_watched_write_faults.load());
    Check("acquire loads of a read-only page do not fault", g_watched_write_faults.load() == 0,
          detail);
    VirtualFree(data, 0, MEM_RELEASE);
  }

  // Store buffering with release stores and acquire loads (STLR, LDAR) on two
  // threads, in lockstep: x[i] = 1; r0 = y[i] against y[i] = 1; r1 = x[i].
  // AArch64 forbids r0 == r1 == 0 for STLR followed by LDAR (RCsc): the
  // translated store must still drain before the plain acquire load. The
  // same loop with STR/LDR (allowed to reorder, and x86-TSO does) shows the
  // test can see the outcome.
  {
    //   mov x6, #0
    // 1: str x6, [x4]            publish this thread's iteration
    // 2: ldr x7, [x5]; cmp x7, x6; b.lo 2b   wait for the other's
    //   mov x8, #1; stlr x8, [x0]; ldar x9, [x1]; str x9, [x2]
    //   add x0, x0, #8; add x1, x1, #8; add x2, x2, #8; add x6, x6, #1
    //   cmp x6, x3; b.lo 1b; ret
    uint32_t code[] = {0xD2800006u, 0xF9000086u, 0xF94000A7u, 0xEB0600FFu,
                       0x54FFFFC3u, 0xD2800028u, 0xC89FFC08u, 0xC8DFFC29u,
                       0xF9000049u, 0x91002000u, 0x91002021u, 0x91002042u,
                       0x910004C6u, 0xEB0300DFu, 0x54FFFE63u, kRet};
    void* ordered_fn = GuestPageNX(code, 16);
    api->add_code(ordered_fn, sizeof(code), "store_buffering_release_acquire");
    code[6] = 0xF9000008u;  // str x8, [x0]
    code[7] = 0xF9400029u;  // ldr x9, [x1]
    void* plain_fn = GuestPageNX(code, 16);
    api->add_code(plain_fn, sizeof(code), "store_buffering_plain");
    constexpr uint64_t kRounds = 200000;
    auto both_zero = [&](void* fn) {
      std::vector<uint64_t> x(kRounds), y(kRounds), r0(kRounds, 2), r1(kRounds, 2);
      alignas(64) static uint64_t progress[2][8];
      progress[0][0] = progress[1][0] = 0;
      auto run = [&](uint64_t* mine, uint64_t* theirs, uint64_t* results, int self) {
        uint64_t args[6] = {reinterpret_cast<uint64_t>(mine), reinterpret_cast<uint64_t>(theirs),
                            reinterpret_cast<uint64_t>(results), kRounds,
                            reinterpret_cast<uint64_t>(&progress[self][0]),
                            reinterpret_cast<uint64_t>(&progress[1 - self][0])};
        api->call(fn, args, 6);
      };
      std::thread a(run, x.data(), y.data(), r0.data(), 0);
      std::thread b(run, y.data(), x.data(), r1.data(), 1);
      a.join();
      b.join();
      uint64_t count = 0;
      for (uint64_t i = 0; i < kRounds; ++i) {
        if (r0[i] > 1 || r1[i] > 1) return ~uint64_t{0};  // a round the guest did not run
        count += r0[i] == 0 && r1[i] == 0;
      }
      return count;
    };
    const uint64_t ordered = both_zero(ordered_fn);
    // The control must see the outcome, or a pass above means nothing (the
    // two threads never overlapped). Lockstep needs two processors at once.
    const bool parallel = std::thread::hardware_concurrency() >= 2;
    uint64_t plain = 0;
    for (int attempt = 0; parallel && attempt < 5 && (plain == 0 || plain == ~uint64_t{0}); ++attempt) {
      plain = both_zero(plain_fn);
    }
    char detail[96];
    std::snprintf(detail, sizeof(detail), "%llu of %llu (plain STR/LDR: %llu)",
                  static_cast<unsigned long long>(ordered),
                  static_cast<unsigned long long>(kRounds), static_cast<unsigned long long>(plain));
    Check("STLR then LDAR never both read 0 (store buffering)", ordered == 0, detail);
    if (parallel) {
      Check("plain STR then LDR can both read 0 (the store-buffering control sees it)",
            plain != 0 && plain != ~uint64_t{0}, detail);
    } else {
      std::printf("  (store-buffering control skipped: one processor)\n");
    }
  }

  std::printf("\n");
  if (failures == 0) {
    std::printf("arm64_smoke_test all passed\n");
    return 0;
  }
  std::printf("%d check(s) failed\n", failures);
  return 1;
}
