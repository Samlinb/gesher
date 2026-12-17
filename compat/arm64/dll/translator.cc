// gesher arm64 translator: gesher_arm64.dll. Runs guest AArch64 code with
// dynarmic (A64 frontend, x86-64 backend) in the host process, the guest
// sharing the host address space, and marshals AAPCS64 <-> the host ABI in
// both directions. docs/arm64.md, docs/decisions/0047-arm64-translation.md.
//
// gesher_arm64_init() exchanges the two interface tables
// (gesher/arm64_translator.h). Then the loader (compat/arm64, compat/elf):
//  - add_code() registers each mapped guest executable segment. dynarmic only
//    translates code inside registered regions; a guest branch anywhere else
//    is a call of a host (System V) function, or a crash if nothing is there.
//  - each guest import that resolves to a host function is bound to a guest
//    trampoline `SVC #n; RET`; CallSVC(n) calls the host function n through
//    gesher_call_host_sysv (AAPCS64 -> System V).
//  - host code calls guest functions through host_entry(fn) System V stubs,
//    or straight through the guest pointer: guest code pages are not
//    executable, so the call faults (DEP) and the vectored handler resumes it
//    at the function's host_entry stub.
//  - a fault, an undefined instruction or a BRK in guest code ends the process
//    with an Android-style "Fatal signal" report (never a hang).

#include "translator.h"
#include "guest_counter.h"
#include "host_call.h"
#include <gesher/arm64_va_list.h>

#include <windows.h>
#include <xmmintrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"

namespace A64 = Dynarmic::A64;

// What gesher_guest_entry_shim builds from a System V call (thunks.S).
struct EntryFrame {
  uint64_t gpr[8];
  uint64_t xmm[8][2];     // xmm0..xmm7, 16 bytes each (low word first)
  const uint64_t* stack;  // the caller's stack arguments 9.. (System V)
  uint64_t out_rdx;
  uint64_t out_xmm0[2];
  uint64_t out_xmm1[2];
};
static_assert(offsetof(EntryFrame, xmm) == 64 && offsetof(EntryFrame, stack) == 192 &&
              offsetof(EntryFrame, out_rdx) == 200 && offsetof(EntryFrame, out_xmm0) == 208 &&
              offsetof(EntryFrame, out_xmm1) == 224 && sizeof(EntryFrame) == 240);

// thunks.S (Microsoft x64 entry):
extern "C" uint64_t gesher_call_host_sysv(HostCall* call);
extern "C" void gesher_guest_entry_shim();  // host_entry stubs jump here

namespace gesher_arm64 {

const gesher_arm64_host* g_host = nullptr;
unsigned (GESHER_SYSV* g_signal_exit_code)(int) = nullptr;

namespace {

// A guest's rounding mode must not escape into its native host caller. This
// also contains deliberate host fenv changes made by a nested callback.
class HostFenvScope {
 public:
  HostFenvScope() { std::fegetenv(&saved_); }
  ~HostFenvScope() { std::fesetenv(&saved_); }
 private:
  std::fenv_t saved_;
};

// Internal callbacks can run with live guest MXCSR. Native address/cache
// classification is not guest arithmetic (unordered_map may do FP math).
class GuestMxcsrScope {
 public:
  GuestMxcsrScope() : saved_(_mm_getcsr()) { _mm_setcsr(0x1f80); }
  ~GuestMxcsrScope() { _mm_setcsr(saved_); }
 private:
  unsigned saved_;
};

// --- per-thread counters (GESHER_ARM64_PROFILE) -------------------------------
// Written only by the owning thread (a plain increment), read by the profiler.
struct Counter {
  std::atomic<uint64_t> v{0};
  void Bump() { v.store(v.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }
  uint64_t Get() const { return v.load(std::memory_order_relaxed); }
};
// Written by any thread (an invalidation another thread broadcasts).
struct SharedCounter {
  std::atomic<uint64_t> v{0};
  void Add(uint64_t n) { v.fetch_add(n, std::memory_order_relaxed); }
  uint64_t Get() const { return v.load(std::memory_order_relaxed); }
};
struct ThreadCounters {
  Counter host_calls, syscalls, excl_reads, excl_writes, excl_cas_failed, hints, waits, runs;
  // The translator's own work on this thread:
  Counter code_reads;          // guest instructions read to translate them (MemoryReadCode)
  Counter code_runs;           // ... in runs of consecutive words: about the blocks translated
  Counter access_faults;       // access violations the vectored handler saw on this thread
  Counter ordered_faults;      // ... acquire loads it completed (CompleteOrderedLoad)
  Counter queries;             // VirtualQuery calls the translator made on this thread
  Counter region_lookups;      // InGuestCode lookups under g_regions_mutex (cache misses)
  Counter protection_changes;  // guest mmap/mprotect/munmap/mremap code-record updates
  Counter invalidations_sent;  // ranges this thread broadcast to every Jit (InvalidateEveryJit)
  Counter cache_clears;        // whole code caches dropped (JitCode::Clear)
  SharedCounter invalidations_received;  // ranges that reached this thread's Jits
  SharedCounter invalidated_pages;       // ... their size in pages
};
// The calling thread's counters (its Env's), or null on a thread without one.
thread_local ThreadCounters* t_counters = nullptr;

template <Counter ThreadCounters::*kCounter>
void CountHere() {
  if (ThreadCounters* counters = t_counters) (counters->*kCounter).Bump();
}

// VirtualQuery for the translator, counted for the profiler (a kernel call).
SIZE_T QueryMemory(const void* address, MEMORY_BASIC_INFORMATION* mbi) {
  CountHere<&ThreadCounters::queries>();
  return VirtualQuery(address, mbi, sizeof(*mbi));
}

// --- guest code regions -------------------------------------------------------
struct CodeRegion {
  uintptr_t start;
  uintptr_t end;
};
std::shared_mutex g_regions_mutex;
std::vector<CodeRegion> g_regions;
// Each classifier and Jit independently observes pending-load retirement.
std::atomic<uint64_t> g_code_generation{1};
// Advances, under g_regions_mutex, whenever a region is removed or shortened:
// InGuestCode's per-thread copy of the last region it matched is then stale.
// (Not g_code_generation: that one costs every Jit its whole cache, and a
// guest unmapping a JIT buffer drops only that buffer's translations.)
std::atomic<uint64_t> g_regions_epoch{1};

// --- guest instruction cache maintenance -----------------------------------
// A guest that writes instructions (an inline hook a packer places on a
// function, a JIT's code) makes them visible to execution as on ARM: with
// IC IVAU for each cache line written, then ISB. Each Jit has translated
// copies of guest code: an invalidation goes to every live Jit at once, as
// IC IVAU is broadcast to every PE on ARM. dynarmic's InvalidateCacheRange is
// thread-safe and halts a Jit running guest code at its next block boundary
// (the halt check of a linked block included), so a thread spinning in guest
// code drops the copies promptly; a Jit that is not running (an outer Jit
// paused under a host call, a pooled Env's) drops them when it next runs.
//
// Only a Jit that has translated code from the range gets it: each Jit keeps
// the guest pages it read code from (a superset of what its cache holds), so
// a range no translation came from neither halts a running Jit (a Run exit
// and a reset return stack buffer) nor accumulates in a paused one. A page is
// recorded under the Jit's mutex before its code is read, and an invalidation
// checks the record under the same mutex after the guest wrote the code:
// either the invalidation sees the page, or the translation reads the new
// code.
class JitCode {
 public:
  // `counters`: the owning thread's (its Env's, which outlives the Jit).
  JitCode(A64::Jit* jit, ThreadCounters* counters) : jit_(jit), counters_(counters) {}
  A64::Jit* jit() const { return jit_; }

  // The owning thread, inside Run (MemoryReadCode), before it reads code at
  // `page`. The last page recorded needs no lock: Clear() resets it.
  void MarkTranslated(uintptr_t page) {
    if (page == last_page_) return;
    std::lock_guard<std::mutex> lock(mutex_);
    InsertPage(page);
    last_page_ = page;
  }

  // The owning thread, outside Run: the whole cache goes (and the pages with
  // it) before the Jit next translates anything.
  void Clear() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pages_.clear();
    }
    last_page_ = kNoPage;
    posted_.store(0, std::memory_order_relaxed);
    counters_->cache_clears.Bump();
    jit_->ClearCache();
  }

  // The owning thread, before Run: Run applies the ranges posted so far.
  void Dispatched() { posted_.store(0, std::memory_order_relaxed); }

  // A guest fork (ADR 0092) holds every Jit's page record while it clones, so
  // the child's copy is consistent; the child makes the lock anew.
  bool TryLockForFork() { return mutex_.try_lock(); }
  void UnlockForFork() { mutex_.unlock(); }
  void RenewForChild() { new (&mutex_) std::mutex(); }

  // Any thread. Line-precise while few ranges wait for the Jit's next
  // dispatch; then page-granular, so a paused Jit's pending set (dynarmic
  // coalesces it) stays bounded by the pages it translated, instead of
  // growing with every range or costing it its whole cache.
  void Invalidate(uintptr_t start, uintptr_t end) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!Overlaps(start, end)) return;
    if (posted_.fetch_add(1, std::memory_order_relaxed) >= kMaxPreciseRanges) {
      start &= ~uintptr_t{0xFFF};
      end = end > UINTPTR_MAX - 0xFFF ? UINTPTR_MAX & ~uintptr_t{0xFFF}
                                      : (end + 0xFFF) & ~uintptr_t{0xFFF};
    }
    counters_->invalidations_received.Add(1);
    counters_->invalidated_pages.Add(((end - start) + 0xFFF) >> 12);
    jit_->InvalidateCacheRange(start, end - start);
  }

 private:
  static constexpr uintptr_t kNoPage = 1;  // not page-aligned
  static constexpr uint32_t kMaxPreciseRanges = 256;

  // pages_: disjoint, coalesced [start, end) page ranges.
  void InsertPage(uintptr_t page) {
    const uintptr_t end = page + 0x1000;
    auto next = pages_.upper_bound(page);
    if (next != pages_.begin()) {
      auto prev = std::prev(next);
      if (prev->second > page) return;  // already there
      if (prev->second == page) {
        prev->second = end;
        if (next != pages_.end() && next->first == end) {
          prev->second = next->second;
          pages_.erase(next);
        }
        return;
      }
    }
    if (next != pages_.end() && next->first == end) {
      const uintptr_t next_end = next->second;
      pages_.erase(next);
      pages_.emplace(page, next_end);
      return;
    }
    pages_.emplace(page, end);
  }

  bool Overlaps(uintptr_t start, uintptr_t end) const {
    auto it = pages_.lower_bound(end);  // the first range starting at or past end
    if (it == pages_.begin()) return false;
    return std::prev(it)->second > start;
  }

  A64::Jit* const jit_;
  ThreadCounters* const counters_;
  std::mutex mutex_;
  std::map<uintptr_t, uintptr_t> pages_;
  uintptr_t last_page_ = kNoPage;
  std::atomic<uint32_t> posted_{0};  // ranges posted since its last dispatch
};

std::mutex g_live_jits_mutex;
std::vector<JitCode*> g_live_jits;

// Memory another process wrote here: a ptrace tracer's POKEs (ADR 0093), as
// the host's ptrace guard publishes them before this process runs on (the
// layout of gesher::ptrace::PublishedCodeWrites).
struct ExternalWrite {
  volatile int64_t epoch;
  volatile int64_t address;
  volatile int64_t size;
};
constexpr int64_t kExternalWrites = 64;
struct ExternalWrites {
  volatile int64_t epoch;
  ExternalWrite writes[kExternalWrites];
};
std::atomic<const ExternalWrites*> g_external_writes{nullptr};

int64_t ExternalEpoch() {
  const ExternalWrites* external = g_external_writes.load(std::memory_order_acquire);
  return external != nullptr ? external->epoch : 0;
}

// Called outside Jit::Run on every dispatch, also after a nested host call.
// Pooled Envs retain their generations and invalidate on their next dispatch:
// everything when this process's code changed, the written ranges when a
// tracer wrote memory (everything if more were written than the ring keeps).
void RefreshCodeCache(JitCode* code, uint64_t* seen, int64_t* seen_external) {
  const uint64_t generation = g_code_generation.load(std::memory_order_acquire);
  if (*seen != generation) {
    code->Clear();
    *seen = generation;
    *seen_external = ExternalEpoch();
    return;
  }
  const ExternalWrites* external = g_external_writes.load(std::memory_order_acquire);
  if (external == nullptr) return;
  const int64_t epoch = external->epoch;
  if (epoch == *seen_external) return;
  if (epoch < *seen_external || epoch - *seen_external > kExternalWrites) {
    code->Clear();
  } else {
    for (int64_t k = *seen_external + 1; k <= epoch; ++k) {
      const ExternalWrite& write = external->writes[k % kExternalWrites];
      if (write.epoch != k) {  // overwritten meanwhile
        code->Clear();
        break;
      }
      const uintptr_t start = static_cast<uintptr_t>(write.address);
      const uintptr_t size = static_cast<uintptr_t>(write.size);
      code->Invalidate(start, size > UINTPTR_MAX - start ? UINTPTR_MAX : start + size);
    }
  }
  *seen_external = epoch;
}

// The Jit each live Env is running, for the ptrace guard's halt: a fixed,
// lock-free table, since the guard reads it with every other thread of the
// process suspended (one may hold any lock).
constexpr size_t kRunningSlots = 4096;
std::atomic<std::atomic<A64::Jit*>*> g_running_slots[kRunningSlots];
// The halt that guard asks for when a tracer wrote guest code (a signal's
// halt is UserDefined3, Env::kSignalHalt).
constexpr Dynarmic::HaltReason kExternalWritesHalt = Dynarmic::HaltReason::UserDefined4;

size_t AddRunningSlot(std::atomic<A64::Jit*>* running) {
  for (size_t i = 0; i < kRunningSlots; ++i) {
    std::atomic<A64::Jit*>* expected = nullptr;
    if (g_running_slots[i].compare_exchange_strong(expected, running)) return i;
  }
  return kRunningSlots;  // full: this Env sees writes at its next dispatch only
}

void RegisterJit(JitCode* code) {
  std::lock_guard<std::mutex> lock(g_live_jits_mutex);
  g_live_jits.push_back(code);
}

void UnregisterJit(JitCode* code) {
  std::lock_guard<std::mutex> lock(g_live_jits_mutex);
  std::erase(g_live_jits, code);
}

void InvalidateEveryJit(uintptr_t start, uintptr_t end) {
  if (end <= start) return;
  CountHere<&ThreadCounters::invalidations_sent>();
  std::lock_guard<std::mutex> lock(g_live_jits_mutex);
  for (JitCode* code : g_live_jits) code->Invalidate(start, end);
}

// --- guest page protection ---------------------------------------------------
// The pages the guest mapped executable and not writable (mmap or mprotect),
// whose translations are therefore current: page-aligned, disjoint, coalesced
// [start, end) ranges. An mprotect that makes a range executable drops the
// translations of every page outside them (written while writable, or not
// guest code before), not of a range that stays R-X.
std::mutex g_clean_exec_mutex;
std::map<uintptr_t, uintptr_t> g_clean_exec;  // start -> end

void EraseCleanExec(uintptr_t first, uintptr_t end) {
  auto it = g_clean_exec.upper_bound(first);
  if (it != g_clean_exec.begin()) --it;
  while (it != g_clean_exec.end() && it->first < end) {
    const uintptr_t s = it->first, e = it->second;
    if (e <= first) {
      ++it;
      continue;
    }
    it = g_clean_exec.erase(it);
    if (s < first) g_clean_exec.emplace(s, first);
    if (e > end) {
      g_clean_exec.emplace(end, e);
      break;
    }
  }
}

void InsertCleanExec(uintptr_t first, uintptr_t end) {
  EraseCleanExec(first, end);
  auto next = g_clean_exec.lower_bound(first);
  if (next != g_clean_exec.end() && next->first == end) {
    end = next->second;
    g_clean_exec.erase(next);
  }
  auto prev = g_clean_exec.lower_bound(first);
  if (prev != g_clean_exec.begin() && std::prev(prev)->second == first) {
    std::prev(prev)->second = end;
    return;
  }
  g_clean_exec.emplace(first, end);
}

// The parts of [first, end) outside g_clean_exec.
std::vector<CodeRegion> UncleanParts(uintptr_t first, uintptr_t end) {
  std::vector<CodeRegion> parts;
  uintptr_t cursor = first;
  auto it = g_clean_exec.upper_bound(first);
  if (it != g_clean_exec.begin()) --it;
  for (; it != g_clean_exec.end() && it->first < end && cursor < end; ++it) {
    if (it->second <= cursor) continue;
    if (it->first > cursor) parts.push_back({cursor, it->first});
    cursor = std::max(cursor, it->second);
  }
  if (cursor < end) parts.push_back({cursor, end});
  return parts;
}

bool PageRange(const void* start, size_t size, uintptr_t* first, uintptr_t* end) {
  const uintptr_t s = reinterpret_cast<uintptr_t>(start);
  if (size == 0 || s > UINTPTR_MAX - size - 0xFFF) return false;
  *first = s & ~uintptr_t{0xFFF};
  *end = (s + size + 0xFFF) & ~uintptr_t{0xFFF};
  return true;
}

// The regions stay disjoint and coalesced: a new one absorbs those it
// overlaps or touches, so a guest that flips pages between R-X and RW (each
// flip removes and adds them) does not leave a longer list behind every time.
void AddRegion(uintptr_t start, size_t size) {
  if (size == 0 || start > UINTPTR_MAX - size) return;
  CodeRegion added{start, start + size};
  std::unique_lock<std::shared_mutex> lock(g_regions_mutex);
  std::erase_if(g_regions, [&](const CodeRegion& region) {
    if (region.end < added.start || added.end < region.start) return false;
    added.start = std::min(added.start, region.start);
    added.end = std::max(added.end, region.end);
    return true;
  });
  // One pass can miss a region that only the grown one reaches; with disjoint,
  // coalesced regions that is one on each side, both already absorbed above
  // (they touched the original bounds or a region that did).
  g_regions.push_back(added);
}

// Takes [first, end) out of the guest code regions, keeping the parts of a
// region outside it. False if no region reached into it.
bool RemoveRegions(uintptr_t first, uintptr_t end) {
  if (end <= first) return false;
  auto overlaps = [=](const CodeRegion& region) {
    return region.start < end && first < region.end;
  };
  {
    // Most guest mappings were never code: no exclusive lock for those.
    std::shared_lock<std::shared_mutex> lock(g_regions_mutex);
    if (std::none_of(g_regions.begin(), g_regions.end(), overlaps)) return false;
  }
  std::unique_lock<std::shared_mutex> lock(g_regions_mutex);
  std::vector<CodeRegion> survivors;
  survivors.reserve(g_regions.size() + 1);
  bool removed = false;
  for (const CodeRegion& region : g_regions) {
    if (!overlaps(region)) {
      survivors.push_back(region);
      continue;
    }
    removed = true;
    if (region.start < first) survivors.push_back({region.start, first});
    if (region.end > end) survivors.push_back({end, region.end});
  }
  if (removed) {
    g_regions.swap(survivors);
    g_regions_epoch.fetch_add(1, std::memory_order_release);
  }
  return removed;
}

// --- guest code pages for trampolines and guest-side helpers ------------------
// Readable, not executable: the host never runs guest code (a host call into
// one of these faults and is redirected like any other guest function).
std::mutex g_code_mutex;
uint8_t* g_code_page = nullptr;
size_t g_code_used = 0;
constexpr size_t kCodePage = 0x10000;
std::vector<uint8_t*> g_code_pages;  // every one so far

uint32_t* AllocGuestCode(size_t words) {
  std::lock_guard<std::mutex> lock(g_code_mutex);
  size_t bytes = words * 4;
  if (g_code_page == nullptr || g_code_used + bytes > kCodePage) {
    g_code_page = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kCodePage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_code_used = 0;
    if (g_code_page == nullptr) return nullptr;
    g_code_pages.push_back(g_code_page);
    AddRegion(reinterpret_cast<uintptr_t>(g_code_page), kCodePage);
  }
  auto* p = reinterpret_cast<uint32_t*>(g_code_page + g_code_used);
  g_code_used += (bytes + 15) & ~size_t{15};
  return p;
}

// --- guest trampolines for host imports --------------------------------------
// `SVC #n; RET` with n = index + 1 into g_tramps. SVC #0 is a raw Linux
// syscall made by guest code; SVC #0xFFFF is the return stub.
constexpr uint32_t kRet = 0xD65F03C0;
constexpr uint32_t Svc(uint32_t imm) { return 0xD4000001u | (imm << 5); }
constexpr uint32_t kReturnSvc = 0xFFFF;
constexpr size_t kMaxTramps = 0xFFFE;
// Each trampoline has 32 bytes to itself, the rest BRK: an in-place hook of a
// libc function (WhatsApp's libessential) overwrites its first instructions
// with a jump and a literal address, 20 bytes and more. In a 16-byte slot
// that address landed on the next function's trampoline (abort's), and the
// guest's next call there ran half an address as code.
constexpr size_t kTrampWords = 8;
constexpr uint32_t kBrk = 0xD4200000;

struct Trampoline {
  void* host_fn;
  int va_list_index;
  // A variadic function called through its va_list form (host_fn): the count
  // of its named arguments, with kVariadicFpBank if its variable arguments
  // may be floating-point (in V0..V7); -1 for any other function.
  int pointer_variadic_fixed = -1;
  uint32_t* guest_code = nullptr;
};
// Writers remain serialized by g_tramp_mutex. Readers copy one coherent
// signature without taking that process-wide mutex on every imported call.
// Every field is atomic: a seqlock over ordinary fields would still have C++
// data races during retirement or variadic-signature replacement. Sequential
// consistency gives the version and field accesses one order, so matching even
// versions cannot enclose a partially published signature. No record is freed.
class TrampolineSlot {
 public:
  void Publish(const Trampoline& value) {
    const uint64_t before = sequence_.load();
    // Saturation leaves an odd version forever. Such a slot uses the mutex
    // fallback, rather than eventually accepting an ancient version after ABA.
    if (before != UINT64_MAX) sequence_.store(before + 1);
    host_fn_.store(value.host_fn);
    va_list_index_.store(value.va_list_index);
    pointer_variadic_fixed_.store(value.pointer_variadic_fixed);
    guest_code_.store(value.guest_code);
    if (before < UINT64_MAX - 1) sequence_.store(before + 2);
  }

  bool TryRead(Trampoline* value) const {
    const uint64_t before = sequence_.load();
    if ((before & 1) != 0) return false;
    *value = ReadLocked();
    return sequence_.load() == before;
  }

  // Either the caller owns g_tramp_mutex, or TryRead validates this copy.
  Trampoline ReadLocked() const {
    return {host_fn_.load(), va_list_index_.load(),
            pointer_variadic_fixed_.load(), guest_code_.load()};
  }

 private:
  std::atomic<uint64_t> sequence_{0};
  std::atomic<void*> host_fn_{nullptr};
  std::atomic<int> va_list_index_{-1};
  std::atomic<int> pointer_variadic_fixed_{-1};
  std::atomic<uint32_t*> guest_code_{nullptr};
};
static_assert(std::atomic<uint64_t>::is_always_lock_free &&
              std::atomic<void*>::is_always_lock_free && std::atomic<int>::is_always_lock_free);
TrampolineSlot g_tramps[kMaxTramps];
std::atomic<size_t> g_tramp_count{0};
std::mutex g_tramp_mutex;
std::unordered_map<void*, size_t> g_tramp_by_fn;
std::vector<size_t> g_free_tramps;  // reuse both the index and its code slot

Trampoline ReadTrampoline(size_t index) {
  Trampoline value{};
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    if (g_tramps[index].TryRead(&value)) return value;
  }
  // Bound retries if a publishing thread is descheduled, or the same slot is
  // being changed repeatedly. Ordinary calls to stable slots take no mutex.
  std::lock_guard<std::mutex> lock(g_tramp_mutex);
  return g_tramps[index].ReadLocked();
}

// --- va_list host functions --------------------------------------------------
// Trampoline::pointer_variadic_fixed: the named argument count, and whether
// the variable arguments may be floating-point.
constexpr int kVariadicFpBank = 0x100;
constexpr int kVariadicFixedMask = 0xFF;
std::mutex g_va_mutex;
std::unordered_map<const void*, int> g_va_functions;
std::unordered_map<const void*, Trampoline> g_pointer_variadic_functions;

Trampoline HostSignature(void* fn, int va_list_index = -2) {
  std::lock_guard<std::mutex> lock(g_va_mutex);
  auto direct = g_pointer_variadic_functions.find(fn);
  if (direct != g_pointer_variadic_functions.end()) return direct->second;
  if (va_list_index != -2) return {fn, va_list_index};
  auto it = g_va_functions.find(fn);
  return {fn, it == g_va_functions.end() ? -1 : it->second};
}

// --- guest TLS (variant I: TPIDR_EL0 -> TCB, then the static TLS modules) ----
// bionic's arm64 TCB is 8 slots (TLS_SLOT_STACK_GUARD, read by
// -fstack-protector code at [TPIDR_EL0 + 40], is slot 5), so module offsets
// start at 64 and never overlap them.
constexpr size_t kTcbSize = 64;
constexpr size_t kTlsBlockSize = 256 * 1024;  // per thread
std::mutex g_tls_mutex;
size_t g_tls_offset = kTcbSize;  // highest live extent; gaps below it can be reused
size_t g_tls_clear_size = kTcbSize;  // pooled blocks can retain a rolled-back tail
struct TlsImage {
  int64_t offset;
  const void* image;
  size_t image_size;
  size_t total_size;
  DWORD owner_thread;
  bool prepared;
  bool published;
};
struct TlsBlock {
  uint8_t* base;
  DWORD owner_thread;
  size_t committed_size = kTlsBlockSize;  // contiguous prefix, under g_tls_mutex
};
std::vector<TlsImage> g_tls_images;
std::vector<TlsBlock> g_tls_blocks;  // every live thread's block (its TP)

size_t TlsCommitSize(size_t extent) {
  static const size_t page_size = [] {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return static_cast<size_t>(info.dwPageSize);
  }();
  return (extent + page_size - 1) / page_size * page_size;
}

// Only pages beyond every live reservation are dead. An interior rollback
// can share a page with another module, or precede a nested committed module.
// Failed decommit retains both the pages and their recorded commitment.
void TrimTlsBlock(TlsBlock& block, size_t extent) {
  const size_t keep = TlsCommitSize(extent);
  if (keep < block.committed_size &&
      VirtualFree(block.base + keep, block.committed_size - keep, MEM_DECOMMIT)) {
    block.committed_size = keep;
  }
}

bool CommitTlsBlocks(size_t extent) {
  const size_t required = TlsCommitSize(extent);
  for (TlsBlock& block : g_tls_blocks) {
    if (required <= block.committed_size) continue;
    if (VirtualAlloc(block.base + block.committed_size, required - block.committed_size,
                     MEM_COMMIT, PAGE_READWRITE) == nullptr) {
      // No offset has escaped. Reclaim successful growth in earlier blocks;
      // any failed cleanup stays recorded and can be reused on a later retry.
      for (TlsBlock& prior : g_tls_blocks) TrimTlsBlock(prior, g_tls_offset);
      return false;
    }
    block.committed_size = required;
  }
  return true;
}

void InitializeTlsImage(const TlsImage& image, uint8_t* base) {
  std::memset(base + image.offset, 0, image.total_size);
  if (image.image_size != 0) {
    std::memcpy(base + image.offset, image.image, image.image_size);
  }
}

int64_t ApiTlsRegister(size_t total_size, size_t align) {
  std::lock_guard<std::mutex> lock(g_tls_mutex);
  if (align < 1) align = 1;
  if ((align & (align - 1)) != 0 || align > kTlsBlockSize) return -1;
  // Zero-size modules still need distinct tokens while pending.
  const size_t reserved = std::max(total_size, size_t{1});
  if (reserved > kTlsBlockSize - kTcbSize) return -1;
  // Rollback can leave an interior gap below a nested committed module.
  // Derive occupied intervals without reordering the publication registry or
  // adding a second mutable allocation registry. Both pending and published
  // reservations retain their offsets and block reuse of their full extent.
  std::vector<const TlsImage*> ordered;
  ordered.reserve(g_tls_images.size());
  for (const TlsImage& entry : g_tls_images) ordered.push_back(&entry);
  std::sort(ordered.begin(), ordered.end(), [](const TlsImage* a, const TlsImage* b) {
    return a->offset < b->offset;
  });
  size_t off = (kTcbSize + align - 1) & ~(align - 1);
  for (const TlsImage* entry : ordered) {
    const size_t start = static_cast<size_t>(entry->offset);
    if (off <= start && reserved <= start - off) break;
    const size_t end = start + std::max(entry->total_size, size_t{1});
    off = (end + align - 1) & ~(align - 1);
  }
  if (off > kTlsBlockSize || reserved > kTlsBlockSize - off) return -1;
  // Prepare/Publish cannot report allocation failure. Commit the entire new
  // extent in every attached thread, including sleeping threads, before the
  // registration becomes visible to relocations or nested constructors.
  if (!CommitTlsBlocks(std::max(g_tls_offset, off + reserved))) return -1;
  g_tls_images.push_back({static_cast<int64_t>(off), nullptr, 0, total_size,
                          GetCurrentThreadId(), false, false});
  g_tls_offset = std::max(g_tls_offset, off + reserved);
  g_tls_clear_size = std::max(g_tls_clear_size, g_tls_offset);
  return static_cast<int64_t>(off);
}

int ApiTlsPrepare(int64_t offset, const void* image, size_t image_size, size_t total_size) {
  std::lock_guard<std::mutex> lock(g_tls_mutex);
  auto entry = std::find_if(g_tls_images.begin(), g_tls_images.end(),
      [offset](const TlsImage& ti) { return ti.offset == offset; });
  if (entry == g_tls_images.end() || entry->published || entry->total_size != total_size ||
      entry->owner_thread != GetCurrentThreadId() || image_size > total_size ||
      (image_size != 0 && image == nullptr)) return 0;
  if (entry->prepared) return entry->image == image && entry->image_size == image_size;
  entry->image = image;
  entry->image_size = image_size;
  entry->prepared = true;
  for (const TlsBlock& block : g_tls_blocks) {
    if (block.owner_thread == entry->owner_thread) InitializeTlsImage(*entry, block.base);
  }
  return 1;
}

void ApiTlsPublish(int64_t offset, const void* image, size_t image_size, size_t total_size) {
  std::lock_guard<std::mutex> lock(g_tls_mutex);
  auto entry = std::find_if(g_tls_images.begin(), g_tls_images.end(),
      [offset](const TlsImage& ti) { return ti.offset == offset; });
  if (entry == g_tls_images.end() || entry->published || entry->total_size != total_size ||
      entry->owner_thread != GetCurrentThreadId() || image_size > total_size ||
      (image_size != 0 && image == nullptr) ||
      (entry->prepared && (entry->image != image || entry->image_size != image_size))) return;
  entry->image = image;
  entry->image_size = image_size;
  entry->published = true;
  for (const TlsBlock& block : g_tls_blocks) {
    if (entry->prepared && block.owner_thread == entry->owner_thread) continue;
    InitializeTlsImage(*entry, block.base);
  }
}

int ApiTlsRollback(int64_t offset, size_t total_size) {
  std::lock_guard<std::mutex> lock(g_tls_mutex);
  auto entry = std::find_if(g_tls_images.begin(), g_tls_images.end(),
      [offset](const TlsImage& ti) { return ti.offset == offset; });
  if (entry == g_tls_images.end() || entry->published || entry->total_size != total_size ||
      entry->owner_thread != GetCurrentThreadId()) return 0;
  for (const TlsBlock& block : g_tls_blocks) {
    std::memset(block.base + offset, 0, std::max(total_size, size_t{1}));
  }
  g_tls_images.erase(entry);
  // A nested independent load may already have committed a newer extent.
  g_tls_offset = kTcbSize;
  for (const TlsImage& live : g_tls_images) {
    g_tls_offset = std::max(g_tls_offset, static_cast<size_t>(live.offset) +
                                            std::max(live.total_size, size_t{1}));
  }
  for (TlsBlock& block : g_tls_blocks) TrimTlsBlock(block, g_tls_offset);
  return 1;
}

// A published module whose library is being unloaded (any thread). Zeroed in
// every attached block, so a later module given this range starts from its
// own image only; threads attached later no longer read the (soon unmapped)
// image. Pooled blocks clear up to g_tls_clear_size on reuse, as after a
// rollback.
int ApiTlsRetire(int64_t offset, size_t total_size) {
  std::lock_guard<std::mutex> lock(g_tls_mutex);
  auto entry = std::find_if(g_tls_images.begin(), g_tls_images.end(),
      [offset](const TlsImage& ti) { return ti.offset == offset; });
  if (entry == g_tls_images.end() || !entry->published || entry->total_size != total_size)
    return 0;
  // Every attached block has the live extent committed (CommitTlsBlocks).
  for (const TlsBlock& block : g_tls_blocks) {
    std::memset(block.base + offset, 0, std::max(total_size, size_t{1}));
  }
  g_tls_images.erase(entry);
  g_tls_offset = kTcbSize;
  for (const TlsImage& live : g_tls_images) {
    g_tls_offset = std::max(g_tls_offset, static_cast<size_t>(live.offset) +
                                            std::max(live.total_size, size_t{1}));
  }
  for (TlsBlock& emptied : g_tls_blocks) TrimTlsBlock(emptied, g_tls_offset);
  return 1;
}

// --- the exclusive monitor and its processor ids ------------------------------
// Every live Jit (one per guest thread and nesting depth) has its own processor
// id. They used to be a counter modulo 64: an app with more guest threads than
// that (WhatsApp has 100+) had Jits sharing an id, and dynarmic keeps ONE
// reservation and ONE saved LDXR value per id. Two threads sharing an id that
// LDXR the same word (a contended lock, a reference count) overwrite each
// other's saved value, and the store-exclusive then compares memory with the
// OTHER thread's value: it succeeds with a result computed from a stale read,
// an update is lost, and a lock word or counter is corrupt for good (a thread
// spinning on it forever). Ids now come from a free list (the lowest free one,
// so the monitor's store-exclusive scan, patched to cover only the ids in use,
// stays short) and go back when the Jit is destroyed.
constexpr size_t kMaxProcessors = 4096;

Dynarmic::ExclusiveMonitor& Monitor() {
  static Dynarmic::ExclusiveMonitor m{kMaxProcessors};
  return m;
}

std::mutex g_ids_mutex;
std::vector<bool> g_ids_used;
size_t g_ids_active = 0;  // the monitor scans [0, g_ids_active)

size_t AcquireProcessorId() {
  std::lock_guard<std::mutex> lock(g_ids_mutex);
  size_t id = 0;
  while (id < g_ids_used.size() && g_ids_used[id]) ++id;
  if (id == g_ids_used.size()) {
    if (id >= kMaxProcessors) {
      GuestCrash(kSigSys, 1, "SYS_SECCOMP", 0, "more than 4096 live guest threads/Jits");
    }
    g_ids_used.push_back(false);
  }
  g_ids_used[id] = true;
  if (id + 1 > g_ids_active) {
    g_ids_active = id + 1;
    Monitor().SetActiveProcessorCount(g_ids_active);
  }
  return id;
}

void ReleaseProcessorId(size_t id) {
  Monitor().ClearProcessor(id);  // no stale reservation for the id's next owner
  std::lock_guard<std::mutex> lock(g_ids_mutex);
  g_ids_used[id] = false;
  size_t active = g_ids_active;
  while (active > 0 && !g_ids_used[active - 1]) --active;
  if (active != g_ids_active) {
    g_ids_active = active;
    Monitor().SetActiveProcessorCount(active);
  }
}

size_t LiveProcessorIds() {
  std::lock_guard<std::mutex> lock(g_ids_mutex);
  size_t n = 0;
  for (bool used : g_ids_used) n += used ? 1 : 0;
  return n;
}

// --- WFE / SEV -----------------------------------------------------------------
// dynarmic raises the hint instructions to ExceptionRaised (our A64 build's
// translation options hook them). On hardware, WFE sleeps until an event: a
// SEV, the PE's exclusive monitor being cleared (another core's store to the
// reserved granule), or Linux's event stream (every 100 us); a WFE spin-wait
// costs no CPU. As a no-op it burned a whole core for as long as the wait
// lasted. Here (Env::WaitForEvent):
//  - an event is: the thread's event register (SEVL; a SEV since its last
//    WFE), or its Jit's reservation in the global monitor being clear (no
//    LDXR before the WFE, or another thread's successful store-exclusive to
//    the granule cleared it). Then WFE returns at once.
//  - otherwise, for the first ~1 ms of a wait (consecutive WFEs at one PC), it
//    polls for an event with pauses and yields; after that it blocks on the
//    reservation granule's bucket of a small hashed table, which a
//    successful store-exclusive to that granule and SEV wake. A plain-store
//    release (STLR) cannot wake it: that block ends on the WaitOnAddress
//    timeout, one timer tick (1-16 ms at the default timer resolution).
constexpr uint64_t kNoReservation = 0xDEAD'DEAD'DEAD'DEADull;  // dynarmic's INVALID_EXCLUSIVE_ADDRESS
struct WfeBucket {
  std::atomic<uint64_t> epoch{0};
  std::atomic<int> waiters{0};
  char pad[64 - sizeof(std::atomic<uint64_t>) - sizeof(std::atomic<int>)];
};
WfeBucket g_wfe_buckets[64];
std::atomic<int> g_wfe_waiters{0};    // in all buckets
std::atomic<uint64_t> g_sev_count{0};  // SEVs so far

WfeBucket& BucketFor(uint64_t address) { return g_wfe_buckets[(address >> 6) & 63]; }

void WakeBucket(WfeBucket& b) {
  b.epoch.fetch_add(1, std::memory_order_seq_cst);
  WakeByAddressAll(&b.epoch);
}

// A successful store-exclusive to `address` (under the monitor's lock, after
// it cleared the reservations on it): wake the WFE waiters of its granule.
// The fence pairs with the waiter's increment before it re-checks its
// reservation, so neither side misses the other. Waking happens only when
// someone waits on that granule's bucket, so the lock is rarely held longer.
void StoreExclusiveEvent(uint64_t address) {
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (g_wfe_waiters.load(std::memory_order_relaxed) == 0) return;
  WfeBucket& b = BucketFor(address);
  if (b.waiters.load(std::memory_order_relaxed) != 0) WakeBucket(b);
}

void SignalEvent() {  // SEV: every PE's event register
  g_sev_count.fetch_add(1, std::memory_order_seq_cst);
  if (g_wfe_waiters.load(std::memory_order_seq_cst) == 0) return;
  for (WfeBucket& b : g_wfe_buckets) {
    if (b.waiters.load(std::memory_order_relaxed) != 0) WakeBucket(b);
  }
}

// QPC timing for WFE and the guest counter; guest_counter.h preserves its ABI.
uint64_t QpcFrequency() {
  static const uint64_t f = [] {
    LARGE_INTEGER v;
    QueryPerformanceFrequency(&v);
    return static_cast<uint64_t>(v.QuadPart);
  }();
  return f;
}
uint64_t QpcNow() {
  LARGE_INTEGER v;
  QueryPerformanceCounter(&v);
  return static_cast<uint64_t>(v.QuadPart);
}

// --- diagnostics: GESHER_ARM64_PROFILE ----------------------------------------
// GESHER_ARM64_PROFILE=<ms> (e.g. 5000) starts a sampler: every 10 ms it
// samples each guest thread that is using CPU (its guest PC, or the host
// function it is in), and every <ms> it reports each thread that used more
// than a quarter of a core: its counters (guest -> host calls, raw syscalls,
// exclusive loads/stores and failed store CASes, hint instructions, Run()
// re-entries) and its hottest guest PCs and host functions.
// GESHER_ARM64_PROFILE_PC=1 also turns off block linking, so the sampled guest
// PC is the current block's (slower; the default PC is the last dispatch).
int ProfilePeriodMs() {
  static const int period = [] {
    char v[16] = {};
    DWORD n = GetEnvironmentVariableA("GESHER_ARM64_PROFILE", v, sizeof(v));
    if (n == 0 || n >= sizeof(v)) return 0;
    int ms = std::atoi(v);
    return ms <= 0 ? 0 : (ms < 500 ? 500 : ms);
  }();
  return period;
}
bool ProfilePreciseEnabled() {
  static const bool on = [] {
    char v[4] = {};
    return ProfilePeriodMs() > 0 &&
           GetEnvironmentVariableA("GESHER_ARM64_PROFILE_PC", v, sizeof(v)) > 0 && v[0] == '1';
  }();
  return on;
}
void StartProfiler();

// The return stub: guest code `SVC #0xFFFF` the host sets as X30 before
// entering the guest; when the guest returns there, Run() stops.
uintptr_t g_return_stub = 0;

// Non-zero while this thread executes guest code (not while it is in a host
// call made by the guest): a fault then is the guest's.
thread_local int t_guest_running = 0;

class Env;
thread_local Env* t_env_raw = nullptr;

// Host list shape, with private ARM bank tags (see arm64_va_list.h).
struct SysvVaListTag {
  uint32_t gp_offset;
  uint32_t fp_offset;
  void* overflow_arg_area;
  void* reg_save_area;
};
struct Aapcs64VaList {
  uint8_t* stack;
  uint8_t* gr_top;
  uint8_t* vr_top;
  int32_t gr_offs;
  int32_t vr_offs;
};
struct VaListStorage {
  SysvVaListTag tag;
  gesher::abi::Arm64VaRegisters registers;
};
static_assert(sizeof(SysvVaListTag) == 24);

// Keep all eight GP slots separate from the eight FP slots. A plain SysV
// list cannot express that distinction: prefixing its overflow area with the
// seventh/eighth GP slot reorders earlier FP overflow arguments. The shim
// reads only the bank or actual stack slot requested by the consumer; even a
// literal-only format must never speculatively read beyond the guest stack.
void ConvertVaList(const Aapcs64VaList* a, VaListStorage* s) {
  int n_gp = a->gr_offs < 0 ? -a->gr_offs / 8 : 0;
  int n_fp = a->vr_offs < 0 ? -a->vr_offs / 16 : 0;
  if (n_fp > 8) n_fp = 8;
  if (n_gp > 8) n_gp = 8;
  s->registers = {a->gr_top, a->vr_top};
  s->tag.gp_offset = gesher::abi::kArm64VaTag | static_cast<uint32_t>((8 - n_gp) * 8);
  s->tag.fp_offset = gesher::abi::kArm64VaTag | static_cast<uint32_t>((8 - n_fp) * 16);
  s->tag.reg_save_area = &s->registers;
  s->tag.overflow_arg_area = a->stack;
}

// All scanf destinations are pointers, so only the GP bank is consumed.
// Keep the original guest stack as the overflow source and let NextGp read
// one argument at a time, including calls with no assignments at all.
void PointerVaList(const uint64_t (&gp)[8], void* stack, int fixed, VaListStorage* s) {
  s->registers = {reinterpret_cast<const uint8_t*>(gp + 8), nullptr};
  s->tag.gp_offset = gesher::abi::kArm64VaTag | static_cast<uint32_t>(fixed * 8);
  s->tag.fp_offset = gesher::abi::kArm64VaTag | gesher::abi::kArm64VaFpBytes;
  s->tag.reg_save_area = &s->registers;
  s->tag.overflow_arg_area = stack;
}

// The list va_start makes in a variadic guest function with `fixed` named
// integer arguments and no named floating-point ones, built for the callee
// instead: the variable arguments are X<fixed>..X7, then V0..V7 (16 bytes
// each: a double is the low half, a binary128 long double the whole), then
// the guest stack in argument order, each bank overflowing on its own.
void VariadicVaList(const uint64_t (&gp)[8], const uint64_t (&fp)[8][2], void* stack, int fixed,
                    VaListStorage* s) {
  s->registers = {reinterpret_cast<const uint8_t*>(gp + 8),
                  reinterpret_cast<const uint8_t*>(fp + 8)};
  s->tag.gp_offset = gesher::abi::kArm64VaTag | static_cast<uint32_t>(fixed * 8);
  s->tag.fp_offset = gesher::abi::kArm64VaTag;
  s->tag.reg_save_area = &s->registers;
  s->tag.overflow_arg_area = stack;
}

// Pages already found to hold host code: a guest that calls a host pointer
// (a JNIEnv table entry, dlsym's result) does so again and again.
std::shared_mutex g_host_pages_mutex;
std::unordered_map<uintptr_t, bool> g_host_pages;

bool HostExecutableUncached(uintptr_t addr);

bool FastmemEnabled() {
  static const bool enabled = [] {
    char v[8] = {};
    DWORD n = GetEnvironmentVariableA("GESHER_ARM64_FASTMEM", v, sizeof(v));
    return !(n > 0 && v[0] == '0');
  }();
  return enabled;
}

// Advances when a page leaves g_host_pages (ApiUnbindHostFunction): each
// thread's copies of the pages it found are then stale.
std::atomic<uint64_t> g_host_pages_epoch{1};

bool HostExecutable(uintptr_t addr) {
  uintptr_t page = addr & ~uintptr_t{0xFFF};
  // Every guest call of a host pointer (a JNIEnv or GL function) comes here:
  // a page this thread found already needs no lock (the shared lock of
  // libc++'s shared_mutex is a mutex every calling thread shares).
  constexpr size_t kCached = 16;
  static thread_local uintptr_t cached[kCached] = {};
  static thread_local uint64_t seen = 0;
  const uint64_t epoch = g_host_pages_epoch.load(std::memory_order_acquire);
  if (seen != epoch) {
    for (uintptr_t& p : cached) p = 0;
    seen = epoch;
  }
  uintptr_t& slot = cached[(page >> 12) % kCached];
  if (slot == page && page != 0) return true;
  {
    std::shared_lock<std::shared_mutex> lock(g_host_pages_mutex);
    auto it = g_host_pages.find(page);
    if (it != g_host_pages.end()) {
      if (it->second) slot = page;
      return it->second;
    }
  }
  bool exec = HostExecutableUncached(addr);
  if (exec) {  // only positive answers: a page may be mapped later
    std::unique_lock<std::shared_mutex> lock(g_host_pages_mutex);
    g_host_pages[page] = true;
    slot = page;
  }
  return exec;
}

bool HostExecutableUncached(uintptr_t addr) {
  MEMORY_BASIC_INFORMATION mbi;
  if (addr < 0x10000 || QueryMemory(reinterpret_cast<void*>(addr), &mbi) == 0) {
    return false;
  }
  if (mbi.State != MEM_COMMIT) return false;
  DWORD p = mbi.Protect & 0xFF;
  return p == PAGE_EXECUTE || p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE ||
         p == PAGE_EXECUTE_WRITECOPY;
}

class Env;
std::mutex g_envs_mutex;
std::vector<Env*> g_envs;  // every Env with a live thread (for the profiler)
// Every Env with a live thread, by thread ID, for thread-directed signals
// (gesher_arm64_interrupt_thread). Under g_attached_mutex.
std::mutex g_attached_mutex;
std::unordered_map<DWORD, Env*> g_attached;

// The shim's delivery of this thread's pending signals (signal_bionic.cc),
// called where the translator stopped guest code for a signal.
using DeliverSignalsFn = void(GESHER_SYSV*)();
DeliverSignalsFn DeliverSignals() {
  static DeliverSignalsFn fn = reinterpret_cast<DeliverSignalsFn>(
      g_host != nullptr && g_host->resolve != nullptr ? g_host->resolve("__gesher_deliver_signals")
                                                      : nullptr);
  return fn;
}

// The kernel's arm64 struct sigcontext (asm/sigcontext.h) and the FPSIMD
// record at the start of its __reserved area, for an SA_SIGINFO handler's
// ucontext (uc_mcontext); signal_bionic.cc places it in Bionic's ucontext_t.
struct alignas(16) A64Sigcontext {
  uint64_t fault_address;
  uint64_t regs[31];
  uint64_t sp;
  uint64_t pc;
  uint64_t pstate;
  alignas(16) uint8_t reserved[4096];
};
static_assert(offsetof(A64Sigcontext, reserved) == 288);
struct A64FpsimdContext {
  uint32_t magic;  // FPSIMD_MAGIC
  uint32_t size;
  uint32_t fpsr;
  uint32_t fpcr;
  uint64_t vregs[64];  // V0..V31, low half first
};
static_assert(sizeof(A64FpsimdContext) == 528);

class Env final : public A64::UserCallbacks {
 public:
  Env() {
    // This thread's guest TLS block (its thread pointer); Attach() fills it.
    tls_block_ = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kTlsBlockSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    tls_pointer_ = reinterpret_cast<uint64_t>(tls_block_);
    // A private guest stack for this thread, reserved up front and committed
    // lazily as the stack grows, with an uncommitted guard region at its low
    // end (a guest stack overflow faults there and is reported).
    stack_base_ = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kStackSize, MEM_RESERVE, PAGE_NOACCESS));
    if (stack_base_ != nullptr) {
      const uintptr_t top = reinterpret_cast<uintptr_t>(stack_base_ + kStackSize);
      stack_top_ = top & ~uint64_t{15};
      stack_cur_ = stack_top_;
      const uintptr_t initial_low = top - kInitialStackCommit;
      if (VirtualAlloc(reinterpret_cast<void*>(initial_low), kInitialStackCommit, MEM_COMMIT,
                       PAGE_READWRITE) != nullptr) {
        stack_committed_low_.store(initial_low, std::memory_order_release);
      } else {
        stack_committed_low_.store(top, std::memory_order_release);
      }
      PublishGuestStack(reinterpret_cast<uintptr_t>(stack_base_));
    }
  }

  ~Env() override {
    for (auto& code : code_) UnregisterJit(code.get());
    code_.clear();
    if (running_slot_ < kRunningSlots) g_running_slots[running_slot_].store(nullptr);
    jits_.clear();
    for (size_t id : ids_) ReleaseProcessorId(id);
    VirtualFree(tls_block_, 0, MEM_RELEASE);
    if (stack_base_ != nullptr) UnpublishGuestStack(reinterpret_cast<uintptr_t>(stack_base_));
    VirtualFree(stack_base_, 0, MEM_RELEASE);
  }

  // The calling thread takes this Env (new, or one an exited thread left in
  // the pool): a fresh guest TLS block with the images of the modules loaded
  // so far, an empty guest stack, the default FP state.
  void Attach() {
    {
      std::lock_guard<std::mutex> lock(g_tls_mutex);
      // A failed Park decommit can retain the last thread's bytes, including
      // a tail rolled back while parked. Clear the historical assigned extent;
      // a fresh block is zero anyway. The allocation cursor can still shrink.
      if (used_before_) std::memset(tls_block_, 0, g_tls_clear_size);
      const DWORD owner = GetCurrentThreadId();
      g_tls_blocks.push_back({tls_block_, owner});
      for (const TlsImage& ti : g_tls_images) {
        if (!ti.published && !(ti.prepared && ti.owner_thread == owner)) continue;
        InitializeTlsImage(ti, tls_block_);
      }
      // Construction/Unpark still commits the full reservation before clearing
      // historical bytes. Keep its address and every pending/published offset,
      // then release only the unassigned tail for this active attachment.
      TrimTlsBlock(g_tls_blocks.back(), g_tls_offset);
    }
    used_before_ = true;
    tls_pointer_ = reinterpret_cast<uint64_t>(tls_block_);  // a guest MSR TPIDR_EL0 may have moved it
    stack_cur_ = stack_top_;
    depth_ = 0;
    fpcr_ = fpsr_ = 0;
    event_ = false;
    wait_pc_ = 0;
    tid_ = GetCurrentThreadId();
    signal_interrupt_.store(false, std::memory_order_relaxed);
    {
      // unordered_map's load-factor arithmetic must not leave flags in the
      // caller's (native or guest) floating-point environment.
      HostFenvScope fenv;
      std::lock_guard<std::mutex> lock(g_attached_mutex);
      g_attached.insert_or_assign(tid_, this);
    }
    // This private guest allocation differs from the native callback stack.
    // Only values cross the boundary; the host registry owns pthread lifetime.
    using PublishStack = int(GESHER_SYSV*)(void*, uint64_t, uint64_t);
    static auto publish_stack = reinterpret_cast<PublishStack>(
        g_host != nullptr && g_host->resolve != nullptr
            ? g_host->resolve("__gesher_arm64_set_thread_stack") : nullptr);
    if (publish_stack) publish_stack(stack_base_, kStackSize, kGuardSize);
    // Bionic's TLS_SLOT_THREAD_ID holds pthread_self(), not the numeric tid.
    // Native code also uses the descriptor directly (e.g. its cached pid).
    // Populate the slot on every attachment, including pooled Env reuse.
    using PthreadSelf = uintptr_t(GESHER_SYSV*)();
    static auto self = reinterpret_cast<PthreadSelf>(
        g_host && g_host->resolve ? g_host->resolve("pthread_self") : nullptr);
    if (self) {
      const uintptr_t descriptor = self();
      std::memcpy(tls_block_ + sizeof(uintptr_t), &descriptor, sizeof(descriptor));
    }
    if (ProfilePeriodMs() > 0) {
      // Publish only a live profiling handle: Detach removes exactly these
      // entries before closing the handle or returning the Env to the pool.
      if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread_, 0,
                          FALSE, DUPLICATE_SAME_ACCESS)) {
        std::lock_guard<std::mutex> lock(g_envs_mutex);
        g_envs.push_back(this);
      }
    }
  }

  // The thread is exiting. Afterwards the Env may be pooled for another thread.
  void Detach() {
    {
      HostFenvScope fenv;  // as in Attach()
      std::lock_guard<std::mutex> lock(g_attached_mutex);
      auto found = g_attached.find(tid_);
      if (found != g_attached.end() && found->second == this) g_attached.erase(found);
    }
    if (thread_ != nullptr) {
      {
        std::lock_guard<std::mutex> lock(g_envs_mutex);  // not while being sampled
        std::erase(g_envs, this);
      }
      CloseHandle(thread_);
      thread_ = nullptr;
    }
    {
      std::lock_guard<std::mutex> lock(g_tls_mutex);
      std::erase_if(g_tls_blocks, [this](const TlsBlock& block) { return block.base == tls_block_; });
    }
    if (t_env_raw == this) {
      t_env_raw = nullptr;
      t_counters = nullptr;
    }
    for (auto& jit : jits_) jit->ClearExclusiveState();
    for (size_t id : ids_) Monitor().ClearProcessor(id);
  }

  // In a forked child (ForkChild): the same Env goes on with the child's
  // thread, which has another id; the profiler's handle was the parent's.
  void AfterFork() {
    tid_ = GetCurrentThreadId();
    if (thread_ != nullptr) CloseHandle(thread_);
    thread_ = nullptr;
  }
  const uint8_t* tls_block() const { return tls_block_; }

  // Whether another thread may reuse this Env: not if its thread left in the
  // middle of guest code (a Jit still marked running).
  bool Reusable() const { return depth_ == 0; }

  // The guest stacks of every Env (their reservation bases), for a fault on
  // another thread's stack (CommitOtherStackOnFault). Lock-free: the
  // vectored exception handler reads it. A process with more Envs than slots
  // leaves the rest out (their stacks are then grown by their own thread only).
  static constexpr size_t kGuestStackSlots = 1024;
  static inline std::atomic<uintptr_t> guest_stacks_[kGuestStackSlots];

  static void PublishGuestStack(uintptr_t base) {
    for (std::atomic<uintptr_t>& slot : guest_stacks_) {
      uintptr_t expected = 0;
      if (slot.compare_exchange_strong(expected, base, std::memory_order_acq_rel)) return;
    }
  }

  static void UnpublishGuestStack(uintptr_t base) {
    for (std::atomic<uintptr_t>& slot : guest_stacks_) {
      uintptr_t expected = base;
      if (slot.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) return;
    }
  }

  // Commits the reserved pages of [low, high) read-write, run by run; pages
  // already committed keep their protection. `*fault_committed` is set when
  // `addr`'s page was among those committed.
  static bool CommitReservedStack(uintptr_t low, uintptr_t high, uintptr_t addr,
                                  bool* fault_committed) {
    for (uintptr_t p = low; p < high;) {
      MEMORY_BASIC_INFORMATION mbi;
      if (QueryMemory(reinterpret_cast<void*>(p), &mbi) == 0) return false;
      const uintptr_t end =
          std::min(high, reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);
      if (mbi.State == MEM_RESERVE) {
        if (VirtualAlloc(reinterpret_cast<void*>(p), end - p, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
          return false;
        }
        if (fault_committed != nullptr && addr >= p && addr < end) *fault_committed = true;
      }
      p = end;
    }
    return true;
  }

  // Nested Jits (re-entrant guest->host->guest callbacks) are dropped when
  // the Env is pooled: a parked Env keeps at most its primary Jit's code cache.
  void DropNestedJits() { DropJitsAbove(1); }
  // The primary Jit too (the next thread creates a fresh one).
  void DropPrimaryJit() { DropJitsAbove(0); }
  void DropJitsAbove(size_t keep) {
    while (jits_.size() > keep) {
      UnregisterJit(code_.back().get());
      code_.pop_back();
      jits_.pop_back();
      code_generations_.pop_back();
      code_epochs_.pop_back();
      ReleaseProcessorId(ids_.back());
      ids_.pop_back();
    }
  }

  // Commits the guest stack down to `addr` (rounded down to 64 KiB, not into
  // the guard region): the stack is reserved and committed as it grows. Only
  // pages still reserved are committed; a page the guest's mprotect already
  // committed (PROT_NONE, through the mman shim) keeps its protection.
  // `*fault_committed`: whether `addr`'s own page was reserved and is now
  // committed (so a fault there may be retried). Safe from normal execution
  // and from the vectored exception handler.
  bool EnsureStackCommitted(uintptr_t addr, bool* fault_committed = nullptr) {
    if (fault_committed != nullptr) *fault_committed = false;
    if (stack_base_ == nullptr) return false;
    const uintptr_t usable_low = reinterpret_cast<uintptr_t>(stack_base_) + kGuardSize;
    const uintptr_t top = reinterpret_cast<uintptr_t>(stack_base_) + kStackSize;
    if (addr < usable_low || addr >= top) return false;
    const uintptr_t aligned = addr & ~(kStackGrowGranularity - 1);
    const uintptr_t target = aligned < usable_low ? usable_low : aligned;
    uintptr_t cur = stack_committed_low_.load(std::memory_order_acquire);
    if (target >= cur) return true;
    if (!CommitReservedStack(target, cur, addr, fault_committed)) return false;
    while (target < cur &&
           !stack_committed_low_.compare_exchange_weak(cur, target, std::memory_order_release,
                                                       std::memory_order_acquire)) {
    }
    return true;
  }

  // The vectored exception handler: true only if `addr`'s page was reserved
  // guest stack and is now committed. A fault on a committed page (one the
  // guest protected, the guard) is not retried.
  bool CommitStackOnFault(uintptr_t addr) {
    bool fault_committed = false;
    return EnsureStackCommitted(addr, &fault_committed) && fault_committed;
  }

  // The vectored exception handler, for an address on another thread's guest
  // stack (a buffer one thread made with `sub sp` and handed to another
  // before touching it): commits that stack's reserved run from `addr` up.
  static bool CommitOtherStackOnFault(uintptr_t addr) {
    for (const std::atomic<uintptr_t>& slot : guest_stacks_) {
      const uintptr_t base = slot.load(std::memory_order_acquire);
      if (base == 0 || addr < base + kGuardSize || addr >= base + kStackSize) continue;
      MEMORY_BASIC_INFORMATION mbi;
      if (QueryMemory(reinterpret_cast<void*>(addr), &mbi) == 0 ||
          mbi.State != MEM_RESERVE || reinterpret_cast<uintptr_t>(mbi.AllocationBase) != base) {
        return false;
      }
      const uintptr_t low = std::max(addr & ~(kStackGrowGranularity - 1), base + kGuardSize);
      const uintptr_t high = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
      return VirtualAlloc(reinterpret_cast<void*>(low), high - low, MEM_COMMIT, PAGE_READWRITE) !=
             nullptr;
    }
    return false;
  }

  // Going into the pool: the stack's contents are dead, so its pages are
  // decommitted (out of the working set and the commit charge; the guard
  // region at its low end stays reserved). Detach() has also removed
  // this thread's TLS block from publication, and Attach() reconstructs its
  // TCB/module images, so those dead pages can be decommitted too. Addresses
  // remain intact, and so does a primary Jit's translated code unless it has
  // grown large (below). Unpark() recommits both allocations
  // before Attach(); false if the system cannot (the Env is then freed).
  void Park() {
    DropNestedJits();
    // The primary Jit's code cache (256 MiB of address space) is committed as
    // it fills and stays committed, even after dynarmic empties it. A parked
    // Env keeps it only while it holds about what the 32 MiB cache before
    // could: dynarmic emits roughly 48 bytes of x64 per A64 instruction (a
    // WebView renderer thread filled 32 MiB after about 700k instructions read
    // for translation), so above 640Ki instructions the Jit goes, and a pooled
    // Env commits no more code than before. A busy thread's large cache is
    // freed when the thread exits rather than kept for whichever thread comes next.
    constexpr uint64_t kParkedCodeWords = 640 * 1024;
    if (primary_code_words_ > kParkedCodeWords) DropPrimaryJit();
    if (stack_base_ != nullptr) {
      // All of it, not only down to stack_committed_low_: a page the guest's
      // mprotect committed below it (or another thread's fault) goes too, so
      // the next thread finds the stack as a fresh one.
      stack_committed_low_.store(reinterpret_cast<uintptr_t>(stack_base_) + kStackSize,
                                 std::memory_order_release);
      VirtualFree(stack_base_ + kGuardSize, kStackSize - kGuardSize, MEM_DECOMMIT);
    }
    if (tls_block_ != nullptr) VirtualFree(tls_block_, kTlsBlockSize, MEM_DECOMMIT);
  }
  bool Unpark() {
    if (stack_base_ == nullptr || tls_block_ == nullptr) return false;
    const uintptr_t top = reinterpret_cast<uintptr_t>(stack_base_ + kStackSize);
    const uintptr_t initial_low = top - kInitialStackCommit;
    if (VirtualAlloc(reinterpret_cast<void*>(initial_low), kInitialStackCommit, MEM_COMMIT,
                     PAGE_READWRITE) == nullptr) {
      return false;
    }
    stack_committed_low_.store(initial_low, std::memory_order_release);
    if (VirtualAlloc(tls_block_, kTlsBlockSize, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
      VirtualFree(reinterpret_cast<void*>(initial_low), kInitialStackCommit, MEM_DECOMMIT);
      stack_committed_low_.store(top, std::memory_order_release);
      return false;
    }
    return true;
  }

  // One Jit per nesting depth: dynarmic's Run() is not reentrant, so a
  // guest->host->guest chain (a host callback that is guest code — a qsort
  // comparator, a JNI call back into a guest native) runs the inner guest on
  // the next Jit. They share the thread's TLS pointer and guest stack.
  A64::Jit* JitAt(size_t depth) {
    while (jits_.size() <= depth) {
      A64::UserConfig conf;
      conf.callbacks = this;
      conf.tpidr_el0 = &tls_pointer_;
      conf.tpidrro_el0 = &tls_pointer_;
      const size_t id = AcquireProcessorId();
      ids_.push_back(id);
      conf.processor_id = id;
      conf.global_monitor = &Monitor();
      // Exclusives stay callbacks (the default): the monitor's inline form
      // would scan all kMaxProcessors slots, not the ids in use.
      conf.fastmem_exclusive_access = false;
      conf.enable_cycle_counting = false;
      // ISB applies the IC IVAU lines this thread collected (FlushIcache).
      conf.hook_isb = true;
      icache_line_ = uint64_t{4} << (conf.ctr_el0 & 0xF);  // CTR_EL0.IminLine, log2 words
      conf.optimizations = Dynarmic::all_safe_optimizations;
      if (ProfilePreciseEnabled()) {
        conf.optimizations &= ~(Dynarmic::OptimizationFlag::BlockLinking |
                                Dynarmic::OptimizationFlag::ReturnStackBuffer |
                                Dynarmic::OptimizationFlag::FastDispatch);
      }
      conf.unsafe_optimizations = false;
      conf.wall_clock_cntpct = true;
      conf.cntfrq_el0 = GuestCounterFrequency(QpcFrequency());
      // Fastmem: the guest shares the host address space, so a guest access
      // is generated inline as a host access at [0 + vaddr] (all 64 bits),
      // not a callback. A fault there is a guest fault (the vectored handler
      // reports it). Exclusive accesses still go through the callbacks (the
      // CAS above). GESHER_ARM64_FASTMEM=0 turns it off.
      if (FastmemEnabled()) {
        conf.fastmem_pointer = uintptr_t{0};
        conf.fastmem_address_space_bits = 64;
        conf.silently_mirror_fastmem = false;
        conf.recompile_on_fastmem_failure = false;
      }
      // The outermost Jit runs almost all guest code; nested ones are short.
      // The cache is reserved address space, committed as it fills (the
      // dynarmic memory patch), so the size only bounds a thread's working
      // set. When it fills, dynarmic drops the whole cache and the thread
      // translates its hot code again: a WebView renderer thread runs over
      // 200k distinct blocks (#687), which 32 MiB emptied every few seconds.
      conf.code_cache_size = (jits_.empty() ? size_t{256} : size_t{8}) * 1024 * 1024;
      if (jits_.empty()) primary_code_words_ = 0;
      jits_.push_back(std::make_unique<A64::Jit>(conf));
      code_generations_.push_back(g_code_generation.load(std::memory_order_acquire));
      code_.push_back(std::make_unique<JitCode>(jits_.back().get(), &counters_));
      RegisterJit(code_.back().get());
      code_epochs_.push_back(ExternalEpoch());
    }
    return jits_[depth].get();
  }
  A64::Jit* CurrentJit() { return depth_ > 0 ? jits_[depth_ - 1].get() : nullptr; }
  uint32_t Fpcr() {
    A64::Jit* jit = CurrentJit();
    return jit != nullptr ? jit->GetFpcr() : fpcr_;
  }
  void SetFpcr(uint32_t value) {
    A64::Jit* jit = CurrentJit();
    if (jit != nullptr) jit->SetFpcr(value);
    else fpcr_ = value;
  }
  uint32_t Fpsr() {
    A64::Jit* jit = CurrentJit();
    return jit != nullptr ? jit->GetFpsr() : fpsr_;
  }
  void SetFpsr(uint32_t value) {
    A64::Jit* jit = CurrentJit();
    if (jit != nullptr) jit->SetFpsr(value);
    else fpsr_ = value;
  }

  std::optional<std::uint32_t> MemoryReadCode(uint64_t a) override {
    if (!InGuestCode(a)) return std::nullopt;
    // Before the read: an invalidation of this page from now on reaches the Jit.
    code_[depth_ - 1]->MarkTranslated(static_cast<uintptr_t>(a) & ~uintptr_t{0xFFF});
    // Again, now that the page is recorded: a mapping call that took the page
    // out of the regions before this point may have broadcast its range
    // before the record existed, and would leave this translation behind.
    // One that removes it after this point finds the record.
    if (!InGuestCode(a)) return std::nullopt;
    counters_.code_reads.Bump();
    if (depth_ == 1) ++primary_code_words_;
    if (a != next_code_read_) counters_.code_runs.Bump();
    next_code_read_ = a + 4;
    uint32_t v;
    std::memcpy(&v, reinterpret_cast<void*>(a), 4);
    return v;
  }
  // With fastmem, only exclusive loads (LDXR/LDAXR/LDXP) come here.
  std::uint8_t MemoryRead8(uint64_t a) override { counters_.excl_reads.Bump(); return *reinterpret_cast<volatile uint8_t*>(a); }
  std::uint16_t MemoryRead16(uint64_t a) override { counters_.excl_reads.Bump(); uint16_t v; std::memcpy(&v, reinterpret_cast<void*>(a), 2); return v; }
  std::uint32_t MemoryRead32(uint64_t a) override { counters_.excl_reads.Bump(); uint32_t v; std::memcpy(&v, reinterpret_cast<void*>(a), 4); return v; }
  std::uint64_t MemoryRead64(uint64_t a) override { counters_.excl_reads.Bump(); uint64_t v; std::memcpy(&v, reinterpret_cast<void*>(a), 8); return v; }
  A64::Vector MemoryRead128(uint64_t a) override { counters_.excl_reads.Bump(); A64::Vector v; std::memcpy(&v, reinterpret_cast<void*>(a), 16); return v; }
  void MemoryWrite8(uint64_t a, std::uint8_t v) override { *reinterpret_cast<volatile uint8_t*>(a) = v; }
  void MemoryWrite16(uint64_t a, std::uint16_t v) override { std::memcpy(reinterpret_cast<void*>(a), &v, 2); }
  void MemoryWrite32(uint64_t a, std::uint32_t v) override { std::memcpy(reinterpret_cast<void*>(a), &v, 4); }
  void MemoryWrite64(uint64_t a, std::uint64_t v) override { std::memcpy(reinterpret_cast<void*>(a), &v, 8); }
  void MemoryWrite128(uint64_t a, A64::Vector v) override { std::memcpy(reinterpret_cast<void*>(a), &v, 16); }

  // Store-exclusive (STXR/STLXR/STXP): dynarmic's global monitor checks the
  // reservation and hands the store here with the value LDXR read; a host
  // compare-and-swap makes it atomic against every other thread. (The
  // defaults return false, which made every guest LL/SC loop spin forever.)
  // (These run under the monitor's lock; a store-exclusive the monitor refuses
  // never gets here: excl_reads - excl_writes counts those.)
  template <typename T>
  bool Cas(uint64_t a, T value, T expected) {
    counters_.excl_writes.Bump();
    bool ok = __atomic_compare_exchange_n(reinterpret_cast<T*>(a), &expected, value, false,
                                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    StoreExclusiveDone(ok, a);
    return ok;
  }
  void StoreExclusiveDone(bool ok, uint64_t a) {
    if (!ok) {
      counters_.excl_cas_failed.Bump();
    } else {
      StoreExclusiveEvent(a);  // it cleared other PEs' monitors: an event for WFE
    }
  }
  bool MemoryWriteExclusive8(uint64_t a, std::uint8_t v, std::uint8_t e) override { return Cas(a, v, e); }
  bool MemoryWriteExclusive16(uint64_t a, std::uint16_t v, std::uint16_t e) override { return Cas(a, v, e); }
  bool MemoryWriteExclusive32(uint64_t a, std::uint32_t v, std::uint32_t e) override { return Cas(a, v, e); }
  bool MemoryWriteExclusive64(uint64_t a, std::uint64_t v, std::uint64_t e) override { return Cas(a, v, e); }
  bool MemoryWriteExclusive128(uint64_t a, A64::Vector v, A64::Vector e) override {
    using U128 = unsigned __int128;
    counters_.excl_writes.Bump();
    U128 expected = (static_cast<U128>(e[1]) << 64) | e[0];
    U128 value = (static_cast<U128>(v[1]) << 64) | v[0];
    bool ok = __atomic_compare_exchange_n(reinterpret_cast<U128*>(a), &expected, value, false,
                                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);  // cmpxchg16b
    StoreExclusiveDone(ok, a);
    return ok;
  }

  // Linux arm64 EL0 CPU feature ID register emulation (arch/arm64/kernel/
  // cpufeature.c is_emulated/emulate_id_reg/emulate_sys_reg, and
  // Documentation/arch/arm64/cpu-feature-registers.rst): the kernel traps
  // MRS Xt, S3_0_C0_C<CRm>_<op2> for CRm 0 and 2..7 and returns each register's
  // user view; anything else stays SIGILL. The values describe the translated
  // CPU, consistent with AT_HWCAP (kGuestHwcap): hidden fields carry the
  // kernel's safe values and visible fields only what dynarmic executes.
  static bool UserIdRegister(uint32_t crm, uint32_t op2, uint64_t* value) {
    static_assert(kGuestHwcap == 0x8FB, "derive the ID registers from AT_HWCAP");
    *value = 0;
    if (crm == 0) {
      switch (op2) {
        // MIDR_EL1: there is no physical Arm core to report. 0 claims no
        // implementer (0x00 is reserved for software use), as /proc/cpuinfo
        // names none; REVIDR_EL1 is 0, as the kernel reports it.
        case 0: case 6: return true;
        case 5: *value = 0x80000000ull; return true;  // MPIDR_EL1: SYS_MPIDR_SAFE_VAL
        default: return false;
      }
    }
    if (crm == 1 || crm > 7) return false;
    if (crm == 4 && op2 == 0) *value = 0x11;  // ID_AA64PFR0: EL0, EL1 AArch64; FP, AdvSIMD
    if (crm == 5 && op2 == 0) *value = 0x6;   // ID_AA64DFR0: DebugVer safe value (ARMv8)
    // ID_AA64ISAR0: AES with PMULL (2), SHA1 (1), SHA2 (1), CRC32 (1); no LSE.
    if (crm == 6 && op2 == 0) *value = 0x11120;
    // ID_AA64MMFR0: TGran4 and TGran64 hidden at their safe value (not implemented).
    if (crm == 7 && op2 == 0) *value = 0xff000000ull;
    // Every other register (the AArch32 ID registers of CRm 2..3 included) has
    // no visible field the guest is offered: the kernel's user view is 0.
    return true;
  }

  bool EmulateUserMrs(uint64_t pc, uint32_t insn, A64::Jit* jit) {
    if ((insn & 0xfffff000u) != 0xd5380000u) return false;
    uint64_t value = 0;
    if (!UserIdRegister((insn >> 8) & 0xfu, (insn >> 5) & 0x7u, &value)) return false;
    const uint32_t rt = insn & 0x1fu;
    if (rt != 31) jit->SetRegister(rt, value);
    // dynarmic's Interpret terminal continues dispatch at the PC set here.
    jit->SetPC(pc + 4);
    return true;
  }

  // FEAT_LSE atomics (ARMv8.1): dynarmic's A64 decoder lists them commented
  // out, so they come here. AT_HWCAP does not offer HWCAP_ATOMICS, so code
  // that checks (outline atomics) keeps its LL/SC paths, which dynarmic
  // translates; this is for code built for ARMv8.1 or later that runs them
  // unconditionally (Appdome's loader in Clalit, #683). Each is one host
  // atomic operation; sequentially consistent covers every A/L ordering.
  // The exclusive monitor compares values (Cas above), so a store-exclusive
  // after one of these fails when the value changed, as after any other
  // thread's plain store (an A-B-A pair, or a write of the value already
  // there, leaves the reservation intact, which hardware would clear); a
  // store is an event for WFE waiters, as a store-exclusive is.
  template <typename T>
  static T LseRmw(uint64_t a, uint32_t op, uint64_t operand) {
    T* p = reinterpret_cast<T*>(a);
    const T v = static_cast<T>(operand);
    using S = std::make_signed_t<T>;
    switch (op) {
      case 0: return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);                   // LDADD
      case 1: return __atomic_fetch_and(p, static_cast<T>(~v), __ATOMIC_SEQ_CST);  // LDCLR
      case 2: return __atomic_fetch_xor(p, v, __ATOMIC_SEQ_CST);                   // LDEOR
      case 3: return __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);                    // LDSET
      case 8: return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);                  // SWP
      default: break;
    }
    T old = __atomic_load_n(p, __ATOMIC_SEQ_CST);
    for (;;) {
      T next;
      switch (op) {
        case 4: next = static_cast<S>(old) > static_cast<S>(v) ? old : v; break;  // LDSMAX
        case 5: next = static_cast<S>(old) < static_cast<S>(v) ? old : v; break;  // LDSMIN
        case 6: next = old > v ? old : v; break;                                  // LDUMAX
        default: next = old < v ? old : v; break;                                 // LDUMIN
      }
      if (__atomic_compare_exchange_n(p, &old, next, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        return old;
      }
    }
  }
  // CAS: the value read, whether or not it was replaced.
  template <typename T>
  static T LseCas(uint64_t a, uint64_t expected, uint64_t value) {
    T old = static_cast<T>(expected);
    __atomic_compare_exchange_n(reinterpret_cast<T*>(a), &old, static_cast<T>(value), false,
                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old;
  }

  // An access these instructions make must not cross a 16-byte boundary: Arm
  // raises an alignment fault for one that does even with FEAT_LSE2 (without
  // it, for any unaligned one), and Linux delivers SIGBUS BUS_ADRALN. On x86
  // the host atomic would instead be a split lock, and a misaligned
  // cmpxchg16b (CASP X) raises #GP, reported as a fault at address ~0.
  [[noreturn]] static void LseAlignmentFault(uint64_t a) {
    GuestCrash(kSigBus, 1, "BUS_ADRALN", a, "unaligned atomic access (LSE)");
  }

  bool EmulateLse(uint64_t pc, uint32_t insn, A64::Jit* jit) {
    const uint32_t rs = (insn >> 16) & 0x1fu, rn = (insn >> 5) & 0x1fu, rt = insn & 0x1fu;
    const uint32_t size = insn >> 30;
    auto x = [&](uint32_t r) -> uint64_t { return r == 31 ? 0 : jit->GetRegister(r); };  // XZR
    auto set = [&](uint32_t r, uint64_t value) {
      if (r != 31) jit->SetRegister(r, value);
    };
    const uint64_t a = rn == 31 ? jit->GetSP() : jit->GetRegister(rn);
    auto check_alignment = [&](uint64_t bytes) {
      if ((a & 15u) + bytes > 16) LseAlignmentFault(a);
    };
    if ((insn & 0x3f200c00u) == 0x38200000u) {
      // LD<op>, ST<op> (Rt = XZR), SWP and LDAPR: size 111 0 00 A R 1 Rs o3 opc 00 Rn Rt.
      const uint32_t o3 = (insn >> 15) & 1u, opc = (insn >> 12) & 7u;
      uint32_t op = opc;
      if (o3 != 0) {
        if (opc == 4 && rs == 31 && ((insn >> 22) & 3u) == 2u) {  // LDAPR (FEAT_LRCPC)
          check_alignment(uint64_t{1} << size);
          uint64_t value = 0;
          switch (size) {
            case 0: value = __atomic_load_n(reinterpret_cast<uint8_t*>(a), __ATOMIC_ACQUIRE); break;
            case 1: value = __atomic_load_n(reinterpret_cast<uint16_t*>(a), __ATOMIC_ACQUIRE); break;
            case 2: value = __atomic_load_n(reinterpret_cast<uint32_t*>(a), __ATOMIC_ACQUIRE); break;
            default: value = __atomic_load_n(reinterpret_cast<uint64_t*>(a), __ATOMIC_ACQUIRE); break;
          }
          set(rt, value);
          jit->SetPC(pc + 4);
          return true;
        }
        if (opc != 0) return false;
        op = 8;  // SWP
      }
      check_alignment(uint64_t{1} << size);
      uint64_t old = 0;
      switch (size) {
        case 0: old = LseRmw<uint8_t>(a, op, x(rs)); break;
        case 1: old = LseRmw<uint16_t>(a, op, x(rs)); break;
        case 2: old = LseRmw<uint32_t>(a, op, x(rs)); break;
        default: old = LseRmw<uint64_t>(a, op, x(rs)); break;
      }
      set(rt, old);
    } else if ((insn & 0x3fa07c00u) == 0x08a07c00u) {
      // CAS: size 001000 1 L 1 Rs o0 11111 Rn Rt; Rs gets the value read.
      check_alignment(uint64_t{1} << size);
      uint64_t old = 0;
      switch (size) {
        case 0: old = LseCas<uint8_t>(a, x(rs), x(rt)); break;
        case 1: old = LseCas<uint16_t>(a, x(rs), x(rt)); break;
        case 2: old = LseCas<uint32_t>(a, x(rs), x(rt)); break;
        default: old = LseCas<uint64_t>(a, x(rs), x(rt)); break;
      }
      set(rs, old);
    } else if ((insn & 0xbfa07c00u) == 0x08207c00u) {
      // CASP: 0 sz 001000 0 L 1 Rs o0 11111 Rn Rt; even register pairs, the
      // first one at the lower address. An odd register is UNDEFINED here.
      if ((rs & 1u) != 0 || (rt & 1u) != 0) return false;
      const bool pair64 = ((insn >> 30) & 1u) != 0;
      check_alignment(pair64 ? 16 : 8);
      if (pair64) {
        using U128 = unsigned __int128;
        U128 old = (static_cast<U128>(x(rs + 1)) << 64) | x(rs);
        const U128 value = (static_cast<U128>(x(rt + 1)) << 64) | x(rt);
        __atomic_compare_exchange_n(reinterpret_cast<U128*>(a), &old, value, false,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);  // cmpxchg16b
        set(rs, static_cast<uint64_t>(old));
        set(rs + 1, static_cast<uint64_t>(old >> 64));
      } else {
        uint64_t old = (x(rs + 1) << 32) | static_cast<uint32_t>(x(rs));
        const uint64_t value = (x(rt + 1) << 32) | static_cast<uint32_t>(x(rt));
        __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(a), &old, value, false,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        set(rs, static_cast<uint32_t>(old));
        set(rs + 1, old >> 32);
      }
    } else {
      return false;
    }
    StoreExclusiveEvent(a);
    jit->SetPC(pc + 4);
    return true;
  }

  // Advanced SIMD SQRSHL (vector, 32-bit lanes), absent from this
  // Dynarmic decoder. Read both operands before writing an aliased Vd.
  bool EmulateSqrshl32(uint64_t pc, uint32_t insn, A64::Jit* jit) {
    if ((insn & 0xbfe0fc00u) != 0x0ea05c00u) return false;
    const auto n = jit->GetVector((insn >> 5) & 31);
    const auto m = jit->GetVector((insn >> 16) & 31);
    int32_t inputs[4], shifts[4], outputs[4]{};
    std::memcpy(inputs, n.data(), sizeof(inputs));
    std::memcpy(shifts, m.data(), sizeof(shifts));
    bool saturated = false;
    const int lanes = (insn & (1u << 30)) ? 4 : 2;
    for (int i = 0; i < lanes; ++i) {
      const int shift = static_cast<int8_t>(shifts[i]);
      const int64_t value = inputs[i];
      if (shift < 0) {
        // Adding the rounding bit before an arithmetic right shift rounds
        // ties towards positive infinity, even for negative input.
        outputs[i] = shift <= -32 ? 0 : (value + (int64_t{1} << (-shift - 1))) >> -shift;
      } else {
        const int64_t wide = value * (int64_t{1} << std::min(shift, 32));
        const int64_t clamped = std::clamp<int64_t>(wide, INT32_MIN, INT32_MAX);
        saturated |= wide != clamped;
        outputs[i] = static_cast<int32_t>(clamped);
      }
    }
    A64::Vector result{};
    std::memcpy(result.data(), outputs, sizeof(outputs));
    jit->SetVector(insn & 31, result);
    if (saturated) jit->SetFpsr(jit->GetFpsr() | (1u << 27));  // sticky FPSR.QC
    jit->SetPC(pc + 4);
    return true;
  }

  void InterpreterFallback(uint64_t pc, size_t) override {
    uint32_t insn = 0;
    if (InGuestCode(pc)) {
      std::memcpy(&insn, reinterpret_cast<void*>(pc), 4);
      if (EmulateUserMrs(pc, insn, CurrentJit())) return;
      if (EmulateLse(pc, insn, CurrentJit())) return;
      if (EmulateSqrshl32(pc, insn, CurrentJit())) return;
    }
    char detail[112];
    std::snprintf(detail, sizeof(detail),
                  "instruction 0x%08x at 0x%llx is undefined or not supported by the translator",
                  insn, static_cast<unsigned long long>(pc));
    GuestCrash(kSigIll, 1, "ILL_ILLOPC", pc, detail);
  }

  // IC IVAU: the line (CTR_EL0's IminLine) joins this thread's pending range,
  // which every Jit drops at the next ISB (as __builtin___clear_cache ends),
  // or before a line that does not extend it, a hint or the next host call
  // or syscall. A range is applied once, not a Run exit for each line.
  // IC IALLU and IC IALLUIS are EL1 instructions, UNDEFINED at EL0: SIGILL.
  void InstructionCacheOperationRaised(A64::InstructionCacheOperation op, uint64_t va) override {
    if (op != A64::InstructionCacheOperation::InvalidateByVAToPoU) {
      pending_call_.undefined = true;
      CurrentJit()->HaltExecution(Dynarmic::HaltReason::UserDefined2);
      return;
    }
    const uintptr_t start = static_cast<uintptr_t>(va & ~(icache_line_ - 1));
    const uintptr_t end = start + icache_line_;
    if (icache_end_ != 0 && (end < icache_start_ || start > icache_end_)) FlushIcache();
    if (icache_end_ == 0) {
      icache_start_ = start;
      icache_end_ = end;
    } else {
      icache_start_ = std::min(icache_start_, start);
      icache_end_ = std::max(icache_end_, end);
    }
  }

  void InstructionSynchronizationBarrierRaised() override { FlushIcache(); }

  // The pending IC IVAU range goes to every Jit, this thread's too (one that
  // is running halts at the end of the current block and continues at its PC).
  void FlushIcache() {
    if (icache_end_ == 0) return;
    const uintptr_t start = icache_start_, end = icache_end_;
    icache_start_ = icache_end_ = 0;
    InvalidateEveryJit(start, end);
  }

  void CallSVC(std::uint32_t swi) override {
    A64::Jit* jit = CurrentJit();
    if (swi == kReturnSvc) {  // the guest returned to the host
      jit->HaltExecution();
      return;
    }
    if (swi == 0) {  // a raw Linux syscall in guest code: x8 = number
      pending_call_ = {nullptr, -1, true};
      jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
      return;
    }
    Trampoline trampoline{};
    if (swi - 1 < g_tramp_count.load(std::memory_order_acquire)) {
      trampoline = ReadTrampoline(swi - 1);
    }
    if (trampoline.host_fn == nullptr) {
      GuestCrash(kSigSys, 1, "SYS_SECCOMP", jit->GetPC() - 4, "SVC with an unknown number");
    }
    QueueHostCall(jit, trampoline);
  }

  void ExceptionRaised(uint64_t pc, A64::Exception ex) override {
    A64::Jit* jit = CurrentJit();
    switch (ex) {
      case A64::Exception::NoExecuteFault: {
        GuestMxcsrScope callback_fenv;
        // A guest branch to an address outside every guest code region. If
        // host code is there, it is a host function the guest got as a plain
        // pointer (dlsym, eglGetProcAddress, a table): call it as System V
        // and return to the guest's X30, as a bound trampoline would.
        if (HostExecutable(pc)) {
          QueueHostCall(jit, HostSignature(reinterpret_cast<void*>(pc)));
          jit->SetPC(jit->GetRegister(30));
          return;
        }
        GuestCrash(kSigSegv, pc < 0x10000 ? 1 : 2, pc < 0x10000 ? "SEGV_MAPERR" : "SEGV_ACCERR", pc,
                   "the guest jumped to an address with no code");
      }
      case A64::Exception::Breakpoint:
        GuestCrash(kSigTrap, 1, "TRAP_BRKPT", pc, "BRK (__builtin_trap)");
      // Hints: carry on at pc + 4 (see WFE / SEV above).
      case A64::Exception::WaitForInterrupt:
      case A64::Exception::WaitForEvent:
        counters_.hints.Bump();
        FlushIcache();
        WaitForEvent(pc);
        return;
      case A64::Exception::SendEvent:
        counters_.hints.Bump();
        event_ = true;  // SEV sets every PE's event register, this one's too
        SignalEvent();
        return;
      case A64::Exception::SendEventLocal:
        counters_.hints.Bump();
        event_ = true;
        return;
      case A64::Exception::Yield:
        counters_.hints.Bump();
        FlushIcache();
        YieldProcessor();
        return;
      default: {
        uint32_t insn = 0;
        if (InGuestCode(pc)) std::memcpy(&insn, reinterpret_cast<void*>(pc), 4);
        char detail[96];
        std::snprintf(detail, sizeof(detail), "undefined instruction 0x%08x (exception %d)", insn,
                      static_cast<int>(ex));
        GuestCrash(kSigIll, 1, "ILL_ILLOPC", pc, detail);
      }
    }
  }

  void AddTicks(std::uint64_t) override {}
  std::uint64_t GetTicksRemaining() override { return static_cast<uint64_t>(-1) / 2; }
  // MRS CNTPCT_EL0: a real, monotonic count at the advertised CNTFRQ_EL0.
  // Scale only when the host QPC frequency does not fit that 32-bit register.
  std::uint64_t GetCNTPCT() override {
    return GuestCounterValue(QpcNow(), QpcFrequency());
  }

  // WFE (see WFE / SEV above). Returns when there is an event, or after a
  // bounded poll or block: the guest re-checks its condition after every WFE,
  // as it must on hardware.
  void WaitForEvent(uint64_t pc) {
    const size_t id = ids_[depth_ > 0 ? depth_ - 1 : 0];
    auto event = [&](uint64_t reserved, uint64_t sevs) {
      return Monitor().GetProcessorReservation(id) != reserved ||
             g_sev_count.load(std::memory_order_seq_cst) != sevs;
    };
    const uint64_t sevs = g_sev_count.load(std::memory_order_seq_cst);
    const uint64_t reserved = Monitor().GetProcessorReservation(id);
    if (event_ || sevs != seen_sevs_ || reserved == kNoReservation) {
      event_ = false;
      seen_sevs_ = sevs;
      wait_pc_ = 0;  // the wait (if any) is over
      return;
    }
    const uint64_t now = QpcNow();
    // A new wait: another WFE, or this one after a gap (the guest did more).
    if (pc != wait_pc_ || now - last_wfe_ > QpcFrequency() / 500) {
      wait_pc_ = pc;
      wait_start_ = now;
    }
    last_wfe_ = now;
    if (now - wait_start_ < QpcFrequency() / 1000) {  // the first ~1 ms: poll
      for (int i = 0; i < 64; ++i) {
        if (event(reserved, sevs)) return;
        YieldProcessor();
      }
      SwitchToThread();
      return;
    }
    counters_.waits.Bump();
    WfeBucket& b = BucketFor(reserved);
    g_wfe_waiters.fetch_add(1, std::memory_order_seq_cst);
    b.waiters.fetch_add(1, std::memory_order_seq_cst);
    uint64_t compare = b.epoch.load(std::memory_order_seq_cst);
    if (!event(reserved, sevs)) WaitOnAddress(&b.epoch, &compare, sizeof(compare), 1);
    b.waiters.fetch_sub(1, std::memory_order_seq_cst);
    g_wfe_waiters.fetch_sub(1, std::memory_order_seq_cst);
    last_wfe_ = QpcNow();
  }

  // Runs guest `fn` on this thread with X0..X7 = gpr, V0..V7 = xmm and
  // `nstack` words of stack arguments, on the Jit for the current nesting
  // depth, below whatever guest frames are live. Returns X0; X1 and V0 are
  // kept for the caller.
  uint64_t Enter(const void* fn, const uint64_t gpr[8], const uint64_t xmm[8][2],
                 const uint64_t* stack_args, size_t nstack) {
    HostFenvScope host_fenv;
    A64::Jit* parent = CurrentJit();
    uint32_t fpcr = parent != nullptr ? parent->GetFpcr() : fpcr_;
    uint32_t fpsr = parent != nullptr ? parent->GetFpsr() : fpsr_;
    A64::Jit* jit = JitAt(depth_);
    jit->SetFpcr(fpcr);
    jit->SetFpsr(fpsr);
    uint64_t saved_stack_cur = stack_cur_;
    uint64_t sp = (stack_cur_ - 256 - nstack * 8) & ~uint64_t{15};
    if (sp > signal_low_ && sp <= signal_high_) {
      // A signal handler's frames on the application's alternate signal
      // stack (EnterSignalStack): its own memory, which it sized.
      if (sp - signal_low_ < 256) {
        GuestCrash(kSigSegv, 2, "SEGV_ACCERR", sp, "alternate signal stack exhausted");
      }
    } else if (stack_base_ == nullptr || sp < reinterpret_cast<uint64_t>(stack_base_) + 0x20000 ||
               (OnGuestStack(sp) && !EnsureStackCommitted(sp))) {
      GuestCrash(kSigSegv, 2, "SEGV_ACCERR", sp, "guest stack exhausted (nested callbacks)");
    }
    if (nstack != 0) std::memcpy(reinterpret_cast<void*>(sp), stack_args, nstack * 8);
    ++depth_;
    for (int i = 0; i < 8; ++i) {
      jit->SetRegister(i, gpr[i]);
      // All 128 bits: a binary128 long double or a vector argument is the
      // whole register in both ABIs; a float or double is its low part.
      jit->SetVector(i, A64::Vector{xmm[i][0], xmm[i][1]});
    }
    jit->SetRegister(29, 0);
    jit->SetRegister(30, g_return_stub);
    jit->SetSP(sp);
    jit->SetPC(reinterpret_cast<uint64_t>(fn));
    RunGuest(jit);
    uint64_t result = jit->GetRegister(0);
    last_x1_ = jit->GetRegister(1);
    last_v0_ = jit->GetVector(0);
    last_v1_ = jit->GetVector(1);
    fpcr_ = jit->GetFpcr();
    fpsr_ = jit->GetFpsr();
    --depth_;
    if (parent != nullptr) {
      parent->SetFpcr(fpcr_);
      parent->SetFpsr(fpsr_);
    }
    stack_cur_ = saved_stack_cur;
    return result;
  }

  // A guest program's _start (ApiRunProgram): SP = the Linux initial stack
  // block, copied to the top of this thread's guest stack.
  uint64_t EnterProgram(const void* entry, const uint64_t* block, size_t words) {
    HostFenvScope host_fenv;
    uint64_t sp = (stack_top_ - 64 - words * 8) & ~uint64_t{15};
    if (!EnsureStackCommitted(sp)) {
      GuestCrash(kSigSegv, 2, "SEGV_ACCERR", sp, "guest stack exhausted (program entry)");
    }
    std::memcpy(reinterpret_cast<void*>(sp), block, words * 8);
    stack_cur_ = sp;
    // Enter() places SP below stack_cur_; _start wants SP == the block.
    A64::Jit* jit = JitAt(depth_);
    jit->SetFpcr(fpcr_);
    jit->SetFpsr(fpsr_);
    ++depth_;
    for (int i = 0; i < 8; ++i) {
      jit->SetRegister(i, 0);
      jit->SetVector(i, A64::Vector{0, 0});
    }
    jit->SetRegister(29, 0);
    jit->SetRegister(30, g_return_stub);
    jit->SetSP(sp);
    jit->SetPC(reinterpret_cast<uint64_t>(entry));
    RunGuest(jit);
    fpcr_ = jit->GetFpcr();
    fpsr_ = jit->GetFpsr();
    --depth_;
    return jit->GetRegister(0);
  }

  // V0 and V1 as the last guest function entered on this thread left them:
  // its floating-point or vector result (V1 for the second of two doubles).
  const A64::Vector& last_v0() const { return last_v0_; }
  const A64::Vector& last_v1() const { return last_v1_; }
  uint64_t last_x1() const { return last_x1_; }
  bool OnGuestStack(uint64_t a) const {
    return stack_base_ != nullptr && a >= reinterpret_cast<uint64_t>(stack_base_) && a < stack_top_;
  }
  bool OnCommittedGuestStack(uint64_t a) const {
    if (stack_base_ == nullptr || stack_top_ < 16) return false;
    const uintptr_t low = stack_committed_low_.load(std::memory_order_acquire);
    return a >= low && a <= stack_top_ - 16;
  }
  bool InStackGuard(uint64_t a) const {
    return stack_base_ != nullptr && a >= reinterpret_cast<uint64_t>(stack_base_) &&
           a < reinterpret_cast<uint64_t>(stack_base_) + kGuardSize;
  }
  void* host_fn() const { return host_fn_; }
  uint64_t host_caller() const { return host_caller_; }

 private:
  struct PendingHostCall {
    void* fn = nullptr;
    int va_index = -1;
    bool syscall = false;
    int pointer_variadic_fixed = -1;
    bool undefined = false;  // IC IALLU(IS) at EL0
  };

  void QueueHostCall(A64::Jit* jit, const Trampoline& signature) {
    pending_call_ = {signature.host_fn, signature.va_list_index, false,
                     signature.pointer_variadic_fixed};
    jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
  }

  // A signal handler may siglongjmp out of the interrupted syscall. Its
  // nested Jit then executes the caller's continuation, all the way to the
  // common return stub. AAPCS64 restores the entry SP at that stub, so we
  // can identify the completed invocation without inspecting a jmp_buf.
  struct GuestEntry {
    uint64_t sp;
    bool completed = false;
    uint64_t x0 = 0, x1 = 0;
    A64::Vector v0{}, v1{};
  };
  std::vector<GuestEntry> entries_;

  void RunGuest(A64::Jit* jit) {
    const size_t index = depth_ - 1;
    if (entries_.size() <= index) entries_.resize(depth_);
    entries_[index] = GuestEntry{jit->GetSP()};
    RunGuestLoop(jit);
    // A nested entry can reallocate entries_. Only take references now.
    const GuestEntry& entry = entries_[index];
    if (entry.completed) {
      jit->SetRegister(0, entry.x0);
      jit->SetRegister(1, entry.x1);
      jit->SetVector(0, entry.v0);
      jit->SetVector(1, entry.v1);
      return;
    }
    if (jit->GetSP() == entry.sp || jit->GetPC() != g_return_stub + 4) return;
    for (size_t i = index; i > 0; --i) {
      if (entries_[i - 1].sp != jit->GetSP()) continue;
      for (size_t j = i - 1; j < index; ++j) {
        entries_[j] = GuestEntry{entries_[j].sp, true, jit->GetRegister(0), jit->GetRegister(1),
                                 jit->GetVector(0), jit->GetVector(1)};
      }
      break;
    }
  }

  void RunGuestLoop(A64::Jit* jit) {
    for (;;) {
      if (entries_[depth_ - 1].completed) return;
      // A host call can abort a nested load while this outer Jit is paused.
      // Nested Jit creation may grow the vector: keep no reference across Run.
      // The ptrace guard halts the Jit published here (kExternalWritesHalt)
      // after a tracer wrote memory. Publish it first (a full barrier), then
      // clear old halts (not a signal's, kSignalHalt, handled after Run), then
      // refresh: a write published before the refresh is seen by it, and one
      // published after it halts this Run.
      A64::Jit* saved_jit = running_jit_.exchange(jit, std::memory_order_seq_cst);
      jit->ClearHalt(Dynarmic::HaltReason::UserDefined1 | Dynarmic::HaltReason::UserDefined2 |
                     kExternalWritesHalt);
      RefreshCodeCache(code_[depth_ - 1].get(), &code_generations_[depth_ - 1],
                       &code_epochs_[depth_ - 1]);
      // Run drops the ranges posted so far before it dispatches.
      code_[depth_ - 1]->Dispatched();
      pending_call_ = {};
      int saved_running = t_guest_running;
      t_guest_running = 1;
      counters_.runs.Bump();
      // A signal queued while this thread was not running guest code: stop
      // at once. (Interrupt() sets the flag, then halts the running Jit.)
      if (signal_interrupt_.load(std::memory_order_seq_cst)) {
        jit->HaltExecution(kSignalHalt);
      }
      const Dynarmic::HaltReason halt = jit->Run();
      running_jit_.store(saved_jit, std::memory_order_relaxed);
      t_guest_running = saved_running;
      // Lines this thread invalidated without an ISB yet: before it leaves
      // guest code (the host function may wait for another guest thread).
      FlushIcache();
      // SVC saves its following PC; NoExecuteFault saves X30. Returning from
      // Run restores host MXCSR before executing arbitrary native host code.
      // A fresh dispatch then uses the actual (possibly changed) guest FPCR.
      // Taken before a signal handler runs: its nested guest code reuses
      // pending_call_, and the call this block queued must still be made.
      const PendingHostCall pending = pending_call_;
      if (pending.undefined) {
        // The SYS instruction is at PC - 4 (dynarmic set PC past it). Checked
        // before queued signals: the kernel takes a synchronous fault first.
        const uint64_t pc = jit->GetPC() - 4;
        uint32_t insn = 0;
        if (InGuestCode(pc)) std::memcpy(&insn, reinterpret_cast<void*>(pc), 4);
        char detail[112];
        std::snprintf(detail, sizeof(detail),
                      "undefined instruction 0x%08x (IC IALLU/IALLUIS: EL1 only, UNDEFINED at EL0)",
                      insn);
        GuestCrash(kSigIll, 1, "ILL_ILLOPC", pc, detail);
      }
      if (Dynarmic::Has(halt, kSignalHalt)) {
        jit->ClearHalt(kSignalHalt);
        if (signal_interrupt_.exchange(false, std::memory_order_seq_cst)) TakeSignals(jit);
        if (entries_[depth_ - 1].completed) return;
        pending_call_ = pending;
        // Stopped only for the signal: carry on with the guest code.
        if (halt == kSignalHalt && pending.fn == nullptr && !pending.syscall) continue;
      }
      if (pending.syscall) {
        HostFenvScope host_fenv;
        uint64_t args[6];
        for (int i = 0; i < 6; ++i) args[i] = jit->GetRegister(i);
        counters_.syscalls.Bump();
        last_syscall_.store(jit->GetRegister(8), std::memory_order_relaxed);
        const uint64_t nr = jit->GetRegister(8);
        // A raw SVC can synchronously invoke a guest handler, just like a
        // libc call. Place it below the interrupted frames, not at stack top.
        const uint64_t saved_stack_cur = stack_cur_;
        stack_cur_ = jit->GetSP();
        EnsureStackCommitted(stack_cur_);
        int64_t result = GuestRawSyscall(nr, args);
        stack_cur_ = saved_stack_cur;
        jit->SetRegister(0, static_cast<uint64_t>(result));
        // A fork-like clone's child starts on the stack it was given, if any.
        if (nr == 220 && result == 0 && args[1] != 0) jit->SetSP(args[1]);
      } else if (pending.fn != nullptr) {
        CallHost(jit, pending.fn, pending.va_index, pending.pointer_variadic_fixed);
      } else if (Dynarmic::Has(halt, Dynarmic::HaltReason::CacheInvalidation) &&
                 !Dynarmic::Has(halt, Dynarmic::HaltReason::UserDefined1)) {
        // Stopped only to drop translations an IC IVAU (of this thread or
        // another) invalidated (Run has dropped them): the guest carries on.
        continue;
      } else if (Dynarmic::Has(halt, kExternalWritesHalt) &&
                 !Dynarmic::Has(halt, Dynarmic::HaltReason::UserDefined1)) {
        continue;  // a tracer wrote memory: refresh, then run on
      } else {
        return;
      }
    }
  }

  // Runs this thread's pending signals where its guest code was stopped (at
  // a block boundary, every register in `jit`): as for a host call, a handler
  // runs below the guest's live frames, and its frame's machine context is
  // this state (gesher_arm64_guest_context).
  void TakeSignals(A64::Jit* jit) {
    DeliverSignalsFn deliver = DeliverSignals();
    if (deliver == nullptr) return;
    HostFenvScope host_fenv;
    uint64_t saved_stack_cur = stack_cur_;
    stack_cur_ = jit->GetSP();
    int saved_running = t_guest_running;
    t_guest_running = 0;
    deliver();
    t_guest_running = saved_running;
    stack_cur_ = saved_stack_cur;
  }

  static constexpr Dynarmic::HaltReason kSignalHalt = Dynarmic::HaltReason::UserDefined3;
  static constexpr size_t kStackSize = 8 << 20;
  static constexpr size_t kGuardSize = 0x10000;
  static constexpr size_t kInitialStackCommit = 0x20000;
  static constexpr size_t kStackGrowGranularity = 0x10000;

  void CallHost(A64::Jit* jit, void* fn, int va_index, int pointer_variadic_fixed) {
    HostFenvScope host_fenv;
    // AAPCS64 -> System V. X0..X5 are the first six System V integer
    // arguments; X6, X7 are System V arguments 7 and 8, which go on the stack;
    // further arguments are on the guest stack at SP. Preserve the generic
    // stack window for other signatures. Registered pointer-only variadic
    // calls instead pass the original banks and stack to their va_list form.
    uint64_t gpr[6], xmm[8][2];
    for (int i = 0; i < 6; ++i) gpr[i] = jit->GetRegister(i);
    for (int i = 0; i < 8; ++i) {
      const A64::Vector v = jit->GetVector(i);
      xmm[i][0] = v[0];
      xmm[i][1] = v[1];
    }
    uint64_t stack[2 + 14];
    uint64_t nstack = 0;
    uint64_t gsp = jit->GetSP();
    // Commit down to SP before calling host/kernel code (e.g. ReadFile/WSARecv
    // writing into an untouched guest stack buffer).
    EnsureStackCommitted(gsp);
    VaListStorage va;
    uint64_t pointer_gp[8];
    if (pointer_variadic_fixed >= 0) {
      const int fixed = pointer_variadic_fixed & kVariadicFixedMask;
      for (int i = 0; i < 8; ++i) pointer_gp[i] = jit->GetRegister(i);
      if ((pointer_variadic_fixed & kVariadicFpBank) != 0) {
        VariadicVaList(pointer_gp, xmm, reinterpret_cast<void*>(gsp), fixed, &va);
      } else {
        PointerVaList(pointer_gp, reinterpret_cast<void*>(gsp), fixed, &va);
      }
      gpr[fixed] = reinterpret_cast<uint64_t>(&va.tag);
    } else {
      stack[0] = jit->GetRegister(6);
      stack[1] = jit->GetRegister(7);
      std::memcpy(&stack[2], reinterpret_cast<void*>(gsp), 14 * 8);
      nstack = 16;
    }
    if (pointer_variadic_fixed < 0 && va_index >= 0 && va_index < 8) {
      uint64_t& slot = va_index < 6 ? gpr[va_index] : stack[va_index - 6];
      if (slot != 0) {
        char trace[2] = {};
        if (GetEnvironmentVariableA("GESHER_ARM64_VARARGS_TRACE", trace, sizeof(trace)) != 0 &&
            trace[0] == '1') {
          const auto* a = reinterpret_cast<const Aapcs64VaList*>(slot);
          const int remaining_gp = a->gr_offs < 0 ? -a->gr_offs / 8 : 0;
          const int remaining_fp = a->vr_offs < 0 ? -a->vr_offs / 16 : 0;
          const auto source = reinterpret_cast<uint64_t>(a->stack);
          const uint64_t bytes = 0;  // Conversion now reads metadata only.
          std::fprintf(stderr,
                       "ARM_VARARGS_BOUNDS sp=%llx stack=%llx top=%llx base=%llx "
                       "gp=%d fp=%d eager_bytes=%llu eager_end=%llx\n",
                       static_cast<unsigned long long>(gsp),
                       static_cast<unsigned long long>(source),
                       static_cast<unsigned long long>(stack_top_),
                       static_cast<unsigned long long>(reinterpret_cast<uint64_t>(stack_base_)),
                       remaining_gp, remaining_fp, static_cast<unsigned long long>(bytes),
                       static_cast<unsigned long long>(source + bytes));
          std::fflush(stderr);
        }
        ConvertVaList(reinterpret_cast<const Aapcs64VaList*>(slot), &va);
        slot = reinterpret_cast<uint64_t>(&va.tag);
      }
    }
    HostCall call{fn, gpr, &xmm[0][0], stack, nstack, 0, 0, 0, {0, 0}};
    // A host->guest call made by this host function runs below the guest's
    // live frames.
    uint64_t saved_stack_cur = stack_cur_;
    stack_cur_ = gsp;
    // Guest code calling the host from off the alternate signal stack it was
    // entered on has left that handler by siglongjmp.
    if (signal_high_ != 0 && !(gsp > signal_low_ && gsp <= signal_high_)) {
      signal_low_ = signal_high_ = 0;
    }
    // For fault reports: which host function the guest is in, called from where.
    void* saved_host_fn = host_fn_;
    uint64_t saved_host_caller = host_caller_;
    host_fn_ = fn;
    host_caller_ = jit->GetRegister(30);
    counters_.host_calls.Bump();
    void* saved_sampled_fn = sampled_host_fn_.exchange(fn, std::memory_order_relaxed);
    int saved_running = t_guest_running;
    t_guest_running = 0;
    uint64_t rax = gesher_call_host_sysv(&call);
    t_guest_running = saved_running;
    sampled_host_fn_.store(saved_sampled_fn, std::memory_order_relaxed);
    host_fn_ = saved_host_fn;
    host_caller_ = saved_host_caller;
    stack_cur_ = saved_stack_cur;
    jit->SetRegister(0, rax);
    jit->SetRegister(1, call.out_rdx);
    jit->SetVector(0, A64::Vector{call.out_xmm0, call.out_xmm0_hi});
    // System V returns two doubles (a complex double, a struct of two) in
    // xmm0 and xmm1, AAPCS64 in d0 and d1. V1 is a scratch register for any
    // other callee, as xmm1 is, so it takes xmm1 whatever the function is.
    jit->SetVector(1, A64::Vector{call.out_xmm1[0], call.out_xmm1[1]});
  }

  std::vector<std::unique_ptr<A64::Jit>> jits_;
  std::vector<uint64_t> code_generations_;  // one generation for each jits_ entry
  // jits_[i]'s translated pages and the ranges posted to it (registered).
  std::vector<std::unique_ptr<JitCode>> code_;
  uint64_t icache_line_ = 64;
  uintptr_t icache_start_ = 0, icache_end_ = 0;  // pending IC IVAU lines; end 0: none
  std::vector<int64_t> code_epochs_;        // the external writes each has seen
  PendingHostCall pending_call_;
  uint32_t fpcr_ = 0;
  uint32_t fpsr_ = 0;
  size_t depth_ = 0;
  uint8_t* tls_block_ = nullptr;
  uint64_t tls_pointer_ = 0;
  uint8_t* stack_base_ = nullptr;
  uint64_t stack_top_ = 0;
  uint64_t stack_cur_ = 0;
  // The alternate signal stack a guest handler runs on (EnterSignalStack);
  // both 0 when none.
  uint64_t signal_low_ = 0, signal_high_ = 0;
  std::atomic<uintptr_t> stack_committed_low_{0};
  A64::Vector last_v0_{0, 0};
  A64::Vector last_v1_{0, 0};
  uint64_t last_x1_ = 0;
  void* host_fn_ = nullptr;    // the host function of the innermost guest -> host call
  uint64_t host_caller_ = 0;   // its guest return address (X30)
  std::vector<size_t> ids_;    // jits_[i]'s exclusive monitor processor id
  bool used_before_ = false;   // a thread has had it (its TLS block is not fresh)
  bool event_ = false;         // the WFE event register (SEVL / SEV)
  uint64_t seen_sevs_ = 0;     // the SEV count this thread's last WFE consumed
  uint64_t wait_pc_ = 0;       // the WFE of the current wait, 0 if none
  uint64_t wait_start_ = 0;    // when that wait began (QPC)
  uint64_t last_wfe_ = 0;
  uint64_t next_code_read_ = 0;  // the word after the last MemoryReadCode (the profiler's runs)

 public:
  // For the profiler (another thread reads these while this one runs).
  ThreadCounters counters_;
  // A64 instructions read to translate them for the primary Jit since it was
  // created (Park() drops a primary Jit that has translated much).
  uint64_t primary_code_words_ = 0;
  std::atomic<A64::Jit*> running_jit_{nullptr};  // the Jit in Run(), if any
  std::atomic<bool> signal_interrupt_{false};    // a signal was queued for this thread

  // Another thread queued a signal for this one: its guest code stops at the
  // next block boundary (or before it next runs) and takes it.
  void Interrupt() {
    signal_interrupt_.store(true, std::memory_order_seq_cst);
    A64::Jit* jit = running_jit_.load(std::memory_order_seq_cst);
    if (jit != nullptr) jit->HaltExecution(kSignalHalt);
  }

  // Saves (restore = false) or restores the FPCR/FPSR of the guest code
  // GuestContext describes, around a signal handler: Enter() hands a nested
  // call's FP mode back to its caller, which sigreturn does not.
  bool GuestFp(bool restore, uint32_t* state) {
    A64::Jit* jit = CurrentJit();
    if (jit == nullptr || t_guest_running) return false;
    if (restore) {
      jit->SetFpcr(state[0]);
      jit->SetFpsr(state[1]);
      fpcr_ = state[0];
      fpsr_ = state[1];
    } else {
      state[0] = jit->GetFpcr();
      state[1] = jit->GetFpsr();
    }
    return true;
  }

  // The stack pointer of the guest code that called the host function this
  // thread is in (where a signal taken now interrupts it): false if none.
  bool GuestStackPointer(uint64_t* sp) const {
    if (depth_ == 0 || t_guest_running) return false;
    *sp = stack_cur_;
    return true;
  }

  // Around a guest signal handler with SA_ONSTACK (signal_bionic.cc): the
  // next guest code entered on this thread, and what it calls back into,
  // runs on the application's alternate stack [low, high); saved[3] keeps
  // what LeaveSignalStack puts back. A handler that leaves by siglongjmp
  // continues on its own frames below the entry, as for any callback.
  void EnterSignalStack(uint64_t low, uint64_t high, uint64_t saved[3]) {
    saved[0] = stack_cur_;
    saved[1] = signal_low_;
    saved[2] = signal_high_;
    signal_low_ = low;
    signal_high_ = high;
    stack_cur_ = high & ~uint64_t{15};
  }
  void LeaveSignalStack(const uint64_t saved[3]) {
    stack_cur_ = saved[0];
    signal_low_ = saved[1];
    signal_high_ = saved[2];
  }

  // The guest registers of the code running on this thread, or that called
  // the host function it is in: false if there is none.
  bool GuestContext(A64Sigcontext* sc) {
    A64::Jit* jit = CurrentJit();
    if (jit == nullptr || t_guest_running) return false;
    if (sc == nullptr) return true;
    sc->fault_address = 0;
    for (int r = 0; r < 31; ++r) sc->regs[r] = jit->GetRegister(r);
    sc->sp = jit->GetSP();
    sc->pc = jit->GetPC();
    sc->pstate = jit->GetPstate();
    A64FpsimdContext fp{0x46508001u, sizeof(A64FpsimdContext), jit->GetFpsr(), jit->GetFpcr(), {}};
    for (int v = 0; v < 32; ++v) {
      const A64::Vector vector = jit->GetVector(v);
      fp.vregs[2 * v] = vector[0];
      fp.vregs[2 * v + 1] = vector[1];
    }
    std::memcpy(sc->reserved, &fp, sizeof(fp));
    std::memset(sc->reserved + sizeof(fp), 0, 8);  // the terminating null record
    return true;
  }
  size_t running_slot_ = AddRunningSlot(&running_jit_);
  std::atomic<void*> sampled_host_fn_{nullptr};  // the host function called from guest code
  std::atomic<uint64_t> last_syscall_{~uint64_t{0}};
  HANDLE thread_ = nullptr;  // only while profiling
  Env* retired_next_ = nullptr;  // in g_retired_envs (ReleaseRetiredEnvs)
  DWORD tid_ = 0;
};

// Envs of exited threads, for new threads to reuse: their Jits keep the code
// they translated (thread pools run the same guest code thread after thread),
// their stacks and TLS blocks are allocated already. A few only: each holds
// a code cache's resident pages. GESHER_ARM64_ENV_POOL=<n> (0 disables).
std::mutex g_env_pool_mutex;
std::vector<Env*> g_env_pool;
std::atomic<uint64_t> g_envs_created{0}, g_envs_reused{0};  // for the profiler

size_t EnvPoolLimit() {
  static const size_t limit = [] {
    char v[8] = {};
    DWORD n = GetEnvironmentVariableA("GESHER_ARM64_ENV_POOL", v, sizeof(v));
    if (n == 0 || n >= sizeof(v)) return size_t{8};
    const int limit = std::atoi(v);
    return static_cast<size_t>(limit < 0 ? 0 : limit > 64 ? 64 : limit);
  }();
  return limit;
}

// Set while a guest fork holds every translator lock (TryForkPrepare until
// ForkParent/ForkChild), and so is cloning or about to.
std::atomic<bool> g_fork_holds_all{false};

// With g_env_pool_mutex held: detaches `env`, then pools it parked or frees
// it. While the pool lock is held no fork can hold every translator lock, so
// the locks Detach takes come free.
void ReleaseEnvLocked(Env* env) {
  env->Detach();
  if (env->Reusable() && g_env_pool.size() < EnvPoolLimit()) {
    env->Park();
    g_env_pool.push_back(env);
    return;
  }
  delete env;
}

void ReleaseEnv(Env* env) {
  std::lock_guard<std::mutex> lock(g_env_pool_mutex);
  ReleaseEnvLocked(env);
}

// A leaving thread's thread_local destructor runs under ntdll's loader lock,
// which a guest fork's clone waits for while it holds the translator's locks
// (ADR 0092). So it releases its Env at once unless a fork holds them all;
// then it only retires the Env here, without a lock, and the next thread that
// takes an Env (or the next fork) releases it.
std::atomic<Env*> g_retired_envs{nullptr};

void ReleaseRetiredEnvs() {
  Env* env = g_retired_envs.exchange(nullptr, std::memory_order_acq_rel);
  while (env != nullptr) {
    Env* next = env->retired_next_;
    ReleaseEnv(env);
    env = next;
  }
}

struct EnvRelease {
  void operator()(Env* env) const {
    if (t_env_raw == env) {
      t_env_raw = nullptr;
      t_counters = nullptr;
    }
    while (!g_env_pool_mutex.try_lock()) {
      if (g_fork_holds_all.load(std::memory_order_acquire)) {
        env->retired_next_ = g_retired_envs.load(std::memory_order_relaxed);
        while (!g_retired_envs.compare_exchange_weak(env->retired_next_, env, std::memory_order_release,
                                                     std::memory_order_relaxed)) {
        }
        return;
      }
      SwitchToThread();
    }
    ReleaseEnvLocked(env);
    g_env_pool_mutex.unlock();
  }
};
thread_local std::unique_ptr<Env, EnvRelease> t_env;

Env* ThreadEnv() {
  if (!t_env) {
    ReleaseRetiredEnvs();
    Env* env = nullptr;
    {
      std::lock_guard<std::mutex> lock(g_env_pool_mutex);
      if (!g_env_pool.empty()) {
        env = g_env_pool.back();
        g_env_pool.pop_back();
      }
    }
    if (env != nullptr && !env->Unpark()) {
      delete env;
      env = nullptr;
    }
    if (env == nullptr) {
      env = new Env();
      g_envs_created.fetch_add(1, std::memory_order_relaxed);
    } else {
      g_envs_reused.fetch_add(1, std::memory_order_relaxed);
    }
    env->Attach();
    t_env.reset(env);
    t_env_raw = env;
    t_counters = &env->counters_;
    if (ProfilePeriodMs() > 0) StartProfiler();
  }
  return t_env.get();
}

uint64_t EnterGuest(const void* fn, const uint64_t gpr[8], const uint64_t xmm[8][2],
                    const uint64_t* stack_args, size_t nstack) {
  return ThreadEnv()->Enter(fn, gpr, xmm, stack_args, nstack);
}

// --- host_entry stubs --------------------------------------------------------
std::mutex g_entry_mutex;
std::unordered_map<const void*, void*> g_entries;
uint8_t* g_entry_page = nullptr;
size_t g_entry_used = 0;
size_t g_entry_cap = 0;
constexpr size_t kEntryStub = 24;
std::vector<uint8_t*> g_free_entries;

void* MakeHostEntry(const void* fn) {
  std::lock_guard<std::mutex> lock(g_entry_mutex);
  auto it = g_entries.find(fn);
  if (it != g_entries.end()) return it->second;
  uint8_t* p;
  if (!g_free_entries.empty()) {
    p = g_free_entries.back();
    g_free_entries.pop_back();
  } else {
    if (g_entry_page == nullptr || g_entry_used + kEntryStub > g_entry_cap) {
      g_entry_cap = 0x10000;
      g_entry_page = static_cast<uint8_t*>(
          VirtualAlloc(nullptr, g_entry_cap, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
      g_entry_used = 0;
      if (g_entry_page == nullptr) return nullptr;
    }
    p = g_entry_page + g_entry_used;
    g_entry_used += kEntryStub;
  }
  uint64_t f = reinterpret_cast<uint64_t>(fn);
  uint64_t shim = reinterpret_cast<uint64_t>(&gesher_guest_entry_shim);
  p[0] = 0x49; p[1] = 0xBA;              // mov r10, imm64(fn)
  std::memcpy(p + 2, &f, 8);
  p[10] = 0x48; p[11] = 0xB8;            // mov rax, imm64(shim)
  std::memcpy(p + 12, &shim, 8);
  p[20] = 0xFF; p[21] = 0xE0;            // jmp rax
  p[22] = 0x90; p[23] = 0x90;
  FlushInstructionCache(GetCurrentProcess(), p, kEntryStub);
  g_entries[fn] = p;
  return p;
}

// --- acquire loads on read-only memory ---------------------------------------
// dynarmic emits a fastmem acquire load (LDAR, LDARB, LDARH, and the
// ordered 128-bit read) as a locked read-modify-write that leaves memory as it
// was: `lock xadd [m], r` with r zeroed, or `lock cmpxchg16b [m]` with
// rdx:rax = rcx:rbx = 0 (src/dynarmic/backend/x64/emit_x64_memory.h,
// EmitReadMemoryMov). patch-dynarmic-fpsr.py makes the loads below 128 bits
// plain x86 loads (already acquires on x86-TSO); the 128-bit one, and code a
// dynarmic without that patch emits, still come here, at the cost of an
// exception dispatch and VirtualQuery calls each (the profiler's "acquire
// loads completed"). A locked instruction always performs its write cycle, so
// on a page the guest may only read (Dart's write-protected VM isolate heap,
// .rodata, any PROT_READ mapping) the guest's load faults as a write, where
// the AArch64 load succeeds. CompleteOrderedLoad finishes such a load in the
// handler: it reads the value, puts it where the instruction would, and
// resumes after the instruction. Ordered stores are `xchg`, so the plain read
// done here keeps the acquire/RCsc ordering the guest asked for. (LDAPR is
// not decoded by dynarmic; EmulateLse performs it as a plain acquire load.)
enum class OrderedLoad {
  kNone,        // not one of dynarmic's ordered-load idioms
  kCompleted,   // done; resume after the instruction
  kUnreadable,  // an ordered load of memory the guest may not read either
};

DWORD64* GprOf(CONTEXT* c, unsigned index) {
  switch (index) {
    case 0: return &c->Rax;
    case 1: return &c->Rcx;
    case 2: return &c->Rdx;
    case 3: return &c->Rbx;
    case 4: return &c->Rsp;
    case 5: return &c->Rbp;
    case 6: return &c->Rsi;
    case 7: return &c->Rdi;
    case 8: return &c->R8;
    case 9: return &c->R9;
    case 10: return &c->R10;
    case 11: return &c->R11;
    case 12: return &c->R12;
    case 13: return &c->R13;
    case 14: return &c->R14;
    case 15: return &c->R15;
    default: return nullptr;
  }
}

// [addr, addr + size) is committed and readable (whatever its write access).
bool ReadableRange(uintptr_t addr, size_t size) {
  const uintptr_t end = addr + size;
  if (end < addr) return false;
  for (uintptr_t at = addr; at < end;) {
    MEMORY_BASIC_INFORMATION mbi;
    if (QueryMemory(reinterpret_cast<void*>(at), &mbi) == 0) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) != 0) return false;
    const DWORD p = mbi.Protect & 0xFF;
    if (p != PAGE_READONLY && p != PAGE_READWRITE && p != PAGE_WRITECOPY &&
        p != PAGE_EXECUTE_READ && p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY) {
      return false;
    }
    const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (next <= at) return false;
    at = next;
  }
  return true;
}

template <typename T>
T LoadAt(uintptr_t a) {
  if (a % sizeof(T) == 0) return __atomic_load_n(reinterpret_cast<const T*>(a), __ATOMIC_SEQ_CST);
  T v;
  std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof(T));
  return v;
}

// A write fault at `fault` (ExceptionInformation[1]) with context `c`.
OrderedLoad CompleteOrderedLoad(CONTEXT* c, uintptr_t fault) {
  // Only dynarmic's generated code (private executable memory): never an
  // instruction of this DLL or of any other image.
  MEMORY_BASIC_INFORMATION jit_code;
  if (QueryMemory(reinterpret_cast<void*>(c->Rip), &jit_code) == 0 ||
      jit_code.State != MEM_COMMIT || jit_code.Type != MEM_PRIVATE) {
    return OrderedLoad::kNone;
  }
  // Each byte is read only once the bytes before it say the instruction goes
  // on, so nothing past the faulting instruction is touched.
  const auto* ip = reinterpret_cast<const uint8_t*>(c->Rip);
  size_t n = 0;
  bool lock = false;
  bool opsize = false;
  for (; n < 4; ++n) {
    if (ip[n] == 0xF0) {
      lock = true;
    } else if (ip[n] == 0x66) {
      opsize = true;
    } else {
      break;
    }
  }
  if (!lock) return OrderedLoad::kNone;
  unsigned rex = 0;
  if ((ip[n] & 0xF0) == 0x40) rex = ip[n++];
  if (ip[n] != 0x0F) return OrderedLoad::kNone;
  const uint8_t opcode = ip[n + 1];
  if (opcode != 0xC0 && opcode != 0xC1 && opcode != 0xC7) return OrderedLoad::kNone;
  n += 2;
  const uint8_t modrm = ip[n++];
  const unsigned mod = modrm >> 6;
  const unsigned reg = ((modrm >> 3) & 7) | ((rex & 4) << 1);
  const unsigned rm = modrm & 7;
  if (mod == 3) return OrderedLoad::kNone;  // a register operand

  // The memory operand: [base + index * scale + disp] or [rip + disp32].
  uint64_t ea = 0;
  bool rip_relative = false;
  bool disp32 = mod == 2;
  if (rm == 4) {
    const uint8_t sib = ip[n++];
    const unsigned index = ((sib >> 3) & 7) | ((rex & 2) << 2);
    if (index != 4) ea += *GprOf(c, index) << (sib >> 6);
    if ((sib & 7) == 5 && mod == 0) {
      disp32 = true;  // no base
    } else {
      ea += *GprOf(c, (sib & 7) | ((rex & 1) << 3));
    }
  } else if (rm == 5 && mod == 0) {
    rip_relative = true;
    disp32 = true;
  } else {
    ea += *GprOf(c, rm | ((rex & 1) << 3));
  }
  if (mod == 1) {
    ea += static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(ip[n])));
    n += 1;
  } else if (disp32) {
    int32_t d;
    std::memcpy(&d, ip + n, 4);
    ea += static_cast<uint64_t>(static_cast<int64_t>(d));
    n += 4;
  }
  if (rip_relative) ea += c->Rip + n;

  // The instruction, its size, and that it would leave memory unchanged.
  size_t size;
  if (opcode == 0xC7) {  // cmpxchg16b m128: only /1 with REX.W
    if ((reg & 7) != 1 || (rex & 8) == 0 || opsize) return OrderedLoad::kNone;
    if (c->Rax != 0 || c->Rdx != 0 || c->Rbx != 0 || c->Rcx != 0) return OrderedLoad::kNone;
    size = 16;
  } else if (opcode == 0xC0) {  // xadd m8, r8
    size = 1;
  } else {  // xadd m16/32/64, r
    size = (rex & 8) != 0 ? 8 : opsize ? 2 : 4;
  }
  // xadd's register (an 8-bit one without REX: 4..7 are ah, ch, dh, bh).
  DWORD64* source = nullptr;
  unsigned shift = 0;
  if (opcode != 0xC7) {
    if (size == 1 && rex == 0 && reg >= 4) {
      source = GprOf(c, reg - 4);
      shift = 8;
    } else {
      source = GprOf(c, reg);
    }
    if (source == nullptr) return OrderedLoad::kNone;
    const uint64_t mask = size == 8 ? ~uint64_t{0} : ((uint64_t{1} << (size * 8)) - 1);
    if (((*source >> shift) & mask) != 0) return OrderedLoad::kNone;  // a real add
  }
  if (fault < ea || fault - ea >= size) return OrderedLoad::kNone;
  if (!ReadableRange(static_cast<uintptr_t>(ea), size)) return OrderedLoad::kUnreadable;

  const uintptr_t a = static_cast<uintptr_t>(ea);
  constexpr DWORD kCf = 0x1, kPf = 0x4, kAf = 0x10, kZf = 0x40, kSf = 0x80, kOf = 0x800;
  if (size == 16) {
    // cmpxchg16b: equal to rdx:rax (zero) leaves it and sets ZF; otherwise
    // rdx:rax gets the value and ZF is clear. Either way rdx:rax = memory.
    const uint64_t lo = LoadAt<uint64_t>(a);
    const uint64_t hi = LoadAt<uint64_t>(a + 8);
    c->Rax = lo;
    c->Rdx = hi;
    c->EFlags = (lo == 0 && hi == 0) ? (c->EFlags | kZf) : (c->EFlags & ~kZf);
  } else {
    // xadd with a zero register: the register gets the value; memory and
    // the flags are those of value + 0.
    uint64_t v;
    uint64_t sign;
    switch (size) {
      case 1: v = LoadAt<uint8_t>(a); sign = 0x80; break;
      case 2: v = LoadAt<uint16_t>(a); sign = 0x8000; break;
      case 4: v = LoadAt<uint32_t>(a); sign = 0x80000000u; break;
      default: v = LoadAt<uint64_t>(a); sign = uint64_t{1} << 63; break;
    }
    switch (size) {
      case 1:
        *source = (*source & ~(uint64_t{0xFF} << shift)) | (v << shift);
        break;
      case 2:
        *source = (*source & ~uint64_t{0xFFFF}) | v;
        break;
      default:  // a 32-bit result zero-extends, as on hardware
        *source = v;
        break;
    }
    DWORD flags = c->EFlags & ~(kCf | kPf | kAf | kZf | kSf | kOf);
    if (v == 0) flags |= kZf;
    if ((v & sign) != 0) flags |= kSf;
    if ((__builtin_popcount(static_cast<unsigned>(v & 0xFF)) & 1) == 0) flags |= kPf;
    c->EFlags = flags;
  }
  c->Rip += n;
  return OrderedLoad::kCompleted;
}

// The vectored exception handler, first in the chain.
//  - A host function called a guest function pointer directly (a qsort
//    comparator, a pthread start routine, a key destructor, any callback the
//    guest handed to a host API). Guest code pages are not executable, so the
//    call faults with DEP at the guest address, with the System V arguments
//    in place and the return address on the stack: resuming at the function's
//    host_entry stub makes it exactly a call of the stub.
//  - Any other fault while this thread runs guest code is the guest's: it is
//    reported Android-style and the process ends.
// `addr` for a report: guest object+offset (symbol+n), host module+offset, or raw.
void PrintWhere(const char* label, uint64_t addr) {
  const char* object = nullptr;
  const void* base = nullptr;
  const char* symbol = nullptr;
  const void* symbol_addr = nullptr;
  if (g_host != nullptr && g_host->describe != nullptr &&
      g_host->describe(reinterpret_cast<const void*>(addr), &object, &base, &symbol,
                       &symbol_addr)) {
    std::fprintf(stderr, "%s%s+0x%llx", label, object ? object : "?",
                 static_cast<unsigned long long>(addr - reinterpret_cast<uint64_t>(base)));
    if (symbol != nullptr) {
      std::fprintf(stderr, " (%s+%llu)", symbol,
                   static_cast<unsigned long long>(addr - reinterpret_cast<uint64_t>(symbol_addr)));
    }
    std::fprintf(stderr, "\n");
    return;
  }
  HMODULE module = nullptr;
  char name[MAX_PATH] = "?";
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCSTR>(addr), &module) &&
      GetModuleFileNameA(module, name, sizeof(name)) != 0) {
    const char* file = std::strrchr(name, '\\');
    std::fprintf(stderr, "%s%s+0x%llx\n", label, file != nullptr ? file + 1 : name,
                 static_cast<unsigned long long>(addr - reinterpret_cast<uint64_t>(module)));
  } else {
    std::fprintf(stderr, "%s0x%llx\n", label, static_cast<unsigned long long>(addr));
  }
}

// --- the profiler (GESHER_ARM64_PROFILE) ----------------------------------------
struct ProfileSlot {
  uint64_t key = 0;
  uint32_t count = 0;
};
template <size_t N>
void CountSample(std::array<ProfileSlot, N>& slots, uint64_t key) {
  ProfileSlot* least = &slots[0];
  for (ProfileSlot& s : slots) {
    if (s.count != 0 && s.key == key) {
      ++s.count;
      return;
    }
    if (s.count < least->count) least = &s;
  }
  // Space-saving: the least counted slot takes the new key.
  least->key = key;
  ++least->count;
}
template <size_t N>
void PrintTop(const char* what, std::array<ProfileSlot, N>& slots, uint32_t samples, size_t top) {
  std::array<ProfileSlot, N> sorted = slots;
  std::sort(sorted.begin(), sorted.end(),
            [](const ProfileSlot& a, const ProfileSlot& b) { return a.count > b.count; });
  for (size_t i = 0; i < top && i < N && sorted[i].count != 0; ++i) {
    char label[64];
    std::snprintf(label, sizeof(label), "      %3u%% %s ", sorted[i].count * 100 / samples, what);
    PrintWhere(label, sorted[i].key);
  }
}

// ReadCounters' order: the first eight are the guest's own operations, the
// rest the translator's work for it.
constexpr int kProfileCounters = 19;
struct ProfileState {
  DWORD tid = 0;               // the thread these numbers are about
  uint64_t user = 0;           // the thread's user time at the last tick (100 ns)
  uint64_t period_user = 0;    // ... at the start of the report period
  ULONGLONG busy_until = 0;    // sample on ticks until then (user time moved)
  uint64_t base[kProfileCounters] = {};  // the counters at the start of the period
  uint32_t samples = 0, in_guest = 0, in_host = 0;
  std::array<ProfileSlot, 16> pcs{};
  std::array<ProfileSlot, 8> host_fns{};
  std::array<ProfileSlot, 8> rips{};
};

void ReadCounters(Env* env, uint64_t out[kProfileCounters]) {
  const ThreadCounters& c = env->counters_;
  const Counter* all[] = {&c.host_calls,     &c.excl_reads,         &c.excl_writes,
                          &c.excl_cas_failed, &c.syscalls,           &c.hints,
                          &c.waits,          &c.runs,               &c.code_reads,
                          &c.code_runs,      &c.access_faults,      &c.ordered_faults,
                          &c.queries,        &c.region_lookups,     &c.protection_changes,
                          &c.invalidations_sent, &c.cache_clears};
  constexpr int kOwn = static_cast<int>(sizeof(all) / sizeof(all[0]));
  static_assert(kOwn + 2 == kProfileCounters);
  for (int i = 0; i < kOwn; ++i) out[i] = all[i]->Get();
  out[kOwn] = c.invalidations_received.Get();
  out[kOwn + 1] = c.invalidated_pages.Get();
}

uint64_t UserTime(HANDLE thread) {
  FILETIME c, e, k, u;
  if (!GetThreadTimes(thread, &c, &e, &k, &u)) return 0;
  return (static_cast<uint64_t>(u.dwHighDateTime) << 32) | u.dwLowDateTime;
}

DWORD WINAPI ProfilerThread(void*) {
  std::unordered_map<Env*, ProfileState> states;
  const ULONGLONG period = static_cast<ULONGLONG>(ProfilePeriodMs());
  ULONGLONG period_start = GetTickCount64();
  for (;;) {
    Sleep(10);
    const ULONGLONG now = GetTickCount64();
    const bool report = now - period_start >= period;
    std::unique_lock<std::mutex> lock(g_envs_mutex);  // an exiting thread waits in Detach
    for (auto it = states.begin(); it != states.end();) {
      if (std::find(g_envs.begin(), g_envs.end(), it->first) == g_envs.end()) {
        it = states.erase(it);
      } else {
        ++it;
      }
    }
    for (Env* env : g_envs) {
      if (env->thread_ == nullptr) continue;
      bool fresh = states.find(env) == states.end();
      ProfileState& st = states[env];  // allocate before suspending anything
      if (!fresh && st.tid != env->tid_) {  // a pooled Env, now another thread's
        st = ProfileState{};
        fresh = true;
      }
      st.tid = env->tid_;
      const uint64_t user = UserTime(env->thread_);
      if (fresh) {
        st.user = st.period_user = user;
        ReadCounters(env, st.base);
        continue;
      }
      if (user != st.user) st.busy_until = now + 50;  // times move in ~15 ms steps
      st.user = user;
      if (now > st.busy_until) continue;
      // No allocation, lock or I/O while the thread is suspended.
      if (SuspendThread(env->thread_) == static_cast<DWORD>(-1)) continue;
      CONTEXT ctx;
      ctx.ContextFlags = CONTEXT_CONTROL;
      const bool have_ctx = GetThreadContext(env->thread_, &ctx) != 0;
      A64::Jit* jit = env->running_jit_.load(std::memory_order_relaxed);
      const uint64_t pc = jit != nullptr ? jit->GetPC() : 0;
      void* host_fn = env->sampled_host_fn_.load(std::memory_order_relaxed);
      ResumeThread(env->thread_);
      ++st.samples;
      if (jit != nullptr) {
        ++st.in_guest;
        CountSample(st.pcs, pc);
      } else if (host_fn != nullptr) {
        ++st.in_host;
        CountSample(st.host_fns, reinterpret_cast<uint64_t>(host_fn));
      }
      if (have_ctx) CountSample(st.rips, ctx.Rip);
    }
    if (!report) continue;
    // Taken under the lock, printed after it: describing an address may wait
    // for the loader, whose holder may be a thread waiting for g_envs_mutex.
    struct Hot {
      DWORD tid;
      double cpu;
      uint64_t delta[kProfileCounters];
      uint64_t last_syscall;
      ProfileState st;
    };
    std::vector<Hot> hot;
    const double seconds = static_cast<double>(now - period_start) / 1000.0;
    period_start = now;
    const size_t threads = g_envs.size();
    for (Env* env : g_envs) {
      auto it = states.find(env);
      if (it == states.end()) continue;
      ProfileState& st = it->second;
      uint64_t c[kProfileCounters];
      ReadCounters(env, c);
      const double cpu = static_cast<double>(st.user - st.period_user) / 1e5 / seconds;  // %
      if (cpu >= 25.0 && st.samples != 0) {
        Hot h{env->tid_, cpu, {}, env->last_syscall_.load(std::memory_order_relaxed), st};
        for (int i = 0; i < kProfileCounters; ++i) h.delta[i] = c[i] - st.base[i];
        hot.push_back(h);
      }
      st.period_user = st.user;
      std::memcpy(st.base, c, sizeof(c));
      st.samples = st.in_guest = st.in_host = 0;
      st.pcs = {};
      st.host_fns = {};
      st.rips = {};
    }
    lock.unlock();
    size_t pooled;
    {
      std::lock_guard<std::mutex> pool_lock(g_env_pool_mutex);
      pooled = g_env_pool.size();
    }
    std::fprintf(stderr,
                 "gesher arm64 profile: %zu guest threads, %zu Jits; Envs created %llu, reused "
                 "%llu, pooled %zu\n",
                 threads, LiveProcessorIds(),
                 static_cast<unsigned long long>(g_envs_created.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_envs_reused.load(std::memory_order_relaxed)),
                 pooled);
    for (Hot& h : hot) {
      auto rate = [&](uint64_t n) {
        return static_cast<unsigned long long>(static_cast<double>(n) / seconds);
      };
      const uint64_t refused = h.delta[1] > h.delta[2] ? h.delta[1] - h.delta[2] : 0;
      std::fprintf(stderr,
                   "  tid %lu: cpu %.0f%%; per second: host calls %llu, raw syscalls %llu (last "
                   "%lld), exclusive loads %llu, stores %llu (CAS failed %llu, monitor refused "
                   "%llu), hints %llu, WFE waits %llu, Run() %llu; samples %u (guest %u, host "
                   "call %u)\n",
                   h.tid, h.cpu, rate(h.delta[0]), rate(h.delta[4]),
                   h.last_syscall == ~uint64_t{0} ? -1LL : static_cast<long long>(h.last_syscall),
                   rate(h.delta[1]), rate(h.delta[2]), rate(h.delta[3]), rate(refused),
                   rate(h.delta[5]), rate(h.delta[6]), rate(h.delta[7]), h.st.samples,
                   h.st.in_guest, h.st.in_host);
      // The translator's own work for this thread: translation, the vectored
      // handler, kernel queries and the code-cache maintenance it caused or got.
      std::fprintf(stderr,
                   "    translator per second: code words read %llu (in %llu runs), access "
                   "faults %llu (acquire loads completed %llu), VirtualQuery %llu, locked region "
                   "lookups %llu, code-record updates %llu, invalidations sent %llu, received "
                   "%llu (%llu pages), cache clears %llu\n",
                   rate(h.delta[8]), rate(h.delta[9]), rate(h.delta[10]), rate(h.delta[11]),
                   rate(h.delta[12]), rate(h.delta[13]), rate(h.delta[14]), rate(h.delta[15]),
                   rate(h.delta[17]), rate(h.delta[18]), rate(h.delta[16]));
      PrintTop("guest pc  ", h.st.pcs, h.st.samples, 6);
      PrintTop("host call ", h.st.host_fns, h.st.samples, 4);
      PrintTop("host rip  ", h.st.rips, h.st.samples, 4);
    }
    std::fflush(stderr);
  }
}

void StartProfiler() {
  static std::once_flag once;
  std::call_once(once, [] {
    HANDLE h = CreateThread(nullptr, 0, ProfilerThread, nullptr, 0, nullptr);
    if (h != nullptr) CloseHandle(h);
    std::fprintf(stderr, "gesher arm64: profiling guest threads every %d ms\n", ProfilePeriodMs());
    std::fflush(stderr);
  });
}

// The memory at an address no module or guest library claims: its region
// (VirtualQuery) and, where the translator can tell, what owns it. Only
// lock-free checks besides InGuestCode (which the vectored handler already
// uses): a fault while this thread holds another translator lock must not
// deadlock the note.
void PrintRegion(const char* label, uint64_t addr) {
  MEMORY_BASIC_INFORMATION mbi;
  if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) {
    std::fprintf(stderr, "%sVirtualQuery failed (%lu)\n", label, GetLastError());
    return;
  }
  const char* type = mbi.Type == MEM_IMAGE    ? "image"
                     : mbi.Type == MEM_MAPPED ? "mapped"
                     : mbi.Type == MEM_PRIVATE ? "private"
                                               : "none";
  const char* state = mbi.State == MEM_COMMIT    ? "commit"
                      : mbi.State == MEM_RESERVE ? "reserve"
                                                 : "free";
  std::fprintf(stderr,
               "%sregion 0x%llx+0x%llx, allocation 0x%llx, %s %s, protect 0x%lx (allocated 0x%lx)\n",
               label, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)),
               static_cast<unsigned long long>(mbi.RegionSize),
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mbi.AllocationBase)),
               state, type, mbi.Protect, mbi.AllocationProtect);
  if (mbi.State != MEM_COMMIT) return;
  const char* owner = nullptr;
  if (InGuestCode(addr)) {
    owner = "guest code or a guest trampoline page (the host never runs these)";
  } else if (mbi.Type == MEM_PRIVATE && mbi.AllocationProtect == PAGE_EXECUTE_READWRITE &&
             (mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) != 0 &&
             (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0) {
    // A host_entry stub (MakeHostEntry): 24-byte slots from the start of a
    // 64 KiB PAGE_EXECUTE_READWRITE allocation, each "mov r10, fn; mov rax,
    // gesher_guest_entry_shim; jmp rax".
    auto alloc = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
    auto region = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    uintptr_t start = alloc + (addr - alloc) / kEntryStub * kEntryStub;
    uint64_t shim = 0;
    // Read the slot only inside the committed region that holds `addr`.
    if (start + kEntryStub <= alloc + 0x10000 && start >= region &&
        start + kEntryStub <= region + mbi.RegionSize) {
      const auto* slot = reinterpret_cast<const uint8_t*>(start);
      if (slot[0] == 0x49 && slot[1] == 0xBA && slot[10] == 0x48 && slot[11] == 0xB8) {
        std::memcpy(&shim, slot + 12, 8);
      }
    }
    owner = shim == reinterpret_cast<uint64_t>(&gesher_guest_entry_shim)
                ? "a translator host_entry stub (a host call of a guest function)"
                : "anonymous executable memory: JIT code (the translator's code cache or ART's "
                  "JIT) or a stub";
  }
  if (owner != nullptr) std::fprintf(stderr, "%s%s\n", label, owner);
}

// Set while this thread writes a note: describe() or the CRT may fault in
// turn, and a nested fault must not write a note of its own (it would end
// without the host pc lines and use up the notes).
thread_local bool t_noting_host_fault = false;

// A fault in host code during a guest -> host call: ART's fatal-signal report
// that may follow has no registers or backtrace on Windows, so say where the
// guest was. A note only (ART may still handle the fault). The first 8 in the
// process: the limit is per process, not per thread, because a fault storm
// (a fault ART handles and the code retries) can come from any number of
// threads, and an app with dozens of threads would otherwise flood stderr;
// nested faults no longer count, so the first real faults are the ones noted.
void NoteHostCallFault(const EXCEPTION_RECORD* r, const CONTEXT* c) {
  static std::atomic<int> notes{0};
  const char* op = r->ExceptionInformation[0] == 0   ? "reading"
                   : r->ExceptionInformation[0] == 1 ? "writing"
                                                     : "executing";
  if (t_noting_host_fault) {
    std::fprintf(stderr,
                 "gesher arm64: tid %lu: (a further host fault %s 0x%llx at host pc 0x%llx while "
                 "describing the fault above)\n",
                 GetCurrentThreadId(), op, static_cast<unsigned long long>(r->ExceptionInformation[1]),
                 static_cast<unsigned long long>(c->Rip));
    return;
  }
  Env* env = t_env_raw;
  if (env == nullptr || env->host_fn() == nullptr || notes.fetch_add(1) >= 8) return;
  struct Noting {
    Noting() { t_noting_host_fault = true; }
    ~Noting() { t_noting_host_fault = false; }
  } noting;
  std::fprintf(stderr,
               "gesher arm64: tid %lu: host fault %s 0x%llx in a call from guest code, host pc "
               "0x%llx\n",
               GetCurrentThreadId(), op, static_cast<unsigned long long>(r->ExceptionInformation[1]),
               static_cast<unsigned long long>(c->Rip));
  // What needs no lookup first, so the note says where the fault was even
  // when a lookup below faults or blocks.
  HMODULE module = nullptr;
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCSTR>(c->Rip), &module)) {
    PrintRegion("    host pc        ", c->Rip);
  }
  std::fflush(stderr);
  PrintWhere("    host pc        ", c->Rip);
  PrintWhere("    host function  ", reinterpret_cast<uint64_t>(env->host_fn()));
  PrintWhere("    called from    ", env->host_caller());
  std::fflush(stderr);
}

LONG CALLBACK VectoredHandler(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD* r = info->ExceptionRecord;
  CONTEXT* c = info->ContextRecord;
  // The host itself running guest (AArch64) bytes: a guest page became
  // host-executable, so a host call of a guest pointer did not fault into its
  // host_entry stub. Whatever x86 those bytes decode to ends in a fault here.
  auto host_ran_guest_code = [&]() {
    if (t_guest_running || !InGuestCode(c->Rip)) return;
    char detail[160];
    std::snprintf(detail, sizeof(detail),
                  "the host executed guest code at 0x%llx (exception 0x%08lx): a guest page "
                  "is host-executable (guest mprotect/mmap with PROT_EXEC?)",
                  static_cast<unsigned long long>(c->Rip), r->ExceptionCode);
    PrintWhere("gesher arm64: host executed guest code at ", c->Rip);
    GuestCrash(kSigIll, 1, "ILL_ILLOPC", c->Rip, detail);
  };
  if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
    CountHere<&ThreadCounters::access_faults>();
    auto kind = r->ExceptionInformation[0];
    auto addr = static_cast<uintptr_t>(r->ExceptionInformation[1]);
    if (kind == 8 && addr == c->Rip && InGuestCode(addr)) {
      void* stub = MakeHostEntry(reinterpret_cast<void*>(addr));
      if (stub != nullptr) {
        c->Rip = reinterpret_cast<DWORD64>(stub);
        return EXCEPTION_CONTINUE_EXECUTION;
      }
    }
    // A guest stack grows as it is touched: its own thread's, or (a buffer
    // handed over before it was touched) another thread's.
    if (kind != 8 && ((t_env_raw != nullptr && t_env_raw->CommitStackOnFault(addr)) ||
                      ((t_env_raw == nullptr || !t_env_raw->OnGuestStack(addr)) &&
                       Env::CommitOtherStackOnFault(addr)))) {
      return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (!(kind == 8 && addr == c->Rip)) host_ran_guest_code();
    if (!t_guest_running && addr < 0x10000) NoteHostCallFault(r, c);
    if (t_guest_running) {
      const char* detail = kind == 1 ? "guest write" : kind == 8 ? "guest execute" : "guest read";
      if (kind == 1) {
        // An acquire load that faulted as a write (see CompleteOrderedLoad).
        // Before the region query below, which only the crash report needs.
        switch (CompleteOrderedLoad(c, addr)) {
          case OrderedLoad::kCompleted:
            CountHere<&ThreadCounters::ordered_faults>();
            return EXCEPTION_CONTINUE_EXECUTION;
          case OrderedLoad::kUnreadable:
            detail = "guest read";
            break;
          case OrderedLoad::kNone:
            break;
        }
      }
      bool mapped = false;
      MEMORY_BASIC_INFORMATION mbi;
      if (QueryMemory(reinterpret_cast<void*>(addr), &mbi) != 0) {
        mapped = mbi.State == MEM_COMMIT;
      }
      if (t_env_raw != nullptr && t_env_raw->InStackGuard(addr)) {
        mapped = true;
        detail = "guest stack overflow";
      } else if (!mapped && t_env_raw != nullptr && t_env_raw->OnGuestStack(addr)) {
        // Reserved stack the system could not commit (its commit limit).
        detail = "guest stack could not be committed";
      }
      GuestCrash(kSigSegv, mapped ? 2 : 1, mapped ? "SEGV_ACCERR" : "SEGV_MAPERR", addr, detail);
    }
    return EXCEPTION_CONTINUE_SEARCH;
  }
  if (r->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION ||
      r->ExceptionCode == EXCEPTION_PRIV_INSTRUCTION) {
    host_ran_guest_code();
  }
  if (t_guest_running) {
    switch (r->ExceptionCode) {
      case EXCEPTION_STACK_OVERFLOW:
        GuestCrash(kSigSegv, 2, "SEGV_ACCERR", 0, "host stack overflow in guest code");
      case EXCEPTION_ILLEGAL_INSTRUCTION:
      case EXCEPTION_PRIV_INSTRUCTION:
        GuestCrash(kSigIll, 1, "ILL_ILLOPC", 0, "illegal instruction in translated code");
      default:
        break;
    }
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

// --- the API table -----------------------------------------------------------
void ApiAddCode(const void* start, size_t size, const char* /*name*/) {
  ForgetGuestProtection(start, size);  // the loader's mapping, not the guest's
  AddRegion(reinterpret_cast<uintptr_t>(start), size);
  // The loader mapped this code now. Its address may be one that held other
  // guest code (a library loaded into address space the guest reserved, or
  // where an earlier mapping was): no Jit keeps a translation of that.
  uintptr_t first, end;
  if (PageRange(start, size, &first, &end)) InvalidateEveryJit(first, end);
}

void ApiRemoveCode(const void* mapping_base, size_t mapping_size) {
  const uintptr_t first = reinterpret_cast<uintptr_t>(mapping_base);
  if (mapping_size == 0 || first > UINTPTR_MAX - mapping_size) return;
  const uintptr_t end = first + mapping_size;
  ForgetGuestProtection(mapping_base, mapping_size);
  // A guest mprotect registration may span more than the aborted mapping.
  // Keep outside prefixes/suffixes without retaining a stale overlap.
  RemoveRegions(first, end);
  {
    std::lock_guard<std::mutex> lock(g_entry_mutex);
    for (auto entry = g_entries.begin(); entry != g_entries.end();) {
      const uintptr_t guest = reinterpret_cast<uintptr_t>(entry->first);
      if (guest >= first && guest < end) {
        auto* stub = static_cast<uint8_t*>(entry->second);
        std::memset(stub, 0xcc, kEntryStub);  // erase every embedded guest pointer
        FlushInstructionCache(GetCurrentProcess(), stub, kEntryStub);
        g_free_entries.push_back(stub);
        entry = g_entries.erase(entry);
      } else ++entry;
    }
  }
  g_code_generation.fetch_add(1, std::memory_order_release);
}

void ApiUnbindHostFunction(void* fn) {
  if (fn == nullptr) return;
  {
    std::lock_guard<std::mutex> lock(g_tramp_mutex);
    auto entry = g_tramp_by_fn.find(fn);
    if (entry == g_tramp_by_fn.end()) return;
    const size_t index = entry->second;
    uint32_t* code = g_tramps[index].ReadLocked().guest_code;
    g_tramps[index].Publish({nullptr, -1, -1, code});
    std::fill(code, code + kTrampWords, kBrk);
    g_tramp_by_fn.erase(entry);
    g_free_tramps.push_back(index);
  }
  {
    std::lock_guard<std::mutex> lock(g_va_mutex);
    g_va_functions.erase(fn);
  }
  {
    std::unique_lock<std::shared_mutex> lock(g_host_pages_mutex);
    g_host_pages.erase(reinterpret_cast<uintptr_t>(fn) & ~uintptr_t{0xfff});
    g_host_pages_epoch.fetch_add(1, std::memory_order_release);
  }
  // Live and pooled Jits may have translated the slot. Retire those copies
  // before their next dispatch, after all instruction writes are complete.
  g_code_generation.fetch_add(1, std::memory_order_release);
}

uint64_t ApiCall(const void* fn, const uint64_t* args, size_t nargs) {
  uint64_t gpr[8] = {0}, xmm[8][2] = {};
  for (size_t i = 0; i < nargs && i < 8; ++i) gpr[i] = args[i];
  return EnterGuest(fn, gpr, xmm, nullptr, 0);
}

void* ApiHostEntry(const void* fn) { return MakeHostEntry(fn); }

void* ApiGuestSymbol(const char* name) { return GuestSymbol(name); }

void ApiAddVaListFunction(const void* fn, int index) { AddVaListFunction(fn, index); }

// The static TLSDESC resolver (guest code): the descriptor's second word is
// the offset from the thread pointer. `ldr x0, [x0, #8]; ret` — it preserves
// every other register, as the TLSDESC calling convention requires.
void* g_tlsdesc_static = nullptr;
void* ApiTlsDescStatic(void) { return g_tlsdesc_static; }

int ApiIsGuestCode(const void* addr) {
  return InGuestCode(reinterpret_cast<uintptr_t>(addr)) ? 1 : 0;
}

uint64_t ApiRunProgram(const void* entry, const uint64_t* block, size_t words) {
  return ThreadEnv()->EnterProgram(entry, block, words);
}

gesher_arm64_api g_api = {
    GESHER_ARM64_API_VERSION,
    ApiAddCode,
    ApiCall,
    ApiHostEntry,
    ApiGuestSymbol,
    ApiAddVaListFunction,
    ApiTlsRegister,
    ApiTlsPublish,
    ApiTlsDescStatic,
    ApiIsGuestCode,
    ApiRunProgram,
    ApiRemoveCode,
    ApiTlsRollback,
    ApiUnbindHostFunction,
    ApiTlsPrepare,
    ApiTlsRetire,
};

}  // namespace

void SetExternalCodeWrites(const void* writes) {
  g_external_writes.store(static_cast<const ExternalWrites*>(writes), std::memory_order_release);
}

void GESHER_SYSV HaltForExternalWrites() {
  for (auto& slot : g_running_slots) {
    std::atomic<A64::Jit*>* running = slot.load(std::memory_order_acquire);
    if (running == nullptr) continue;
    if (A64::Jit* jit = running->load(std::memory_order_acquire)) {
      jit->HaltExecution(kExternalWritesHalt);
    }
  }
}

// --- fork (ADR 0092) ------------------------------------------------------------
// The bionic shim clones the process for a guest fork with gesher-base's
// fork set held (gesher/fork.h) and these hooks: every translator lock is
// held across the clone (only tried: when one is busy the shim releases
// everything and starts again), and the exclusive monitor's address locks last.
// No thread is then inside them, so the child's copies of the tables they
// guard are consistent.
namespace {
DWORD g_fork_thread = 0;  // the forking thread's id in the parent

bool TryLockMonitor() {
  return Monitor().TryLockAll();
}
void UnlockMonitor() {
  Monitor().UnlockAll();
}

template <typename Lock>
void Renew(Lock& lock) {
  new (&lock) Lock();
}

// Taken in this order; each only tried (the shim's fork set retries the
// whole round when one is busy, gesher/fork.h).
int g_fork_held = 0;  // how many of them the current round holds
template <typename Lock>
bool TryHold(Lock& lock) {
  if (!lock.try_lock()) return false;
  ++g_fork_held;
  return true;
}
// The live Jits' page records the current round holds (g_live_jits_mutex is
// held while they are, so the list does not change).
size_t g_fork_jits_held = 0;
bool TryHoldJits() {
  g_fork_jits_held = 0;
  for (JitCode* code : g_live_jits) {
    if (!code->TryLockForFork()) return false;
    ++g_fork_jits_held;
  }
  ++g_fork_held;
  return true;
}
void ReleaseHeld() {
  // Reverse order of TryForkPrepare.
  int n = g_fork_held;
  if (n > 13) UnlockMonitor();
  for (size_t i = g_fork_jits_held; i-- > 0;) g_live_jits[i]->UnlockForFork();
  g_fork_jits_held = 0;
  if (n > 11) g_live_jits_mutex.unlock();
  if (n > 10) g_clean_exec_mutex.unlock();
  if (n > 9) g_ids_mutex.unlock();
  if (n > 8) g_tls_mutex.unlock();
  if (n > 7) g_host_pages_mutex.unlock();
  if (n > 6) g_regions_mutex.unlock();
  if (n > 5) g_code_mutex.unlock();
  if (n > 4) g_tramp_mutex.unlock();
  if (n > 3) g_va_mutex.unlock();
  if (n > 2) g_entry_mutex.unlock();
  if (n > 1) g_envs_mutex.unlock();
  if (n > 0) g_env_pool_mutex.unlock();
  g_fork_held = 0;
}
}  // namespace

// Before a fork takes its locks: release what threads that left retired.
void ReleaseRetiredForFork() { ReleaseRetiredEnvs(); }

int GESHER_SYSV TryForkPrepare() {
  g_fork_thread = GetCurrentThreadId();
  g_fork_held = 0;
  const bool held = TryHold(g_env_pool_mutex) && TryHold(g_envs_mutex) && TryHold(g_entry_mutex) &&
                    TryHold(g_va_mutex) && TryHold(g_tramp_mutex) && TryHold(g_code_mutex) &&
                    TryHold(g_regions_mutex) && TryHold(g_host_pages_mutex) &&
                    TryHold(g_tls_mutex) && TryHold(g_ids_mutex) &&
                    // The guest pages' protection record and the live Jits
                    // with their page records (instruction-cache maintenance).
                    TryHold(g_clean_exec_mutex) && TryHold(g_live_jits_mutex) && TryHoldJits() &&
                    (TryLockMonitor() ? (++g_fork_held, true) : false);
  if (!held) ReleaseHeld();
  else g_fork_holds_all.store(true, std::memory_order_release);
  return held ? 1 : 0;
}

void GESHER_SYSV ForkParent() {
  g_fork_holds_all.store(false, std::memory_order_release);
  ReleaseHeld();
}

// The child has the forking thread only. Its Env (guest stack, TLS block,
// Jits and their code) goes on as it was; the other threads' guest TLS
// blocks and profiler entries are not the child's, and their exclusive
// reservations are gone (a store-exclusive of the child's that spans the
// fork fails and is retried, as after any clearing of the monitor). The
// locks are made anew: releasing one a parent's thread waits for would wake
// a thread the child does not have.
void GESHER_SYSV ForkChild() {
  Env* self = t_env_raw;
  const DWORD tid = GetCurrentThreadId();
  if (self != nullptr) self->AfterFork();
  std::erase_if(g_tls_blocks, [self](const TlsBlock& block) {
    return self == nullptr || block.base != self->tls_block();
  });
  for (TlsBlock& block : g_tls_blocks) block.owner_thread = tid;
  for (TlsImage& image : g_tls_images) {
    if (image.owner_thread == g_fork_thread) image.owner_thread = tid;
  }
  g_envs.clear();
  UnlockMonitor();
  Monitor().Clear();
  // Every live Jit's page record stays (the other threads' Jits are never
  // run again here, but an invalidation still reaches them harmlessly).
  for (JitCode* code : g_live_jits) code->RenewForChild();
  g_fork_jits_held = 0;
  Renew(g_live_jits_mutex);
  Renew(g_clean_exec_mutex);
  Renew(g_ids_mutex);
  Renew(g_tls_mutex);
  Renew(g_host_pages_mutex);
  Renew(g_regions_mutex);
  Renew(g_code_mutex);
  Renew(g_tramp_mutex);
  Renew(g_va_mutex);
  Renew(g_entry_mutex);
  Renew(g_envs_mutex);
  Renew(g_env_pool_mutex);
  g_fork_holds_all.store(false, std::memory_order_relaxed);
}

// The last few regions this thread matched, valid while g_regions_epoch
// stays: a region only grows (AddRegion coalesces) until one is removed or
// shortened, which advances the epoch. A few, not one: a thread translates
// code of several regions in turn (a library, a JIT buffer, the trampolines),
// and each miss is a lookup under g_regions_mutex, whose shared lock is a
// mutex every thread shares (libc++'s shared_mutex).
bool InGuestCode(uintptr_t addr) {
  constexpr size_t kCached = 4;
  static thread_local CodeRegion cached[kCached] = {};
  static thread_local size_t next_slot = 0;
  static thread_local uint64_t seen = 0;
  const uint64_t epoch = g_regions_epoch.load(std::memory_order_acquire);
  if (seen == epoch) {
    for (const CodeRegion& r : cached) {
      if (addr >= r.start && addr < r.end) return true;
    }
  }
  CountHere<&ThreadCounters::region_lookups>();
  std::shared_lock<std::shared_mutex> lock(g_regions_mutex);
  const uint64_t now = g_regions_epoch.load(std::memory_order_relaxed);
  if (seen != now) {
    for (CodeRegion& r : cached) r = {0, 0};
    seen = now;
  }
  for (const CodeRegion& r : g_regions) {
    if (addr >= r.start && addr < r.end) {
      cached[next_slot] = r;
      next_slot = (next_slot + 1) % kCached;
      return true;
    }
  }
  return false;
}

uint32_t GuestFpcr() { return ThreadEnv()->Fpcr(); }
void SetGuestFpcr(uint32_t value) { ThreadEnv()->SetFpcr(value); }
uint32_t GuestFpsr() { return ThreadEnv()->Fpsr(); }
void SetGuestFpsr(uint32_t value) { ThreadEnv()->SetFpsr(value); }

void AddVaListFunction(const void* fn, int index) {
  if (fn == nullptr) return;
  {
    std::lock_guard<std::mutex> lock(g_va_mutex);
    g_va_functions[fn] = index;
  }
  // A trampoline already bound to it picks the index up.
  std::lock_guard<std::mutex> lock(g_tramp_mutex);
  auto it = g_tramp_by_fn.find(const_cast<void*>(fn));
  if (it != g_tramp_by_fn.end()) {
    Trampoline signature = g_tramps[it->second].ReadLocked();
    signature.va_list_index = index;
    g_tramps[it->second].Publish(signature);
  }
}

void AddPointerVariadicFunction(const void* fn, void* va_fn, int fixed_arguments) {
  // The va_list must fit after the fixed arguments in the host GP registers.
  const int fixed = fixed_arguments & kVariadicFixedMask;
  if (fn == nullptr || va_fn == nullptr || fixed_arguments < 0 || fixed >= 6 ||
      (fixed_arguments & ~(kVariadicFixedMask | kVariadicFpBank)) != 0) {
    return;
  }
  Trampoline signature{va_fn, -1, fixed_arguments};
  {
    std::lock_guard<std::mutex> lock(g_va_mutex);
    g_pointer_variadic_functions[fn] = signature;
  }
  std::lock_guard<std::mutex> lock(g_tramp_mutex);
  auto it = g_tramp_by_fn.find(const_cast<void*>(fn));
  if (it != g_tramp_by_fn.end()) {
    signature.guest_code = g_tramps[it->second].ReadLocked().guest_code;
    g_tramps[it->second].Publish(signature);
  }
}

void AddVariadicFunction(const void* fn, void* va_fn, int fixed_arguments) {
  if (fixed_arguments < 0 || fixed_arguments > kVariadicFixedMask) return;
  AddPointerVariadicFunction(fn, va_fn, fixed_arguments | kVariadicFpBank);
}

void* BindHost(void* fn, int va_list_index) {
  if (fn == nullptr) return nullptr;
  Trampoline signature = HostSignature(fn, va_list_index);
  std::lock_guard<std::mutex> lock(g_tramp_mutex);
  auto it = g_tramp_by_fn.find(fn);
  if (it != g_tramp_by_fn.end()) return g_tramps[it->second].ReadLocked().guest_code;
  size_t index = g_free_tramps.empty() ? g_tramp_count.load(std::memory_order_relaxed)
                                      : g_free_tramps.back();
  if (index >= kMaxTramps) return nullptr;
  uint32_t* p = g_free_tramps.empty() ? AllocGuestCode(kTrampWords) : g_tramps[index].ReadLocked().guest_code;
  if (p == nullptr) return nullptr;
  if (!g_free_tramps.empty()) g_free_tramps.pop_back();
  signature.guest_code = p;
  g_tramps[index].Publish(signature);
  p[0] = Svc(static_cast<uint32_t>(index + 1));
  p[1] = kRet;
  for (size_t i = 2; i < kTrampWords; ++i) p[i] = kBrk;
  if (index == g_tramp_count.load(std::memory_order_relaxed)) {
    g_tramp_count.store(index + 1, std::memory_order_release);
  }
  g_tramp_by_fn[fn] = index;
  return p;
}

bool InTranslatorCode(const void* start, size_t size) {
  auto first = static_cast<const uint8_t*>(start);
  std::lock_guard<std::mutex> lock(g_code_mutex);
  for (uint8_t* page : g_code_pages) {
    if (first < page + kCodePage && first + size > page) return true;
  }
  return false;
}

void GuestProtectionChanged(const void* start, size_t size, bool exec, bool write, bool mapped) {
  CountHere<&ThreadCounters::protection_changes>();
  uintptr_t first, end;
  if (!PageRange(start, size, &first, &end)) return;
  std::vector<CodeRegion> stale;
  {
    std::lock_guard<std::mutex> lock(g_clean_exec_mutex);
    if (exec) {
      if (mapped) stale.push_back({first, end});
      else stale = UncleanParts(first, end);
    }
    if (exec && !write) InsertCleanExec(first, end);
    else EraseCleanExec(first, end);
  }
  if (stale.empty()) return;
  {
    // Only registered guest code can have been translated (MemoryReadCode).
    std::shared_lock<std::shared_mutex> lock(g_regions_mutex);
    std::erase_if(stale, [](const CodeRegion& part) {
      for (const CodeRegion& r : g_regions) {
        if (r.start < part.end && part.start < r.end) return false;
      }
      return true;
    });
  }
  for (const CodeRegion& r : stale) InvalidateEveryJit(r.start, r.end);
}

void ForgetGuestProtection(const void* start, size_t size) {
  uintptr_t first, end;
  if (!PageRange(start, size, &first, &end)) return;
  std::lock_guard<std::mutex> lock(g_clean_exec_mutex);
  EraseCleanExec(first, end);
}

void GuestCodeUnmapped(const void* start, size_t size) {
  CountHere<&ThreadCounters::protection_changes>();
  uintptr_t first, end;
  if (!PageRange(start, size, &first, &end)) return;
  {
    std::lock_guard<std::mutex> lock(g_clean_exec_mutex);
    EraseCleanExec(first, end);
  }
  {
    // Nearly every guest mapping (the allocator's) never held code: those
    // cost one shared pass over the regions and nothing else.
    std::shared_lock<std::shared_mutex> lock(g_regions_mutex);
    if (std::none_of(g_regions.begin(), g_regions.end(), [=](const CodeRegion& region) {
          return region.start < end && first < region.end;
        })) {
      return;
    }
  }
  // The translator's own pages (trampolines, guest-side helpers) are not the
  // guest's to unmap: they stay guest code, whatever the guest asked for.
  std::vector<CodeRegion> gone{{first, end}};
  {
    std::lock_guard<std::mutex> lock(g_code_mutex);
    for (const uint8_t* page : g_code_pages) {
      const uintptr_t own = reinterpret_cast<uintptr_t>(page), own_end = own + kCodePage;
      std::vector<CodeRegion> rest;
      for (const CodeRegion& part : gone) {
        if (part.end <= own || own_end <= part.start) {
          rest.push_back(part);
          continue;
        }
        if (part.start < own) rest.push_back({part.start, own});
        if (part.end > own_end) rest.push_back({own_end, part.end});
      }
      gone.swap(rest);
    }
  }
  // The regions first: from then on no Jit reads code there (MemoryReadCode),
  // so what the broadcast drops is not translated again from a dead mapping.
  for (const CodeRegion& part : gone) {
    if (RemoveRegions(part.start, part.end)) InvalidateEveryJit(part.start, part.end);
  }
}

void GuestMappingMoved(const void* from, size_t from_size, const void* to, size_t to_size,
                       bool source_unmapped) {
  uintptr_t from_first, from_end, to_first, to_end;
  const bool has_from = PageRange(from, from_size, &from_first, &from_end);
  if (!PageRange(to, to_size, &to_first, &to_end)) return;
  // A mapping keeps its protection when it moves: executable there,
  // executable here (one mapping, so its first page speaks for all of it).
  // An old size of 0 duplicates a shared mapping: nothing of the source
  // changes, and its first page still says what the copy is.
  const bool source_code =
      from != nullptr && InGuestCode(reinterpret_cast<uintptr_t>(from) & ~uintptr_t{0xFFF});
  bool clean_source = false;
  {
    std::lock_guard<std::mutex> lock(g_clean_exec_mutex);
    clean_source = has_from && UncleanParts(from_first, from_end).empty();
    if (has_from) EraseCleanExec(from_first, from_end);
    if (clean_source) InsertCleanExec(to_first, to_end);
    else EraseCleanExec(to_first, to_end);
  }
  std::vector<CodeRegion> stale;
  if (has_from) stale.push_back({from_first, from_end});
  stale.push_back({to_first, to_end});
  {
    std::shared_lock<std::shared_mutex> lock(g_regions_mutex);
    std::erase_if(stale, [](const CodeRegion& part) {
      for (const CodeRegion& r : g_regions) {
        if (r.start < part.end && part.start < r.end) return false;
      }
      return true;
    });
  }
  // The source is unmapped and the destination holds what the source did:
  // neither stays guest code because of what was mapped there before.
  if (has_from && source_unmapped) GuestCodeUnmapped(from, from_size);
  if (!source_code) GuestCodeUnmapped(to, to_size);
  for (const CodeRegion& r : stale) InvalidateEveryJit(r.start, r.end);
  // Code moved from executable pages stays guest code at its new address.
  if (source_code) AddGuestCode(to, to_size);
}

void AddGuestCode(const void* start, size_t size) {
  if (size == 0) return;
  uintptr_t first = reinterpret_cast<uintptr_t>(start) & ~uintptr_t{0xFFF};
  uintptr_t end = (reinterpret_cast<uintptr_t>(start) + size + 0xFFF) & ~uintptr_t{0xFFF};
  {
    std::shared_lock<std::shared_mutex> lock(g_regions_mutex);
    for (const CodeRegion& r : g_regions) {
      if (first >= r.start && end <= r.end) return;  // already guest code
    }
  }
  AddRegion(first, end - first);
}

void* EmitGuestCode(const uint32_t* insns, size_t count) {
  uint32_t* p = AllocGuestCode(count);
  if (p != nullptr) std::memcpy(p, insns, count * 4);
  return p;
}

// The calling thread's guest state, as a crash report prints it: the host
// function it is in (if it called out of guest code), the registers and an
// approximate backtrace.
void PrintGuestState() {
  Env* env = t_env_raw;
  if (env != nullptr && env->host_fn() != nullptr && !t_guest_running) {
    PrintWhere("    in host function ", reinterpret_cast<uint64_t>(env->host_fn()));
    PrintWhere("    called from guest ", env->host_caller());
  }
  A64::Jit* jit = env != nullptr ? env->CurrentJit() : nullptr;
  if (jit != nullptr) {
    // dynarmic keeps the PC per block, so `pc` is the start of the faulting
    // block (or the instruction itself for an undefined one).
    uint64_t frames[16];
    int n = 0;
    // The registers, as debuggerd prints them (as of the block's last sync).
    for (int r = 0; r < 30; r += 2) {
      std::fprintf(stderr, "    x%-2d %016llx  x%-2d %016llx\n", r,
                   static_cast<unsigned long long>(jit->GetRegister(r)), r + 1,
                   static_cast<unsigned long long>(jit->GetRegister(r + 1)));
    }
    std::fprintf(stderr, "    lr  %016llx  sp  %016llx  pc  %016llx\n",
                 static_cast<unsigned long long>(jit->GetRegister(30)),
                 static_cast<unsigned long long>(jit->GetSP()),
                 static_cast<unsigned long long>(jit->GetPC()));
    frames[n++] = jit->GetPC();
    frames[n++] = jit->GetRegister(30);
    uint64_t fp = jit->GetRegister(29);
    while (n < 16 && fp != 0 && (fp & 7) == 0 && env->OnCommittedGuestStack(fp)) {
      uint64_t next, lr;
      std::memcpy(&next, reinterpret_cast<void*>(fp), 8);
      std::memcpy(&lr, reinterpret_cast<void*>(fp + 8), 8);
      if (lr == 0) break;
      frames[n++] = lr;
      if (next <= fp) break;
      fp = next;
    }
    std::fprintf(stderr, "backtrace (guest, approximate):\n");
    for (int i = 0; i < n; ++i) {
      const char* object = nullptr;
      const void* base = nullptr;
      const char* symbol = nullptr;
      const void* symbol_addr = nullptr;
      if (g_host != nullptr && g_host->describe != nullptr &&
          g_host->describe(reinterpret_cast<const void*>(frames[i]), &object, &base, &symbol,
                           &symbol_addr)) {
        std::fprintf(stderr, "      #%02d pc %016llx  %s", i,
                     static_cast<unsigned long long>(frames[i] - reinterpret_cast<uint64_t>(base)),
                     object ? object : "?");
        if (symbol != nullptr) {
          std::fprintf(stderr, " (%s+%llu)", symbol,
                       static_cast<unsigned long long>(frames[i] -
                                                       reinterpret_cast<uint64_t>(symbol_addr)));
        }
        std::fprintf(stderr, "\n");
      } else {
        std::fprintf(stderr, "      #%02d pc %016llx  <unknown>\n", i,
                     static_cast<unsigned long long>(frames[i]));
      }
    }
  }
}

[[noreturn]] void GuestCrash(int signo, int code, const char* code_name, uint64_t fault_addr,
                             const char* detail) {
  static std::atomic<int> crashing{0};
  if (crashing.fetch_add(1) != 0) {
    // Another thread is already reporting; let it finish.
    Sleep(INFINITE);
  }
  const char* name = signo == kSigSegv ? "SIGSEGV"
                     : signo == kSigIll ? "SIGILL"
                     : signo == kSigTrap ? "SIGTRAP"
                     : signo == kSigBus ? "SIGBUS"
                     : signo == kSigSys ? "SIGSYS"
                                       : "SIGABRT";
  std::fprintf(stderr,
               "Fatal signal %d (%s), code %d (%s), fault addr 0x%llx in tid %lu (arm64 guest)\n",
               signo, name, code, code_name, static_cast<unsigned long long>(fault_addr),
               GetCurrentThreadId());
  std::fprintf(stderr, "    Cause: %s\n", detail);
  if (signo == kSigSegv) {
    // What is at the fault address: which allocation, and how it is protected.
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<void*>(fault_addr), &mbi, sizeof(mbi)) != 0) {
      std::fprintf(stderr,
                   "    memory: allocation %p (protect 0x%lx), region %p+0x%llx, state 0x%lx, "
                   "protect 0x%lx, type 0x%lx\n",
                   mbi.AllocationBase, mbi.AllocationProtect, mbi.BaseAddress,
                   static_cast<unsigned long long>(mbi.RegionSize), mbi.State, mbi.Protect,
                   mbi.Type);
    }
  }
  std::fflush(stderr);
  PrintGuestState();
  std::fflush(stderr);
  std::fflush(stdout);
  // A forked child's exit code for a death by a signal is the shim's
  // (gesher/fork.h); 128 + the signal elsewhere.
  TerminateProcess(GetCurrentProcess(),
                   g_signal_exit_code != nullptr ? g_signal_exit_code(signo) : 128 + static_cast<UINT>(signo));
  for (;;) Sleep(INFINITE);
}

}  // namespace gesher_arm64

using namespace gesher_arm64;

namespace {

// How many System V stack words (after the two that become X6, X7) a
// host_entry call copies to the guest stack. The stub does not know the
// callee's signature, so it copies a window large enough for any JNI native:
// a Java method has at most 255 parameter slots, so with JNIEnv* and the
// jclass/jobject at most 249 arguments are left after X0..X7 (and V0..V7).
// Flutter's FlutterJNI.nativeSetViewportMetrics(long, float, 15 x int,
// 3 x int[], 4 x int) alone has 17 AAPCS64 stack arguments: a window of 8
// gave the guest garbage (null) for its int[] arguments.
constexpr size_t kEntryStackWords = 256;

// The words of the System V caller's stack arguments that can be read at
// `stack`: kEntryStackWords, or fewer near the top of the thread's stack (the
// window must not run past it). The words beyond the real arguments are the
// caller's frames; the guest callee never reads them.
size_t EntryStackWords(const uint64_t* stack) {
  const auto s = reinterpret_cast<uintptr_t>(stack);
  const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
  uintptr_t end = 0;
  if (s >= reinterpret_cast<uintptr_t>(tib->StackLimit) &&
      s < reinterpret_cast<uintptr_t>(tib->StackBase)) {
    end = reinterpret_cast<uintptr_t>(tib->StackBase);
  } else {
    // Not the thread's Windows stack (a fiber, a private stack): the
    // committed readable region holding the arguments.
    MEMORY_BASIC_INFORMATION mbi;
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                PAGE_EXECUTE_WRITECOPY;
    if (QueryMemory(stack, &mbi) == sizeof(mbi) && mbi.State == MEM_COMMIT &&
        (mbi.Protect & kReadable) != 0 && (mbi.Protect & PAGE_GUARD) == 0) {
      end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    }
  }
  if (end <= s) return 0;
  size_t words = (end - s) / 8;
  return words < kEntryStackWords ? words : kEntryStackWords;
}

}  // namespace

// Called (Microsoft ABI) by gesher_guest_entry_shim with the guest function
// (from the host_entry stub's r10) and the System V call's arguments.
//
// System V passes integer arguments 1-6 and FP arguments 1-8 in registers and
// every further one on the stack in argument order, one 8-byte slot each;
// AAPCS64 on Linux/Android passes integer arguments 1-8 and FP arguments 1-8
// in registers and the rest the same way (8-byte slots, argument order; not
// Apple's packed layout). So System V stack words 0 and 1 are X6 and X7 (the
// shim's gpr[6..7]) and words 2.. are the guest's stack arguments 0.., as
// long as no FP argument overflows V7 before the 8th integer argument.
extern "C" uint64_t gesher_guest_entry_trampoline(const void* fn, EntryFrame* frame) {
  uint64_t r =
      EnterGuest(fn, frame->gpr, frame->xmm, frame->stack, EntryStackWords(frame->stack));
  frame->out_rdx = t_env->last_x1();
  // V0 whole (a binary128 long double, a vector) and V1: AAPCS64 returns two
  // doubles in d0 and d1, System V in xmm0 and xmm1 (a scratch register for
  // the caller of anything else).
  const A64::Vector& v0 = t_env->last_v0();
  const A64::Vector& v1 = t_env->last_v1();
  frame->out_xmm0[0] = v0[0];
  frame->out_xmm0[1] = v0[1];
  frame->out_xmm1[0] = v1[0];
  frame->out_xmm1[1] = v1[1];
  return r;
}

// A guest trampoline (guest code) that calls host function `fn`; the loader
// binds a guest import's GOT entry to this address.
extern "C" __declspec(dllexport) void* gesher_arm64_bind(void* fn) { return BindHost(fn); }

// For the host's abort report (signal_bionic.cc): the calling thread's guest
// state, if it is a guest thread.
extern "C" __declspec(dllexport) void gesher_arm64_print_guest_state() { PrintGuestState(); }

// For signal_bionic.cc's SA_SIGINFO frame of a guest handler: the kernel's
// arm64 struct sigcontext of the calling thread's guest code (`sc` may be
// nullptr to ask). 0 if no guest code is under way on this thread.
extern "C" __declspec(dllexport) int gesher_arm64_guest_context(void* sc) {
  Env* env = t_env_raw;
  return env != nullptr && env->GuestContext(static_cast<A64Sigcontext*>(sc)) ? 1 : 0;
}

// For signal_bionic.cc (sigaltstack's SS_ONSTACK, SA_ONSTACK delivery): the
// stack pointer of the guest code that called into the host on this thread.
// 0 if no guest code is under way on it.
extern "C" __declspec(dllexport) int gesher_arm64_guest_sp(uint64_t* sp) {
  Env* env = t_env_raw;
  return env != nullptr && env->GuestStackPointer(sp) ? 1 : 0;
}

// For signal_bionic.cc, around a guest SA_ONSTACK handler: enter (1) runs
// the next guest code entered on this thread on the alternate stack
// [low, high), saving the previous state in saved[3]; enter (0) restores it.
extern "C" __declspec(dllexport) int gesher_arm64_signal_stack(int enter, uint64_t low,
                                                               uint64_t high, uint64_t* saved) {
  if (enter != 0) {
    ThreadEnv()->EnterSignalStack(low, high, saved);
    return 1;
  }
  Env* env = t_env_raw;
  if (env == nullptr) return 0;
  env->LeaveSignalStack(saved);
  return 1;
}

// For signal_bionic.cc, around a guest signal handler: saves (restore = 0)
// or restores the FPCR/FPSR of the calling thread's interrupted guest code.
extern "C" __declspec(dllexport) int gesher_arm64_guest_fp(int restore, uint32_t* state) {
  Env* env = t_env_raw;
  return env != nullptr && env->GuestFp(restore != 0, state) ? 1 : 0;
}

// For signal_bionic.cc: a signal was queued for thread `tid`; if it runs
// guest code, that code stops at its next block boundary and takes it.
extern "C" __declspec(dllexport) int gesher_arm64_interrupt_thread(uint32_t tid) {
  std::lock_guard<std::mutex> lock(g_attached_mutex);
  auto found = g_attached.find(static_cast<DWORD>(tid));
  if (found == g_attached.end()) return 0;
  found->second->Interrupt();
  return 1;
}

extern "C" __declspec(dllexport) const gesher_arm64_api* gesher_arm64_init(
    const gesher_arm64_host* host) {
  // API4 adds load-abort retirement and retains API3's private va_list format.
  // Reject old hosts before resolving any shim symbol or running code.
  if (host == nullptr || host->version != GESHER_ARM64_API_VERSION) {
    return nullptr;
  }
  g_host = host;
  g_api.version = host->version;
  {
    uint32_t ret_stub[] = {Svc(kReturnSvc), kRet};
    g_return_stub = reinterpret_cast<uintptr_t>(EmitGuestCode(ret_stub, 2));
    uint32_t tlsdesc[] = {0xF9400400u /* ldr x0, [x0, #8] */, kRet};
    g_tlsdesc_static = EmitGuestCode(tlsdesc, 2);
  }
  if (g_return_stub == 0 || g_tlsdesc_static == nullptr) {
    std::fputs("gesher arm64: cannot emit the translator's guest stubs\n", stderr);
    return nullptr;
  }
  if (!InitGuestLibc()) return nullptr;
  // First in the chain, so an execute fault in guest code (a host call to a
  // guest callback) is redirected before gesher-base turns it into a signal.
  AddVectoredExceptionHandler(1, VectoredHandler);
  return &g_api;
}
