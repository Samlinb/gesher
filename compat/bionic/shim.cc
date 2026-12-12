// gesher bionic shim: the libc/libm/libdl/liblog symbols an app's .so imports,
// as System V entry points over gesher-base and the CRT.
//
// A CRT or gesher-base function whose signature is the same under bionic's
// LP64 ABI is exposed through a generated sysv_abi wrapper (Sysv<F>). Anything
// whose types differ is written out: `long` is 64-bit in the .so and 32-bit
// here (strtol, lseek, sysconf, fseek, ...), struct timespec's tv_nsec is
// 64-bit there, and callbacks the .so passes in (qsort's comparator) are
// System V. The variadic stdio and logging entry points are in
// stdio_bionic.cc, pthread in pthread_bionic.cc.
//
// InstallBionicShim() registers the resolver with the ELF loader.

#include "shim_internal.h"
#include "extra_bionic.h"
#include "memmem_search.h"

#include <gesher/bionic_shim.h>
#include <gesher/art_shim.h>
#include <gesher/elf_loader.h>
#include <gesher/clocks.h>
#include <gesher/environment.h>
#include <gesher/fork.h>
#include <gesher/robust_futex.h>

#include <windows.h>
// bcrypt.h needs windows.h first.
#include <bcrypt.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <ftw.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace gesher::bionic {

void EnterLoadedCode() {
  thread_local bool ready = false;
  if (!ready) {
    ready = true;
    elf::SetupThreadTls();
  }
}

namespace {

// A sysv_abi wrapper around a function F whose signature means the same to the
// .so (CRT or gesher-base).
template <auto F>
struct Sysv;
template <class R, class... A, R (*F)(A...)>
struct Sysv<F> {
  static R BIONIC_SYSV Call(A... args) { return F(args...); }
};
#define WRAP(fn) reinterpret_cast<void*>(&Sysv<&fn>::Call)
// For an overloaded function (the math ones): select the overload by signature.
#define WRAPS(sig, fn) reinterpret_cast<void*>(&Sysv<static_cast<sig>(&fn)>::Call)
#define ENTRY(name, ptr) (t[name] = reinterpret_cast<void*>(ptr))
#define SELF(fn) ENTRY(#fn, WRAP(::fn))
#define MATH(fn) ENTRY(#fn, WRAPS(double (*)(double), ::fn))
#define MATH2(fn) ENTRY(#fn, WRAPS(double (*)(double, double), ::fn))
#define MATHF(fn) ENTRY(#fn, WRAPS(float (*)(float), ::fn))
#define MATH2F(fn) ENTRY(#fn, WRAPS(float (*)(float, float), ::fn))

// --- memory ----------------------------------------------------------------
// malloc is the CRT's (16-byte aligned on x64, as bionic's). An allocation
// with a larger alignment is over-allocated; free and realloc recognise it
// through a side table, so every pointer the .so gets can go to free().

struct Aligned {
  void* raw;
  size_t size;
  size_t mapped_size;  // non-zero: dedicated OS page mapping (VirtualAlloc / mmap)
};
std::mutex g_aligned_mutex;
std::unordered_map<void*, Aligned> g_aligned;
std::atomic<size_t> g_aligned_count{0};

bool TakeAligned(void* p, Aligned* out) {
  if (g_aligned_count.load(std::memory_order_acquire) == 0) return false;
  std::lock_guard<std::mutex> lock(g_aligned_mutex);
  auto it = g_aligned.find(p);
  if (it == g_aligned.end()) return false;
  *out = it->second;
  g_aligned.erase(it);
  g_aligned_count.fetch_sub(1, std::memory_order_release);
  return true;
}

bool FindAligned(const void* p, Aligned* out) {
  if (g_aligned_count.load(std::memory_order_acquire) == 0) return false;
  std::lock_guard<std::mutex> lock(g_aligned_mutex);
  auto it = g_aligned.find(const_cast<void*>(p));
  if (it == g_aligned.end()) return false;
  *out = it->second;
  return true;
}

void* AlignedAlloc(size_t align, size_t size) {
  if (align <= 16) return std::malloc(size ? size : 1);
  // Back page-aligned allocations with dedicated OS pages rather than the CRT
  // heap: callers such as breakpad allocate a guarded sigaltstack with
  // posix_memalign(4096, ...), mark its guard page PROT_NONE via mprotect, and
  // call free() on failure or teardown without restoring PAGE_READWRITE.
  constexpr size_t kPageSize = 4096;
  if (align >= kPageSize) {
#if defined(_WIN32)
    constexpr size_t kDirectAlignLimit = 65536;
#else
    constexpr size_t kDirectAlignLimit = kPageSize;
#endif
    size_t rounded = size ? size : 1;
    if (rounded > SIZE_MAX - (kPageSize - 1)) return errno = kENOMEM, nullptr;
    rounded = (rounded + kPageSize - 1) & ~(kPageSize - 1);
    size_t mapped_size = rounded;
    if (align > kDirectAlignLimit) {
      const size_t slack = align - kDirectAlignLimit;
      if (rounded > SIZE_MAX - slack) return errno = kENOMEM, nullptr;
      mapped_size = rounded + slack;
    }
#if defined(_WIN32)
    void* raw = VirtualAlloc(nullptr, mapped_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (raw == nullptr) return errno = kENOMEM, nullptr;
#else
    void* raw = mmap(nullptr, mapped_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return errno = kENOMEM, nullptr;
#endif
    auto p = align <= kDirectAlignLimit
                 ? raw
                 : reinterpret_cast<void*>((reinterpret_cast<uintptr_t>(raw) + align - 1) &
                                           ~(align - 1));
    std::lock_guard<std::mutex> lock(g_aligned_mutex);
    g_aligned[p] = {raw, size, mapped_size};
    g_aligned_count.fetch_add(1, std::memory_order_release);
    return p;
  }
  // A wrapped allocation could appear to succeed with less than `size`
  // bytes. The pointer still has to be aligned inside the full allocation.
  if (size > SIZE_MAX - align) return errno = kENOMEM, nullptr;
  void* raw = std::malloc(size + align);
  if (raw == nullptr) return nullptr;
  auto p = reinterpret_cast<void*>((reinterpret_cast<uintptr_t>(raw) + align) & ~(align - 1));
  std::lock_guard<std::mutex> lock(g_aligned_mutex);
  g_aligned[p] = {raw, size, 0};
  g_aligned_count.fetch_add(1, std::memory_order_release);
  return p;
}

void* BIONIC_SYSV Malloc(size_t n) { return std::malloc(n ? n : 1); }
void* BIONIC_SYSV Calloc(size_t n, size_t m) {
  // Either zero dimension makes the requested allocation empty. Do not turn
  // calloc(0, SIZE_MAX) into an enormous allocation by replacing only zero.
  return n == 0 || m == 0 ? std::calloc(1, 1) : std::calloc(n, m);
}
void BIONIC_SYSV Free(void* p) {
  Aligned a;
  if (TakeAligned(p, &a)) {
    if (a.mapped_size != 0) {
#if defined(_WIN32)
      VirtualFree(a.raw, 0, MEM_RELEASE);
#else
      munmap(a.raw, a.mapped_size);
#endif
    } else {
      std::free(a.raw);
    }
  } else {
    std::free(p);
  }
}
void* BIONIC_SYSV Realloc(void* p, size_t n) {
  if (p == nullptr) return Malloc(n);
  // Bionic frees a non-null pointer for realloc(p, 0), including memalign's.
  if (n == 0) {
    Free(p);
    return nullptr;
  }
  Aligned a;
  if (FindAligned(p, &a)) {
    void* q = std::malloc(n);
    // A failed realloc leaves both the storage and its ownership record
    // intact. The caller may keep using it, retry realloc or call free.
    if (q == nullptr) return nullptr;
    std::memcpy(q, p, a.size < n ? a.size : n);
    Free(p);
    return q;
  }
  return std::realloc(p, n);
}
void* BIONIC_SYSV Reallocarray(void* p, size_t count, size_t size) {
  size_t bytes;
  if (__builtin_mul_overflow(count, size, &bytes)) return errno = kENOMEM, nullptr;
  return Realloc(p, bytes);
}
int BIONIC_SYSV PosixMemalign(void** out, size_t align, size_t size) {
  if (align < sizeof(void*) || (align & (align - 1)) != 0) return kEINVAL;
  const int saved_errno = errno;
  void* p = AlignedAlloc(align, size);
  errno = saved_errno;  // POSIX returns its error instead of setting errno.
  if (p == nullptr) return kENOMEM;
  *out = p;
  return 0;
}
void* BIONIC_SYSV Memalign(size_t align, size_t size) {
  // Android accepts zero and rounds other non-powers up, unlike aligned_alloc
  // and posix_memalign. Reducing them to malloc's alignment can misalign the
  // storage an Android caller expects (for example, 33 requires 64 bytes).
  if (align == 0) align = 1;
  if ((align & (align - 1)) != 0) {
    // The next power cannot be represented; do not wrap or shift by the word
    // width and return an apparently successful, under-aligned allocation.
    if (align > (SIZE_MAX / 2) + 1) return errno = kENOMEM, nullptr;
    size_t rounded = 1;
    while (rounded < align) rounded <<= 1;
    align = rounded;
  }
  return AlignedAlloc(align, size);
}
void* BIONIC_SYSV AlignedAllocC11(size_t align, size_t size) {
  // Bionic permits alignments smaller than sizeof(void*), but requires a
  // nonzero power of two and a size divisible by that alignment.
  if (align == 0 || (align & (align - 1)) != 0 || size % align != 0)
    return errno = kEINVAL, nullptr;
  return AlignedAlloc(align, size);
}
size_t BIONIC_SYSV MallocUsableSize(const void* p) {
  if (p == nullptr) return 0;
  Aligned a;
  if (FindAligned(p, &a)) return a.size;
  return _msize(const_cast<void*>(p));
}

// bionic's struct mallinfo (also mallinfo2): ten size_t fields.
struct BionicMallinfo {
  size_t arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost;
};
static_assert(sizeof(BionicMallinfo) == 80, "bionic's LP64 struct mallinfo");

// mallinfo(3), filled as bionic's allocators fill it (jemalloc's je_mallinfo,
// scudo's): hblkhd and usmblks are the bytes the allocator has mapped,
// uordblks those allocated, fordblks the difference, the rest 0. malloc here
// is the CRT's heap. HeapSummary leaves out its large blocks (each its own
// VirtualAlloc), so the heap is walked, as jemalloc walks its arenas: mapped
// is the regions' committed bytes plus the large blocks, allocated every busy
// block.
BionicMallinfo BIONIC_SYSV Mallinfo() {
  BionicMallinfo info = {};
  const HANDLE heap = reinterpret_cast<HANDLE>(_get_heap_handle());
  if (!HeapLock(heap)) return info;
  size_t mapped = 0, allocated = 0;
  uintptr_t region_lo = 0, region_hi = 0;
  PROCESS_HEAP_ENTRY entry = {};
  while (HeapWalk(heap, &entry)) {
    const uintptr_t at = reinterpret_cast<uintptr_t>(entry.lpData);
    if ((entry.wFlags & PROCESS_HEAP_REGION) != 0) {
      mapped += entry.Region.dwCommittedSize;
      region_lo = reinterpret_cast<uintptr_t>(entry.Region.lpFirstBlock);
      region_hi = reinterpret_cast<uintptr_t>(entry.Region.lpLastBlock);
    } else if ((entry.wFlags & PROCESS_HEAP_ENTRY_BUSY) != 0) {
      allocated += entry.cbData;
      if (at < region_lo || at >= region_hi) mapped += entry.cbData + entry.cbOverhead;
    }
  }
  HeapUnlock(heap);
  info.hblkhd = mapped;
  info.usmblks = mapped;
  info.uordblks = allocated;
  info.fordblks = mapped > allocated ? mapped - allocated : 0;
  return info;
}

// mallopt(3): 1 on success, 0 on error (bionic's malloc.h). M_PURGE and
// M_PURGE_ALL release the heap's unused memory to the system, which for the
// CRT's Windows heap is HeapCompact: it coalesces free blocks and decommits
// the large free ones. There are no memory tags, so
// M_BIONIC_SET_HEAP_TAGGING_LEVEL succeeds for M_HEAP_TAGGING_LEVEL_NONE (the
// level already in force, which bionic accepts) and fails for a tagging level.
// The heap's other policies (decay time, caches, zero-init) cannot be set from
// here, so those options fail rather than claim a setting that is not applied.
int BIONIC_SYSV Mallopt(int option, int value) {
  constexpr int kPurge = -101, kPurgeAll = -104;  // M_PURGE, M_PURGE_ALL
  constexpr int kSetHeapTaggingLevel = -204;      // M_BIONIC_SET_HEAP_TAGGING_LEVEL
  constexpr int kHeapTaggingLevelNone = 0;        // M_HEAP_TAGGING_LEVEL_NONE
  if (option == kSetHeapTaggingLevel) return value == kHeapTaggingLevelNone ? 1 : 0;
  if (option != kPurge && option != kPurgeAll) return 0;
  const HANDLE heap = reinterpret_cast<HANDLE>(_get_heap_handle());
  SetLastError(ERROR_SUCCESS);
  // 0 is also the result when the heap has no free block left; only an error
  // code tells a failure.
  return HeapCompact(heap, 0) != 0 || GetLastError() == ERROR_SUCCESS ? 1 : 0;
}

// --- strings and numbers with `long` --------------------------------------

int64_t BIONIC_SYSV Strtol(const char* s, char** end, int base) { return std::strtoll(s, end, base); }
uint64_t BIONIC_SYSV Strtoul(const char* s, char** end, int base) {
  return std::strtoull(s, end, base);
}
int64_t BIONIC_SYSV Atol(const char* s) { return std::atoll(s); }
int64_t BIONIC_SYSV Labs(int64_t v) { return v < 0 ? -v : v; }
int64_t BIONIC_SYSV Lround(double v) { return std::llround(v); }
int64_t BIONIC_SYSV Lroundf(float v) { return ::llroundf(v); }

// bionic's x86-64 long double is IEEE binary128, passed in %xmm0 as 16 bytes.
typedef int32_t Quad __attribute__((vector_size(16)));

static double Binary128ToDouble(Quad q) {
  uint64_t lo = 0, hi = 0;
  std::memcpy(&lo, &q, 8);
  std::memcpy(&hi, reinterpret_cast<const char*>(&q) + 8, 8);
  uint64_t sign = hi >> 63;
  int64_t exp = static_cast<int64_t>((hi >> 48) & 0x7fff);
  uint64_t mant = ((hi & 0xffffffffffffULL) << 4) | (lo >> 60);
  uint64_t bits;
  if (exp == 0x7fff) {
    bits = (sign << 63) | (0x7ffULL << 52) | mant;
  } else if (exp == 0) {
    bits = sign << 63;
  } else {
    int64_t e = exp - 16383 + 1023;
    if (e >= 0x7ff) {
      bits = (sign << 63) | (0x7ffULL << 52);
    } else if (e <= 0) {
      bits = sign << 63;
    } else {
      bits = (sign << 63) | (static_cast<uint64_t>(e) << 52) | mant;
    }
  }
  double d = 0.0;
  std::memcpy(&d, &bits, 8);
  return d;
}

int64_t BIONIC_SYSV Llroundl(Quad v) {
  return std::llround(Binary128ToDouble(v));
}

// nexttoward(3)/nexttowardf(3): the next double (float) after x in the
// direction of the binary128 y, which is compared exactly: y may lie strictly
// between x and its neighbour (1.0L + 0x1p-60L steps 1.0 up), where y narrowed
// to a double would equal x. Equal values return y as x's type (-0.0L from 0.0
// is -0.0), a NaN returns a NaN.
static unsigned __int128 QuadBits(Quad q) {
  unsigned __int128 bits;
  std::memcpy(&bits, &q, sizeof(bits));
  return bits;
}
static bool QuadIsNan(unsigned __int128 bits) {
  const unsigned __int128 magnitude = bits & ~(static_cast<unsigned __int128>(1) << 127);
  return magnitude > (static_cast<unsigned __int128>(0x7fff) << 112);
}
// Sign-magnitude bits as an integer in numeric order (+0 and -0 are equal).
static __int128 QuadOrder(unsigned __int128 bits) {
  const __int128 magnitude =
      static_cast<__int128>(bits & ~(static_cast<unsigned __int128>(1) << 127));
  return (bits >> 127) != 0 ? -magnitude : magnitude;
}
// -1, 0 or 1: the direction from x (exact in binary128) toward y; NaN-free.
static int TowardDirection(double x, unsigned __int128 y) {
  unsigned __int128 xbits;
  DoubleToBinary128(x, &xbits);
  const __int128 a = QuadOrder(xbits), b = QuadOrder(y);
  return a < b ? 1 : a > b ? -1 : 0;
}
double BIONIC_SYSV Nexttoward(double x, Quad y) {
  const unsigned __int128 ybits = QuadBits(y);
  if (std::isnan(x)) return x;
  if (QuadIsNan(ybits)) return std::numeric_limits<double>::quiet_NaN();
  switch (TowardDirection(x, ybits)) {
    case 1: return std::nextafter(x, std::numeric_limits<double>::infinity());
    case -1: return std::nextafter(x, -std::numeric_limits<double>::infinity());
    default: return x == 0 ? std::copysign(0.0, (ybits >> 127) != 0 ? -1.0 : 1.0) : x;
  }
}
float BIONIC_SYSV Nexttowardf(float x, Quad y) {
  const unsigned __int128 ybits = QuadBits(y);
  if (std::isnan(x)) return x;
  if (QuadIsNan(ybits)) return std::numeric_limits<float>::quiet_NaN();
  switch (TowardDirection(x, ybits)) {
    case 1: return std::nextafter(x, std::numeric_limits<float>::infinity());
    case -1: return std::nextafter(x, -std::numeric_limits<float>::infinity());
    default: return x == 0 ? std::copysign(0.0f, (ybits >> 127) != 0 ? -1.0f : 1.0f) : x;
  }
}
// An arm64 guest passes the binary128 in a whole vector register, of which
// the translator's bridge carries the low 64 bits; gesher_arm64.dll's stub
// stores it and passes its address here.
double BIONIC_SYSV Arm64Nexttoward(double x, const Quad* y) { return Nexttoward(x, *y); }
float BIONIC_SYSV Arm64Nexttowardf(float x, const Quad* y) { return Nexttowardf(x, *y); }
int64_t BIONIC_SYSV Lrint(double v) { return std::llrint(v); }
int64_t BIONIC_SYSV Lrintf(float v) { return ::llrintf(v); }
double BIONIC_SYSV Ldexp(double v, int e) { return std::ldexp(v, e); }
double BIONIC_SYSV Frexp(double v, int* e) { return std::frexp(v, e); }
double BIONIC_SYSV Modf(double v, double* i) { return std::modf(v, i); }
float BIONIC_SYSV Ldexpf(float v, int e) { return std::ldexp(v, e); }
// GNU sincos (bionic has it; the CRT does not): Simon Tatham's Puzzles' libpuzzles.so.
void BIONIC_SYSV Sincos(double v, double* s, double* c) { *s = std::sin(v); *c = std::cos(v); }
void BIONIC_SYSV Sincosf(float v, float* s, float* c) { *s = std::sin(v); *c = std::cos(v); }

char* BIONIC_SYSV Strdup(const char* s) {
  size_t n = std::strlen(s) + 1;
  char* p = static_cast<char*>(std::malloc(n));
  if (p) std::memcpy(p, s, n);
  return p;
}
char* BIONIC_SYSV Strndup(const char* s, size_t max) {
  size_t n = strnlen(s, max);
  char* p = static_cast<char*>(std::malloc(n + 1));
  if (p) {
    std::memcpy(p, s, n);
    p[n] = 0;
  }
  return p;
}
size_t BIONIC_SYSV Strlcpy(char* dst, const char* src, size_t size) {
  size_t n = std::strlen(src);
  if (size != 0) {
    size_t c = n < size - 1 ? n : size - 1;
    std::memcpy(dst, src, c);
    dst[c] = 0;
  }
  return n;
}
size_t BIONIC_SYSV Strlcat(char* dst, const char* src, size_t size) {
  size_t d = strnlen(dst, size);
  if (d == size) return size + std::strlen(src);
  return d + Strlcpy(dst + d, src, size - d);
}
char* BIONIC_SYSV StrtokR(char* s, const char* delim, char** save) {
  return strtok_r(s, delim, save);
}
// The C++ headers overload these on constness; the .so wants the C ones.
void* BIONIC_SYSV Memchr(const void* s, int c, size_t n) {
  return const_cast<void*>(std::memchr(s, c, n));
}
char* BIONIC_SYSV Strchr(const char* s, int c) { return const_cast<char*>(std::strchr(s, c)); }
char* BIONIC_SYSV Strrchr(const char* s, int c) { return const_cast<char*>(std::strrchr(s, c)); }
char* BIONIC_SYSV Strstr(const char* h, const char* n) {
  return const_cast<char*>(std::strstr(h, n));
}
char* BIONIC_SYSV Strpbrk(const char* s, const char* a) {
  return const_cast<char*>(std::strpbrk(s, a));
}
const char* BIONIC_SYSV Strerror(int e) { return strerror(e); }
int BIONIC_SYSV StrerrorR(int e, char* buf, size_t n) {
  if (n == 0) return kEINVAL;
  Strlcpy(buf, strerror(e), n);
  return 0;
}
int BIONIC_SYSV Strcasecmp(const char* a, const char* b) { return _stricmp(a, b); }
int BIONIC_SYSV Strncasecmp(const char* a, const char* b, size_t n) { return _strnicmp(a, b, n); }
void* BIONIC_SYSV Memmem(const void* h, size_t hn, const void* n, size_t nn) {
  if (nn == 0) return const_cast<void*>(h);
  return const_cast<void*>(search::FindBytes(h, hn, n, nn));
}

// FORTIFY (_FORTIFY_SOURCE) checked variants: check, then do the work.
[[noreturn]] void FortifyFail(const char* what) {
  std::fprintf(stderr, "gesher bionic: FORTIFY: %s: buffer overflow detected\n", what);
  std::abort();
}
void* BIONIC_SYSV MemcpyChk(void* d, const void* s, size_t n, size_t dn) {
  if (n > dn) FortifyFail("memcpy");
  return std::memcpy(d, s, n);
}
void* BIONIC_SYSV MemmoveChk(void* d, const void* s, size_t n, size_t dn) {
  if (n > dn) FortifyFail("memmove");
  return std::memmove(d, s, n);
}
void* BIONIC_SYSV MemsetChk(void* d, int c, size_t n, size_t dn) {
  if (n > dn) FortifyFail("memset");
  return std::memset(d, c, n);
}
size_t BIONIC_SYSV StrlenChk(const char* s, size_t sn) {
  size_t n = strnlen(s, sn);
  if (n >= sn) FortifyFail("strlen");
  return n;
}
char* BIONIC_SYSV StrcpyChk(char* d, const char* s, size_t dn) {
  if (std::strlen(s) >= dn) FortifyFail("strcpy");
  return std::strcpy(d, s);
}
char* BIONIC_SYSV StrcatChk(char* d, const char* s, size_t dn) {
  if (std::strlen(d) + std::strlen(s) >= dn) FortifyFail("strcat");
  return std::strcat(d, s);
}
char* BIONIC_SYSV StrncpyChk(char* d, const char* s, size_t n, size_t dn) {
  if (n > dn) FortifyFail("strncpy");
  return std::strncpy(d, s, n);
}
char* BIONIC_SYSV StrncpyChk2(char* d, const char* s, size_t n, size_t dn, size_t /*sn*/) {
  return StrncpyChk(d, s, n, dn);
}
char* BIONIC_SYSV StrncatChk(char* d, const char* s, size_t n, size_t dn) {
  if (std::strlen(d) + strnlen(s, n) >= dn) FortifyFail("strncat");
  return std::strncat(d, s, n);
}
const char* BIONIC_SYSV StrchrChk(const char* s, int c, size_t /*sn*/) { return std::strchr(s, c); }
const char* BIONIC_SYSV StrrchrChk(const char* s, int c, size_t /*sn*/) {
  return std::strrchr(s, c);
}
size_t BIONIC_SYSV StrlcpyChk(char* d, const char* s, size_t n, size_t dn) {
  if (n > dn) FortifyFail("strlcpy");
  return Strlcpy(d, s, n);
}
size_t BIONIC_SYSV StrlcatChk(char* d, const char* s, size_t n, size_t dn) {
  if (n > dn) FortifyFail("strlcat");
  return Strlcat(d, s, n);
}

// --- qsort / bsearch with a System V comparator ----------------------------

using SysvCompare = int (BIONIC_SYSV*)(const void*, const void*);
int __cdecl CompareThunk(void* ctx, const void* a, const void* b) {
  return reinterpret_cast<SysvCompare>(ctx)(a, b);
}
void BIONIC_SYSV Qsort(void* base, size_t n, size_t size, SysvCompare cmp) {
  qsort_s(base, n, size, CompareThunk, reinterpret_cast<void*>(cmp));
}
void* BIONIC_SYSV Bsearch(const void* key, const void* base, size_t n, size_t size,
                          SysvCompare cmp) {
  auto lo = static_cast<const uint8_t*>(base);
  while (n > 0) {
    const uint8_t* mid = lo + (n / 2) * size;
    int c = cmp(key, mid);
    if (c == 0) return const_cast<uint8_t*>(mid);
    if (c > 0) {
      lo = mid + size;
      n = n - n / 2 - 1;
    } else {
      n /= 2;
    }
  }
  return nullptr;
}

// --- errno, process, environment ------------------------------------------

// bionic's errno is *__errno(); gesher-base keeps Linux's numbers in the
// CRT's errno, so it is the same object.
int* BIONIC_SYSV Errno() { return &errno; }

[[noreturn]] void BIONIC_SYSV Abort() {
  std::fflush(stdout);
  std::fflush(stderr);
  std::abort();
}
void BIONIC_SYSV CxaFinalize(void* dso);

// A forked child (ADR 0092) is the program's copy, with the host runtime's
// state as the parent's other threads left it: it ends after the program's
// own exit handlers and stdio, without the host's static destructors and DLL
// detach routines (which could wait for those threads' locks). Only exit()
// runs the handlers and flushes stdio; _exit flushes nothing, as on Linux
// (the child's buffers are copies of what the parent had not written yet).
[[noreturn]] void EndForkedChild(int code, bool exit_work) {
  if (exit_work) {
    CxaFinalize(nullptr);
    std::fflush(nullptr);
  }
  // Linux's exit_group walks every thread's robust futex list.
  gesher::RobustListProcessExit(static_cast<UINT>(code) & 0xff);
  TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code) & 0xff);
  for (;;) Sleep(INFINITE);
}

[[noreturn]] void BIONIC_SYSV Exit(int code) {
  if (gesher::InForkedChild()) EndForkedChild(code, true);
  std::exit(code);
}
[[noreturn]] void BIONIC_SYSV UnderscoreExit(int code) {
  if (gesher::InForkedChild()) EndForkedChild(code, false);
  std::fflush(stdout);
  std::fflush(stderr);
  gesher::RobustListProcessExit(static_cast<UINT>(code));
  ExitProcess(static_cast<UINT>(code));
}

// bionic's assert: __assert2(file, line, function, expression).
[[noreturn]] void BIONIC_SYSV Assert2(const char* file, int line, const char* func,
                                      const char* expr) {
  std::fprintf(stderr, "%s:%d: %s: assertion \"%s\" failed\n", file, line, func, expr);
  Abort();
}
[[noreturn]] void BIONIC_SYSV Assert(const char* file, int line, const char* expr) {
  std::fprintf(stderr, "%s:%d: assertion \"%s\" failed\n", file, line, expr);
  Abort();
}
void BIONIC_SYSV SetAbortMessage(const char* msg) {
  std::fprintf(stderr, "gesher bionic: abort message: %s\n", msg ? msg : "");
}

// Host and guest calls share a POSIX table. Owned strings survive replacement;
// putenv keeps caller storage, which must never be handed to UCRT for freeing.
char* BIONIC_SYSV Getenv(const char* name) { return gesher::GetEnvironment(name); }
int BIONIC_SYSV Setenv(const char* name, const char* value, int overwrite) {
  return ::setenv(name, value, overwrite);
}
int BIONIC_SYSV Unsetenv(const char* name) { return ::unsetenv(name); }
int BIONIC_SYSV Putenv(char* assignment) { return gesher::PutEnvironment(assignment); }

int BIONIC_SYSV Getpid() { return static_cast<int>(GetCurrentProcessId()); }
int BIONIC_SYSV Gettid() { return static_cast<int>(gettid()); }
int BIONIC_SYSV Getpagesize() { return 4096; }

// BSD random state layout used by Android: one header word followed by the
// selected degree's state words. Access through memcpy also accepts byte buffers
// without imposing the host's alignment/aliasing rules on guest memory.
// Reference: AOSP bionic/libc/upstream-netbsd/common/lib/libc/stdlib/random.c.
struct RandomState {
  char initial[128]{};
  char* bytes = initial;
  int type = 3, front = 3, rear = 0;
  static constexpr int degree[] = {0, 7, 15, 31, 63};
  static constexpr int separation[] = {0, 3, 1, 3, 1};
  uint32_t Load(int word) const {
    uint32_t value;
    std::memcpy(&value, bytes + word * sizeof(value), sizeof(value));
    return value;
  }
  void Store(int word, uint32_t value) {
    std::memcpy(bytes + word * sizeof(value), &value, sizeof(value));
  }
  void Save() { Store(0, static_cast<uint32_t>(5 * rear + type)); }
  uint32_t Next() {
    if (type == 0) {
      uint32_t value = (Load(1) * 1103515245u + 12345u) & 0x7fffffffu;
      Store(1, value);
      return value;
    }
    uint32_t value = Load(front + 1) + Load(rear + 1);
    Store(front + 1, value);
    front = (front + 1) % degree[type];
    rear = (rear + 1) % degree[type];
    return value >> 1;
  }
  void Seed(unsigned seed) {
    Store(1, seed);
    if (type != 0) {
      for (int i = 1; i < degree[type]; ++i) {
        int64_t previous = static_cast<int32_t>(Load(i));
        int64_t next = 16807 * (previous % 127773) - 2836 * (previous / 127773);
        if (next <= 0) next += 0x7fffffff;
        Store(i + 1, static_cast<uint32_t>(next));
      }
      front = separation[type];
      rear = 0;
      for (int i = 0; i < 10 * degree[type]; ++i) Next();
    } else {
      front = rear = 0;
    }
    Save();
  }
  RandomState() { Seed(1); }
};
RandomState& CurrentRandom() { static RandomState state; return state; }
std::mutex g_random_mutex;
int64_t BIONIC_SYSV Random() {
  std::lock_guard<std::mutex> lock(g_random_mutex);
  return CurrentRandom().Next();
}
void BIONIC_SYSV Srandom(unsigned seed) {
  std::lock_guard<std::mutex> lock(g_random_mutex);
  CurrentRandom().Seed(seed);
}
char* BIONIC_SYSV Initstate(unsigned seed, char* bytes, size_t size) {
  if (bytes == nullptr || size < 8) { errno = EINVAL; return nullptr; }
  std::lock_guard<std::mutex> lock(g_random_mutex);
  auto& state = CurrentRandom();
  state.Save();
  char* previous = state.bytes;
  state.bytes = bytes;
  state.type = size < 32 ? 0 : size < 64 ? 1 : size < 128 ? 2 : size < 256 ? 3 : 4;
  state.Seed(seed);
  return previous;
}
char* BIONIC_SYSV Setstate(char* bytes) {
  if (bytes == nullptr) { errno = EINVAL; return nullptr; }
  std::lock_guard<std::mutex> lock(g_random_mutex);
  auto& state = CurrentRandom();
  state.Save();
  uint32_t header;
  std::memcpy(&header, bytes, sizeof(header));
  int type = header % 5;
  uint32_t rear = header / 5;
  if ((type == 0 && rear != 0) || (type != 0 && rear >= static_cast<uint32_t>(RandomState::degree[type]))) {
    errno = EINVAL;
    return nullptr;
  }
  char* previous = state.bytes;
  state.bytes = bytes;
  state.type = type;
  state.rear = rear;
  state.front = type == 0 ? 0 : (rear + RandomState::separation[type]) % RandomState::degree[type];
  return previous;
}
int BIONIC_SYSV Rand() { return static_cast<int>(Random()); }
void BIONIC_SYSV ArcRandomBuf(void* buf, size_t n) {
  BCryptGenRandom(nullptr, static_cast<PUCHAR>(buf), static_cast<ULONG>(n),
                  BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}
uint32_t BIONIC_SYSV ArcRandom() {
  uint32_t v;
  ArcRandomBuf(&v, sizeof(v));
  return v;
}
uint32_t BIONIC_SYSV ArcRandomUniform(uint32_t bound) {
  if (bound < 2) return 0;
  uint32_t min = (0u - bound) % bound;
  for (;;) {
    uint32_t r = ArcRandom();
    if (r >= min) return r % bound;
  }
}

// --- time ------------------------------------------------------------------

int64_t MonotonicNanos() { return gesher::MonotonicNanos(); }

int64_t ThreadCpuNanos() {
  FILETIME c, e, k, u;
  GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u);
  auto v = [](FILETIME f) { return (static_cast<int64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
  return (v(k) + v(u)) * 100;
}
int64_t ProcessCpuNanos() {
  FILETIME c, e, k, u;
  GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
  auto v = [](FILETIME f) { return (static_cast<int64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
  return (v(k) + v(u)) * 100;
}

int BIONIC_SYSV ClockGettime(int clock, LinuxTimespec* ts) {
  int64_t ns;
  switch (clock) {
    case 0:   // CLOCK_REALTIME
    case 5: {  // CLOCK_REALTIME_COARSE
      if (ts == nullptr) return errno = kEFAULT, -1;
      *ts = RealtimeNow();
      return 0;
    }
    case 1: case 4: case 6:  // MONOTONIC, _RAW, _COARSE
      ns = MonotonicNanos();
      break;
    case 7:  // BOOTTIME includes system suspend; uptime clocks do not.
      ns = gesher::BoottimeNanos();
      break;
    case 2:  // CLOCK_PROCESS_CPUTIME_ID
      ns = ProcessCpuNanos();
      break;
    case 3:  // CLOCK_THREAD_CPUTIME_ID
      ns = ThreadCpuNanos();
      break;
    default:
      if (clock <= -65536) {
        int error = ReadPthreadCpuClock(clock, &ns);
        if (error == 0) break;
      }
      errno = kEINVAL;
      return -1;
  }
  if (ts == nullptr) return errno = kEFAULT, -1;
  ts->tv_sec = ns / 1000000000;
  ts->tv_nsec = ns % 1000000000;
  return 0;
}
int BIONIC_SYSV ClockGetres(int clock, LinuxTimespec* ts) {
  if (clock < 0 || clock > 7) {
    int64_t unused;
    if (clock > -65536 || ReadPthreadCpuClock(clock, &unused) != 0) {
      errno = kEINVAL;
      return -1;
    }
  }
  if (ts) {
    ts->tv_sec = 0;
    ts->tv_nsec = 100;
  }
  return 0;
}
struct LinuxTimeval {
  int64_t tv_sec;
  int64_t tv_usec;
};
int BIONIC_SYSV Gettimeofday(LinuxTimeval* tv, void*) {
  if (tv) {
    LinuxTimespec ts = RealtimeNow();
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = ts.tv_nsec / 1000;
  }
  return 0;
}
int64_t BIONIC_SYSV Time(int64_t* out) {
  int64_t t = RealtimeNow().tv_sec;
  if (out) *out = t;
  return t;
}
// Sleeps end early, with EINTR, when a signal handler runs on the sleeping
// thread (signal_bionic.cc), as on Linux.
int BIONIC_SYSV Nanosleep(const LinuxTimespec* req, LinuxTimespec* rem) {
  if (req == nullptr) return errno = kEFAULT, -1;
  const LinuxTimespec request = *req;  // req and rem may be the same object.
  if (request.tv_nsec < 0 || request.tv_nsec >= 1000000000 || request.tv_sec < 0) {
    errno = kEINVAL;
    return -1;
  }
  const int saved_errno = errno;
  const __int128 requested = static_cast<__int128>(request.tv_sec) * 1000000000 +
                             request.tv_nsec;
  // Linux's relative hrtimer uses a signed nanosecond deadline and saturates
  // at KTIME_MAX. Large LP64 seconds must neither overflow nor become a short
  // successful sleep. A Windows wait slice is not the whole timeout.
  __int128 deadline = static_cast<__int128>(MonotonicNanos()) + requested;
  if (deadline > INT64_MAX) deadline = INT64_MAX;
  for (;;) {
    __int128 left = deadline - MonotonicNanos();
    if (left <= 0) {
      // Even a zero/expired sleep is a signal-delivery point. In particular,
      // pthread_kill queues a handler until the target enters such a boundary.
      DeliverPendingSignals();
      errno = saved_errno;
      return 0;  // Linux leaves rem untouched when the wait completes.
    }
    __int128 milliseconds = (left + 999999) / 1000000;
    if (milliseconds > 0x7ffffffe) milliseconds = 0x7ffffffe;
    int64_t interrupted_at = 0;
    auto observe = [](void* value) { *static_cast<int64_t*>(value) = MonotonicNanos(); };
    int error = 0;
    bool interrupted = InterruptibleSleepObserved(static_cast<uint32_t>(milliseconds), observe,
                                                  &interrupted_at, &error);
    if (error != 0) return errno = error, -1;
    if (interrupted) {
      if (rem != nullptr) {
        // The signal handler may run for longer than the remaining timeout.
        // Its execution is not part of the sleeping interval Linux reports.
        left = deadline - interrupted_at;
        if (left < 0) left = 0;
        *rem = {static_cast<int64_t>(left / 1000000000),
                static_cast<int64_t>(left % 1000000000)};
      }
      return errno = kEINTR, -1;
    }
  }
}
int BIONIC_SYSV Usleep(uint32_t us) {
  const LinuxTimespec request = {us / 1000000, static_cast<int64_t>(us % 1000000) * 1000};
  return Nanosleep(&request, nullptr);
}
unsigned BIONIC_SYSV SleepSeconds(unsigned s) {
  LinuxTimespec request = {s, 0};
  // Bionic LP64 returns whole remaining seconds, without rounding up.
  return Nanosleep(&request, &request) == -1 ? static_cast<unsigned>(request.tv_sec) : 0;
}
int64_t BIONIC_SYSV Clock() { return ProcessCpuNanos() / 1000; }  // CLOCKS_PER_SEC 1e6

// --- files (fd level) -----------------------------------------------------

// open(path, flags, ...): the mode is the third register whether or not the
// caller passed it, and open ignores it without O_CREAT. Linux flag values,
// like gesher-base's open.
int BIONIC_SYSV Open(const char* path, int flags, int mode) { return open(path, flags, mode); }
int BIONIC_SYSV Creat(const char* path, int mode) {
  return Open(path, O_CREAT | O_TRUNC | O_WRONLY, mode);
}
int BIONIC_SYSV Close(int fd) { return close(fd); }
int64_t BIONIC_SYSV Read(int fd, void* buf, size_t n) {
  return read(fd, buf, static_cast<unsigned>(n > 0x7fffffff ? 0x7fffffff : n));
}
int64_t BIONIC_SYSV Write(int fd, const void* buf, size_t n) {
  return write(fd, buf, static_cast<unsigned>(n > 0x7fffffff ? 0x7fffffff : n));
}
int64_t BIONIC_SYSV Pread(int fd, void* buf, size_t n, int64_t off) {
  return pread(fd, buf, n, static_cast<off_t>(off));
}
int64_t BIONIC_SYSV Pwrite(int fd, const void* buf, size_t n, int64_t off) {
  return pwrite(fd, buf, n, static_cast<off_t>(off));
}
int64_t BIONIC_SYSV Lseek(int fd, int64_t off, int whence) {
  return static_cast<int64_t>(lseek(fd, static_cast<off_t>(off), whence));
}
int BIONIC_SYSV Access(const char* path, int mode) { return access(path, mode); }
int BIONIC_SYSV Mkdir(const char* path, uint32_t mode) {
  return mkdir(path, static_cast<mode_t>(mode));
}
int BIONIC_SYSV Dup(int fd) { return dup(fd); }
int BIONIC_SYSV Dup2(int a, int b) { return dup2(a, b); }
int BIONIC_SYSV Isatty(int fd) { return isatty(fd); }

// gesher-base's struct stat has Linux's layout, except that its timespecs'
// tv_nsec is the CRT's 32-bit long; widen them for the .so.
void FixStat(struct stat* st) {
  for (struct timespec* ts : {&st->st_atim, &st->st_mtim, &st->st_ctim}) {
    int64_t ns = ts->tv_nsec;
    std::memcpy(reinterpret_cast<uint8_t*>(ts) + 8, &ns, 8);
  }
}
int BIONIC_SYSV Stat(const char* path, struct stat* st) {
  std::memset(st, 0, sizeof(*st));
  int r = stat(path, st);
  if (r == 0) FixStat(st);
  return r;
}
int BIONIC_SYSV Lstat(const char* path, struct stat* st) {
  std::memset(st, 0, sizeof(*st));
  int r = lstat(path, st);
  if (r == 0) FixStat(st);
  return r;
}
int BIONIC_SYSV Fstat(int fd, struct stat* st) {
  std::memset(st, 0, sizeof(*st));
  int r = fstat(fd, st);
  if (r == 0) FixStat(st);
  return r;
}

// File tree walk (<ftw.h>). The callback from the .so is System V and expects
// bionic's LP64 struct stat (tv_nsec 64-bit), adapted from gesher-base's nftw.
using SysvFtwFn = int (BIONIC_SYSV*)(const char*, const struct stat*, int);
thread_local SysvFtwFn g_ftw_fn = nullptr;
using SysvNftwFn = int (BIONIC_SYSV*)(const char*, const struct stat*, int, struct FTW*);
thread_local SysvNftwFn g_nftw_fn = nullptr;

static int BionicFtwType(int type) {
  // Android's ftw.h numbers these differently from gesher-base/glibc.
  switch (type) {
    case FTW_DP: return 3;
    case FTW_NS: return 4;
    case FTW_SL: return 5;
    default: return type;
  }
}

static int HostNftwFlags(int flags) {
  // Both Android ABIs use DEPTH=4 and CHDIR=8. Other bits retain their
  // values, including unknown bits which the host walker ignores.
  constexpr int kBionicDepth = 4, kBionicChdir = 8;
  return (flags & ~(kBionicDepth | kBionicChdir)) |
         ((flags & kBionicDepth) ? FTW_DEPTH : 0) |
         ((flags & kBionicChdir) ? FTW_CHDIR : 0);
}

static int NftwThunk(const char* path, const struct stat* sb, int type, struct FTW* ftw) {
  if (!g_nftw_fn) return -1;
  struct stat copy = *sb;
  FixStat(&copy);
  return g_nftw_fn(path, &copy, BionicFtwType(type), ftw);
}

static int FtwThunk(const char* path, const struct stat* sb, int type) {
  struct stat copy = *sb;
  FixStat(&copy);
  return g_ftw_fn(path, &copy, BionicFtwType(type));
}
int BIONIC_SYSV Ftw(const char* dir, SysvFtwFn fn, int nopenfd) {
  if (!dir || !fn) return errno = EINVAL, -1;
  auto saved = g_ftw_fn;
  g_ftw_fn = fn;
  int r = ::ftw(dir, FtwThunk, nopenfd);
  g_ftw_fn = saved;
  return r;
}

int BIONIC_SYSV Nftw(const char* dir, SysvNftwFn fn, int nopenfd, int flags) {
  if (!dir || !fn) {
    errno = EINVAL;
    return -1;
  }
  auto saved = g_nftw_fn;
  g_nftw_fn = fn;
  int r = ::nftw(dir, NftwThunk, nopenfd, HostNftwFlags(flags));
  g_nftw_fn = saved;
  return r;
}

// Through the loader: code a loaded object makes executable in its own image
// (an unpacker's, a patch) is rewritten when it first runs (ADR 0084).
void* BIONIC_SYSV Mmap(void* addr, size_t len, int prot, int flags, int fd, int64_t off) {
  return gesher::elf::MapLoadedMemory(addr, len, prot, flags, fd, off);
}
int BIONIC_SYSV Munmap(void* addr, size_t len) { return gesher::elf::UnmapLoadedMemory(addr, len); }
int BIONIC_SYSV Mprotect(void* addr, size_t len, int prot) {
  return gesher::elf::ProtectLoadedMemory(addr, len, prot);
}
void* BIONIC_SYSV Mremap(void* addr, size_t old_size, size_t new_size, int flags, void* target) {
  return (flags & MREMAP_FIXED) != 0 ? mremap(addr, old_size, new_size, flags, target)
                                   : mremap(addr, old_size, new_size, flags);
}

// --- C runtime support ------------------------------------------------------

// The stack-protector cookie, for a .so compiled with the global guard model
// (bionic x86-64 reads %fs:0x28 instead; see compat/elf/tls.cc).
uintptr_t g_stack_chk_guard = 0x0123456789abcdefULL;

[[noreturn]] void BIONIC_SYSV StackChkFail() {
  std::fprintf(stderr, "gesher bionic: stack corruption detected\n");
  Abort();
}

// __tls_get_addr(TlsIndex*): general-dynamic TLS.
struct TlsIndex {
  size_t module_id;
  size_t offset;
};
void* BIONIC_SYSV TlsGetAddr(TlsIndex* ti) {
  return gesher::elf::TlsGetAddr(ti->module_id, ti->offset);
}

// Static destructors (__cxa_atexit), run by __cxa_finalize(dso) for that
// object's entries, or all of them for nullptr.
struct AtExitEntry {
  void (BIONIC_SYSV* func)(void*);
  void* arg;
  void* dso;
  void (BIONIC_SYSV* plain)(void);  // atexit's, which takes no argument
};
std::mutex g_atexit_mutex;
std::vector<AtExitEntry> g_atexit;

int BIONIC_SYSV CxaAtexit(void (BIONIC_SYSV* func)(void*), void* arg, void* dso) {
  if (dso == nullptr) gesher::elf::KeepResidentForAddress(reinterpret_cast<void*>(func));
  std::lock_guard<std::mutex> lock(g_atexit_mutex);
  g_atexit.push_back({func, arg, dso, nullptr});
  return 0;
}
void BIONIC_SYSV CxaFinalize(void* dso) {
  for (;;) {
    AtExitEntry e{};
    {
      std::lock_guard<std::mutex> lock(g_atexit_mutex);
      auto it = g_atexit.rbegin();
      while (it != g_atexit.rend() && dso != nullptr && it->dso != dso) ++it;
      if (it == g_atexit.rend()) break;
      e = *it;
      g_atexit.erase(std::next(it).base());
    }
    if (e.func) e.func(e.arg);
    if (e.plain) e.plain();
  }
  // bionic's __cxa_finalize: then the library's pthread_atfork handlers go
  // (__unregister_atfork), so its unload leaves none behind.
  if (dso != nullptr) UnregisterAtfork(dso);
}
int BIONIC_SYSV Atexit(void (BIONIC_SYSV* func)(void)) {
  gesher::elf::KeepResidentForAddress(reinterpret_cast<void*>(func));
  std::lock_guard<std::mutex> lock(g_atexit_mutex);
  g_atexit.push_back({nullptr, nullptr, nullptr, func});
  return 0;
}

// --- libdl (through the ELF loader) ----------------------------------------

thread_local std::string t_dlerror;
thread_local bool t_has_dlerror = false;

// dlopen: the platform's libraries the shim implements (libc.so,
// libEGL.so, libz.so, ... by name or by their /system/lib64 path) are handles
// of their own (extra_bionic.cc); an object already loaded is found by its
// soname; a bare name is looked up, as an app's linker namespace does, in the
// directories app libraries came from and $LD_LIBRARY_PATH; a path is loaded.
bool Exists(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
std::string DirOf(const std::string& path) {
  size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string() : path.substr(0, slash == 0 ? 1 : slash);
}
// GESHER_TRACE_DL: each dlopen and its outcome, and each dlsym that finds
// nothing, on stderr (an app's log): what a library looked for and lacked.
bool TraceDl() {
  static const bool on = std::getenv("GESHER_TRACE_DL") != nullptr;
  return on;
}
// android_dlopen_ext's android_dlextinfo (<android/dlext.h>, LP64: 0x30
// bytes). A guest arm64 caller's pointer reaches the shim unchanged and the
// layout is the same.
struct AndroidDlextinfo {
  uint64_t flags;
  void* reserved_addr;
  size_t reserved_size;
  int relro_fd;
  int library_fd;
  int64_t library_fd_offset;
  void* library_namespace;
};
static_assert(sizeof(AndroidDlextinfo) == 0x30, "android_dlextinfo is 0x30 bytes on LP64");
static_assert(offsetof(AndroidDlextinfo, reserved_size) == 0x10, "android_dlextinfo layout");
static_assert(offsetof(AndroidDlextinfo, relro_fd) == 0x18, "android_dlextinfo layout");
static_assert(offsetof(AndroidDlextinfo, library_fd_offset) == 0x20, "android_dlextinfo layout");
static_assert(offsetof(AndroidDlextinfo, library_namespace) == 0x28, "android_dlextinfo layout");
constexpr uint64_t kDlextReservedAddress = 0x1;
constexpr uint64_t kDlextReservedAddressHint = 0x2;
constexpr uint64_t kDlextWriteRelro = 0x4;
constexpr uint64_t kDlextUseRelro = 0x8;
constexpr uint64_t kDlextUseLibraryFd = 0x10;
constexpr uint64_t kDlextUseLibraryFdOffset = 0x20;
constexpr uint64_t kDlextForceLoad = 0x40;
constexpr uint64_t kDlextUseNamespace = 0x200;
constexpr uint64_t kDlextReservedAddressRecursive = 0x400;
constexpr uint64_t kDlextValidFlags = kDlextReservedAddress | kDlextReservedAddressHint |
    kDlextWriteRelro | kDlextUseRelro | kDlextUseLibraryFd | kDlextUseLibraryFdOffset |
    kDlextForceLoad | kDlextUseNamespace | kDlextReservedAddressRecursive;
// Valid flags this loader does not implement: a call with any of them fails
// with a dlerror naming them, even for a library already loaded, instead of
// loading or returning the library without what they ask. FORCE_LOAD is not
// among them: it only asks not to reuse a loaded library of the same file,
// which matters only when one is loaded (DlOpenImpl).
constexpr uint64_t kDlextUnsupportedFlags = kDlextWriteRelro | kDlextUseRelro |
    kDlextUseLibraryFd | kDlextUseLibraryFdOffset | kDlextUseNamespace |
    kDlextReservedAddressRecursive;

void* DlOpenFail(const std::string& message) {
  t_dlerror = "dlopen failed: " + message;
  t_has_dlerror = true;
  return nullptr;
}
void* DlOpenUnsupported(uint64_t flags) {
  char message[96];
  std::snprintf(message, sizeof(message),
                "android_dlopen_ext: extended flags 0x%llx are not supported",
                static_cast<unsigned long long>(flags));
  return DlOpenFail(message);
}

void* DlOpenImpl(const char* filename, const AndroidDlextinfo* ext, int flags);
void* BIONIC_SYSV DlOpen(const char* filename, int flags) {
  void* handle = DlOpenImpl(filename, nullptr, flags);
  if (TraceDl()) {
    std::fprintf(stderr, "gesher dl: dlopen(\"%s\", flags=0x%x) = %s%s%s\n",
                 filename ? filename : "(null)", static_cast<unsigned>(flags),
                 handle ? "ok" : "null", handle ? "" : ": ", handle ? "" : t_dlerror.c_str());
  }
  return handle;
}
// android_dlopen_ext: dlopen with bionic's extended options (<android/dlext.h>).
// RESERVED_ADDRESS and RESERVED_ADDRESS_HINT load the library into the
// caller's reservation (LoadOptions::reserved_addr); the other valid flags
// are not implemented and fail the call (kDlextUnsupportedFlags).
void* BIONIC_SYSV AndroidDlOpenExt(const char* filename, int flags,
                                   const AndroidDlextinfo* ext) {
  void* handle = DlOpenImpl(filename, ext, flags);
  if (TraceDl()) {
    std::fprintf(stderr,
                 "gesher dl: android_dlopen_ext(\"%s\", flags=0x%x, extinfo flags=0x%llx, "
                 "reserved_addr=%p, reserved_size=0x%zx) = %s%s%s\n",
                 filename ? filename : "(null)", static_cast<unsigned>(flags),
                 ext ? static_cast<unsigned long long>(ext->flags) : 0ULL,
                 ext ? ext->reserved_addr : nullptr, ext ? ext->reserved_size : size_t{0},
                 handle ? "ok" : "null", handle ? "" : ": ", handle ? "" : t_dlerror.c_str());
  }
  return handle;
}
void* DlOpenImpl(const char* filename, const AndroidDlextinfo* ext, int flags) {
  constexpr int kValidFlags = RTLD_NOW | RTLD_LAZY | RTLD_LOCAL | RTLD_GLOBAL |
                              RTLD_NODELETE | RTLD_NOLOAD;
  if ((flags & ~kValidFlags) != 0) {
    char message[64];
    std::snprintf(message, sizeof(message), "invalid flags to dlopen: %x",
                  static_cast<unsigned>(flags));
    return DlOpenFail(message);
  }
  if (ext != nullptr) {
    char message[160];
    if ((ext->flags & ~kDlextValidFlags) != 0) {
      std::snprintf(message, sizeof(message), "invalid extended flags to android_dlopen_ext: 0x%llx",
                    static_cast<unsigned long long>(ext->flags));
      return DlOpenFail(message);
    }
    if ((ext->flags & kDlextUseLibraryFd) == 0 && (ext->flags & kDlextUseLibraryFdOffset) != 0) {
      std::snprintf(message, sizeof(message),
                    "invalid extended flag combination (ANDROID_DLEXT_USE_LIBRARY_FD_OFFSET "
                    "without ANDROID_DLEXT_USE_LIBRARY_FD): 0x%llx",
                    static_cast<unsigned long long>(ext->flags));
      return DlOpenFail(message);
    }
    if ((ext->flags & kDlextUseNamespace) != 0 && ext->library_namespace == nullptr) {
      return DlOpenFail("ANDROID_DLEXT_USE_NAMESPACE is set but extinfo->library_namespace is null");
    }
    // Not implemented (nothing here creates a linker namespace either): fail
    // before any lookup, so a library already loaded is not returned as if
    // the flags had been honoured.
    if ((ext->flags & kDlextUnsupportedFlags) != 0) {
      return DlOpenUnsupported(ext->flags & kDlextUnsupportedFlags);
    }
  }
  if (filename == nullptr) return reinterpret_cast<void*>(-2);  // the "main program"
  // FORCE_LOAD only skips bionic's match of an already-loaded library by its
  // file (inode); a bare name is still found by soname first
  // (find_loaded_library_by_soname ignores paths). The loader checks the
  // identity of the opened file before rejecting an unsupported second copy.
  const bool force_load = ext != nullptr && (ext->flags & kDlextForceLoad) != 0;
  // Only RTLD_NODELETE (or the object's DF_1_NODELETE) keeps a library loaded
  // past its last dlclose, as in bionic; RTLD_GLOBAL does not.
  const bool keep_resident = (flags & RTLD_NODELETE) != 0;
  gesher::elf::LoadOptions options;
  options.reject_loaded_file = force_load;
  options.no_load = (flags & RTLD_NOLOAD) != 0;
  options.keep_resident = keep_resident;
  if (ext != nullptr && (ext->flags & (kDlextReservedAddress | kDlextReservedAddressHint)) != 0) {
    options.use_reserved = true;
    options.reserved_addr = ext->reserved_addr;
    options.reserved_size = ext->reserved_size;
    // RESERVED_ADDRESS wins when both are set, as in bionic.
    options.reserved_hint = (ext->flags & kDlextReservedAddress) == 0;
  }
  // "base.apk!/lib/x86_64/libfoo.so": a library stored in the APK, as bionic
  // opens it (zip_library.cc), known by that path, not by its base name. Its
  // DT_NEEDED are looked up in the app's library directories. RTLD_NOLOAD
  // finds only one already loaded; FORCE_LOAD of one already loaded fails,
  // as for any path below (this loader cannot load a second copy).
  if (IsZipLibraryPath(filename)) {
    gesher::elf::LoadOptions zip_options = options;
    zip_options.search_paths = LibraryDirectories();
    ZipLibraryMode mode = force_load ? ZipLibraryMode::kForceLoad : ZipLibraryMode::kLoad;
    if (options.no_load) {
      mode = force_load ? ZipLibraryMode::kForceNoLoad : ZipLibraryMode::kNoLoad;
    }
    gesher::elf::Library* lib = nullptr;
    std::string error;
    switch (LoadZipLibrary(filename, zip_options, mode, &lib, &error)) {
      case ZipLibraryResult::kNotHandled: break;
      case ZipLibraryResult::kLoaded: return lib;
      case ZipLibraryResult::kFailed: return DlOpenFail(error);
      case ZipLibraryResult::kAlreadyLoaded: return DlOpenUnsupported(kDlextForceLoad);
    }
  }
  const bool by_path = std::strpbrk(filename, "/\\") != nullptr;
  if (void* platform = PlatformLibraryHandle(filename)) {
    if (force_load && by_path) return DlOpenUnsupported(kDlextForceLoad);
    return platform;
  }
  if (!by_path) {
    if (auto* existing = gesher::elf::OpenLoaded(filename, keep_resident)) return existing;
  }
  std::string path = filename;
  std::vector<std::string> dirs = LibraryDirectories();
  if (!by_path) {
    path.clear();
    for (const std::string& d : dirs) {
      if (Exists(d + "/" + filename)) {
        path = d + "/" + filename;
        break;
      }
    }
    if (path.empty()) {
      t_dlerror = std::string("dlopen failed: library \"") + filename + "\" not found";
      t_has_dlerror = true;
      return nullptr;
    }
  }
  std::string dir = DirOf(path);
  if (!dir.empty()) options.search_paths.push_back(dir);
  for (const std::string& d : dirs) options.search_paths.push_back(d);
  std::string error;
  gesher::elf::Library* lib = gesher::elf::Load(path.c_str(), &error, options);
  if (lib == nullptr) {
    t_dlerror = "dlopen failed: " + error;
    t_has_dlerror = true;
  } else if (!options.no_load && !dir.empty()) {
    NoteLibraryDirectory(dir);
  }
  return lib;
}
// dlsym: the shim's own symbols stand in for the libraries it implements, as
// bionic's search reaches libc.so & co. through a library's dependencies.
void* BIONIC_SYSV DlSym(void* handle, const char* symbol) {
  void* p = nullptr;
  if (symbol == nullptr) {
    t_dlerror = "dlsym: null symbol name";
    t_has_dlerror = true;
    return nullptr;
  }
  if (IsPlatformLibraryHandle(handle)) {
    p = LookupBionicSymbol(symbol);
  } else if (handle == nullptr || handle == reinterpret_cast<void*>(-1) ||
             handle == reinterpret_cast<void*>(-2)) {
    // RTLD_DEFAULT is 0 and RTLD_NEXT -1 on bionic LP64; -2 is dlopen(NULL).
    p = gesher::elf::LookupGlobal(symbol);
    if (p == nullptr) p = LookupBionicSymbol(symbol);
  } else {
    p = gesher::elf::Lookup(static_cast<gesher::elf::Library*>(handle), symbol);
    if (p == nullptr) p = LookupBionicSymbol(symbol);
  }
  if (p == nullptr) {
    t_dlerror = std::string("undefined symbol: ") + symbol;
    t_has_dlerror = true;
    if (TraceDl()) std::fprintf(stderr, "gesher dl: dlsym(%p, \"%s\") = null\n", handle, symbol);
  }
  return p;
}
int BIONIC_SYSV DlClose(void* handle) {
  if (handle == reinterpret_cast<void*>(-2) || IsPlatformLibraryHandle(handle)) return 0;
  if (gesher::elf::Close(static_cast<gesher::elf::Library*>(handle))) return 0;
  t_dlerror = "dlclose: invalid or closed handle";
  t_has_dlerror = true;
  if (TraceDl()) {
    std::fprintf(stderr, "gesher dl: dlclose(%p) = -1: %s\n", handle, t_dlerror.c_str());
  }
  return -1;
}
const char* BIONIC_SYSV DlError() {
  if (!t_has_dlerror) return nullptr;
  t_has_dlerror = false;
  return t_dlerror.c_str();
}

struct BionicDlInfo {
  const char* dli_fname;
  void* dli_fbase;
  const char* dli_sname;
  void* dli_saddr;
};
// dladdr and dl_iterate_phdr name an object by its file's path, as bionic does
// (soinfo::get_realpath): apps derive the paths of their other libraries from
// it (Gecko's FFVPXRuntimeLinker opens libmozavcodec.so next to libmozglue.so).
int BIONIC_SYSV DlAddr(const void* addr, BionicDlInfo* info) {
  gesher::elf::AddressInfo ai;
  if (!gesher::elf::FindAddress(addr, &ai)) return 0;
  info->dli_fname = ai.path;
  info->dli_fbase = ai.base;
  info->dli_sname = ai.symbol;
  info->dli_saddr = ai.symbol_addr;
  return 1;
}

// bionic's struct dl_phdr_info (link.h, LP64).
struct BionicPhdrInfo {
  uint64_t dlpi_addr;
  const char* dlpi_name;
  const void* dlpi_phdr;
  uint16_t dlpi_phnum;
  uint64_t dlpi_adds;
  uint64_t dlpi_subs;
  uint64_t dlpi_tls_modid;
  void* dlpi_tls_data;
};
int BIONIC_SYSV DlIteratePhdr(int (BIONIC_SYSV* cb)(BionicPhdrInfo*, size_t, void*), void* data) {
  return gesher::elf::ForEachLoaded([&](const gesher::elf::PhdrInfo& in) {
    BionicPhdrInfo info{};
    info.dlpi_addr = in.addr;
    info.dlpi_name = in.path;
    info.dlpi_phdr = in.phdr;
    info.dlpi_phnum = in.phnum;
    info.dlpi_adds = in.adds;
    info.dlpi_subs = in.subs;
    info.dlpi_tls_modid = in.tls_modid;
    info.dlpi_tls_data = nullptr;
    return cb(&info, sizeof(info), data);
  });
}

// syscall(2), for what libc++/libc++abi use it for: futex waits and wakes
// (static-local guards, std::atomic::wait), gettid and anonymous files. A variadic call passes
// the arguments in the same registers as this fixed signature reads.
int64_t BIONIC_SYSV Syscall(int64_t nr, int64_t a1, int64_t a2, int64_t a3, int64_t a4,
                            int64_t a5, int64_t a6) {
  constexpr int64_t kSysGettid = 186, kSysFutex = 202;
  if (nr == kSysGettid || nr == 178 /* ARM64 gettid */) return gettid();
  if (nr == 319 /* x86_64 memfd_create */ || nr == 279 /* ARM64 memfd_create */)
    return memfd_create(reinterpret_cast<const char*>(a1), static_cast<unsigned>(a2));
  int64_t timerfd_result;
  if (DispatchTimerfdSyscall(nr, a1, a2, a3, a4, &timerfd_result)) return timerfd_result;
  if (nr != kSysFutex && nr != 98 /* ARM64 futex */) {
    // Any other x86-64 system call, as a raw `syscall` instruction makes it
    // (syscall_bionic.cc): the kernel's -errno becomes errno.
    const int64_t args[6] = {a1, a2, a3, a4, a5, a6};
    int64_t r = RawSyscallX64(nr, args);
    if (r < 0 && r > -4096) {
      errno = static_cast<int>(-r);
      return -1;
    }
    return r;
  }
  int op = static_cast<int>(a2);
  int command = op & FUTEX_CMD_MASK;
  // FUTEX_LOCK_PI/LOCK_PI2 block like a wait (absolute timeout) and Linux
  // restarts them after any signal handler.
  const bool pi_lock = command == FUTEX_LOCK_PI || command == FUTEX_LOCK_PI2;
  const timespec* host_timeout = reinterpret_cast<const timespec*>(a4);
  timespec converted{};
  if ((command == FUTEX_WAIT || command == FUTEX_WAIT_BITSET || pi_lock) && a4 != 0) {
    auto* guest = reinterpret_cast<const LinuxTimespec*>(a4);
    // Validate while nanoseconds are still 64-bit; narrowing first accepts
    // values such as 2^32 and changes Android's error/expected-value ordering.
    if (guest->tv_sec < 0 || guest->tv_nsec < 0 || guest->tv_nsec >= 1000000000)
      return errno = kEINVAL, -1;
    converted.tv_sec = guest->tv_sec;
    converted.tv_nsec = static_cast<long>(guest->tv_nsec);
    host_timeout = &converted;
  }
  if (command != FUTEX_WAIT && command != FUTEX_WAIT_BITSET && !pi_lock) {
    return ::syscall(SYS_futex, reinterpret_cast<volatile int*>(a1), op,
                     static_cast<int>(a3), host_timeout,
                     reinterpret_cast<volatile int*>(a5), static_cast<int>(a6));
  }
  // A signal another thread directs at this one interrupts the wait, as on
  // Linux: its handler runs here; then an untimed wait restarts if every
  // handler that ran has SA_RESTART, and a timed one fails with EINTR (the
  // kernel's -ERESTART_RESTARTBLOCK ignores SA_RESTART). An interruption that
  // ran no handler restarts (a relative timeout counts from the start).
  const bool relative = command == FUTEX_WAIT && host_timeout != nullptr;
  const __int128 deadline = relative ? MonotonicNanos() +
      static_cast<__int128>(converted.tv_sec) * 1000000000 + converted.tv_nsec : 0;
  for (;;) {
    ::gesher_futex_interrupt* cell = AttachSignalInterrupt();
    long r = ::syscall(SYS_futex, reinterpret_cast<volatile int*>(a1), op,
                       static_cast<int>(a3), host_timeout,
                       reinterpret_cast<volatile int*>(a5), static_cast<int>(a6));
    const int error = errno;
    if (cell == nullptr) {
      errno = error;
      return r;
    }
    DetachSignalInterrupt();
    // Also after a wake or timeout: a wake can overtake an interrupt request,
    // and the signal it was for must not wait for some later delivery point.
    const int ran = DeliverAfterInterrupt();
    if (r != -1 || error != EINTR) {
      errno = error;
      return r;
    }
    if (pi_lock) continue;
    if (ran == kHandlersWithoutRestart || (ran != kNoHandler && host_timeout != nullptr)) {
      return errno = kEINTR, -1;
    }
    if (relative) {
      const __int128 left = deadline - MonotonicNanos();
      if (left <= 0) return errno = kETIMEDOUT, -1;
      converted.tv_sec = static_cast<time_t>(left / 1000000000);
      converted.tv_nsec = static_cast<long>(left % 1000000000);
    }
  }
}

void ReportUnresolved(const char* name) {
  std::fprintf(stderr, "gesher bionic: the .so called '%s', which the bionic shim lacks\n", name);
  std::fflush(stderr);
}

}  // namespace

// --- shared helpers (shim_internal.h) ---------------------------------------

LinuxTimespec RealtimeNow() {
  FILETIME ft;
  GetSystemTimePreciseAsFileTime(&ft);
  int64_t t = ((static_cast<int64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) -
              116444736000000000LL;  // 1601 -> 1970, in 100 ns
  return {t / 10000000, (t % 10000000) * 100};
}

uint32_t MillisUntil(const LinuxTimespec* abstime, bool monotonic) {
  __int128 now_ns;
  if (monotonic) {
    now_ns = MonotonicNanos();
  } else {
    LinuxTimespec now = RealtimeNow();
    now_ns = static_cast<__int128>(now.tv_sec) * 1000000000 + now.tv_nsec;
  }
  __int128 then_ns = static_cast<__int128>(abstime->tv_sec) * 1000000000 + abstime->tv_nsec;
  if (then_ns <= now_ns) return 0;
  __int128 ms = (then_ns - now_ns + 999999) / 1000000;
  return ms > 0x7ffffffe ? 0x7ffffffe : static_cast<uint32_t>(ms);
}

void BIONIC_SYSV GcovStub() {}

void RegisterLibc(SymbolTable& t) {
  // Memory.
  ENTRY("malloc", Malloc);
  ENTRY("free", Free);
  ENTRY("calloc", Calloc);
  ENTRY("realloc", Realloc);
  ENTRY("reallocarray", Reallocarray);
  ENTRY("posix_memalign", PosixMemalign);
  ENTRY("memalign", Memalign);
  ENTRY("aligned_alloc", AlignedAllocC11);
  ENTRY("malloc_usable_size", MallocUsableSize);
  ENTRY("mallinfo", Mallinfo);
  ENTRY("mallopt", Mallopt);
  // mem/str.
  SELF(memcpy);
  SELF(memmove);
  SELF(memset);
  SELF(memcmp);
  ENTRY("memchr", Memchr);
  ENTRY("memmem", Memmem);
  SELF(strlen);
  SELF(strnlen);
  SELF(strcmp);
  SELF(strncmp);
  SELF(strcoll);
  SELF(strcpy);
  SELF(strncpy);
  SELF(strcat);
  SELF(strncat);
  ENTRY("strchr", Strchr);
  ENTRY("strrchr", Strrchr);
  ENTRY("strstr", Strstr);
  ENTRY("strpbrk", Strpbrk);
  SELF(strspn);
  SELF(strcspn);
  ENTRY("strdup", Strdup);
  ENTRY("strndup", Strndup);
  ENTRY("strlcpy", Strlcpy);
  ENTRY("strlcat", Strlcat);
  ENTRY("strtok_r", StrtokR);
  ENTRY("strerror", Strerror);
  ENTRY("strerror_r", StrerrorR);
  ENTRY("__gnu_strerror_r", Strerror);
  ENTRY("strcasecmp", Strcasecmp);
  ENTRY("strncasecmp", Strncasecmp);
  ENTRY("strtol", Strtol);
  ENTRY("strtoul", Strtoul);
  ENTRY("strtoll", Strtol);
  ENTRY("strtoull", Strtoul);
  ENTRY("strtoimax", Strtol);
  ENTRY("strtoumax", Strtoul);
  ENTRY("strtod", WRAPS(double (*)(const char*, char**), ::strtod));
  ENTRY("strtof", WRAPS(float (*)(const char*, char**), ::strtof));
  SELF(atoi);
  ENTRY("atol", Atol);
  ENTRY("atoll", Atol);
  ENTRY("atof", WRAPS(double (*)(const char*), ::atof));
  ENTRY("abs", WRAPS(int (*)(int), ::abs));
  ENTRY("labs", Labs);
  ENTRY("llabs", Labs);
  // ctype.
  SELF(isalpha);
  SELF(isdigit);
  SELF(isalnum);
  SELF(isspace);
  SELF(isupper);
  SELF(islower);
  SELF(isxdigit);
  SELF(isprint);
  SELF(ispunct);
  SELF(iscntrl);
  SELF(isgraph);
  SELF(toupper);
  SELF(tolower);
  // FORTIFY.
  ENTRY("__memcpy_chk", MemcpyChk);
  ENTRY("__memmove_chk", MemmoveChk);
  ENTRY("__memset_chk", MemsetChk);
  ENTRY("__strlen_chk", StrlenChk);
  ENTRY("__strcpy_chk", StrcpyChk);
  ENTRY("__strcat_chk", StrcatChk);
  ENTRY("__strncpy_chk", StrncpyChk);
  ENTRY("__strncpy_chk2", StrncpyChk2);
  ENTRY("__strncat_chk", StrncatChk);
  ENTRY("__strchr_chk", StrchrChk);
  ENTRY("__strrchr_chk", StrrchrChk);
  ENTRY("__strlcpy_chk", StrlcpyChk);
  ENTRY("__strlcat_chk", StrlcatChk);
  // Sorting.
  ENTRY("qsort", Qsort);
  ENTRY("bsearch", Bsearch);
  // Process and environment.
  ENTRY("__errno", Errno);
  ENTRY("abort", Abort);
  ENTRY("exit", Exit);
  ENTRY("_exit", UnderscoreExit);
  ENTRY("_Exit", UnderscoreExit);
  ENTRY("__assert2", Assert2);
  ENTRY("__assert", Assert);
  ENTRY("android_set_abort_message", SetAbortMessage);
  ENTRY("getenv", Getenv);
  ENTRY("setenv", Setenv);
  ENTRY("unsetenv", Unsetenv);
  ENTRY("putenv", Putenv);
  ENTRY("getpid", Getpid);
  ENTRY("gettid", Gettid);
  ENTRY("getpagesize", Getpagesize);
  ENTRY("rand", Rand);
  ENTRY("srand", Srandom);
  ENTRY("random", Random);
  ENTRY("srandom", Srandom);
  ENTRY("initstate", Initstate);
  ENTRY("setstate", Setstate);
  ENTRY("lrand48", Random);
  ENTRY("srand48", Srandom);
  ENTRY("arc4random", ArcRandom);
  ENTRY("arc4random_buf", ArcRandomBuf);
  ENTRY("arc4random_uniform", ArcRandomUniform);
  // Time.
  ENTRY("clock_gettime", ClockGettime);
  ENTRY("clock_getres", ClockGetres);
  ENTRY("gettimeofday", Gettimeofday);
  ENTRY("time", Time);
  ENTRY("nanosleep", Nanosleep);
  ENTRY("usleep", Usleep);
  ENTRY("sleep", SleepSeconds);
  ENTRY("clock", Clock);
  // fd-level files.
  ENTRY("open", Open);
  ENTRY("open64", Open);
  ENTRY("__open_2", Open);
  ENTRY("creat", Creat);
  ENTRY("creat64", Creat);
  ENTRY("close", Close);
  ENTRY("read", Read);
  ENTRY("write", Write);
  ENTRY("pread", Pread);
  ENTRY("pread64", Pread);
  ENTRY("pwrite", Pwrite);
  ENTRY("pwrite64", Pwrite);
  ENTRY("lseek", Lseek);
  ENTRY("lseek64", Lseek);
  ENTRY("access", Access);
  ENTRY("mkdir", Mkdir);
  ENTRY("dup", Dup);
  ENTRY("dup2", Dup2);
  ENTRY("isatty", Isatty);
  ENTRY("stat", Stat);
  ENTRY("stat64", Stat);
  ENTRY("lstat", Lstat);
  ENTRY("lstat64", Lstat);
  ENTRY("fstat", Fstat);
  ENTRY("fstat64", Fstat);
  ENTRY("ftw", Ftw);
  ENTRY("ftw64", Ftw);
  ENTRY("nftw", Nftw);
  ENTRY("nftw64", Nftw);
  ENTRY("mmap", Mmap);
  ENTRY("mmap64", Mmap);
  ENTRY("munmap", Munmap);
  ENTRY("mprotect", Mprotect);
  ENTRY("mremap", Mremap);
  // libm (forwarded to the CRT; overloads selected by signature).
  MATH(sin); MATH(cos); MATH(tan); MATH(asin); MATH(acos); MATH(atan);
  MATH(sinh); MATH(cosh); MATH(tanh); MATH(exp); MATH(exp2); MATH(log);
  MATH(log10); MATH(log2); MATH(log1p); MATH(expm1); MATH(sqrt); MATH(cbrt);
  MATH(floor); MATH(ceil); MATH(round); MATH(trunc); MATH(fabs); MATH(rint);
  MATH(nearbyint);
  MATH2(pow); MATH2(atan2); MATH2(fmod); MATH2(hypot); MATH2(fmin); MATH2(fmax);
  MATH2(copysign); MATH2(remainder);
  MATHF(sinf); MATHF(cosf); MATHF(tanf); MATHF(asinf); MATHF(acosf); MATHF(atanf);
  MATHF(expf); MATHF(logf); MATHF(log10f); MATHF(log2f); MATHF(sqrtf); MATHF(floorf);
  MATHF(ceilf); MATHF(roundf); MATHF(truncf); MATHF(fabsf); MATHF(tanhf); MATHF(exp2f);
  MATHF(rintf); MATHF(cbrtf);
  MATH2F(powf); MATH2F(atan2f); MATH2F(fmodf); MATH2F(hypotf); MATH2F(fminf);
  MATH2F(fmaxf); MATH2F(copysignf);
  ENTRY("ldexp", Ldexp);
  ENTRY("scalbn", Ldexp);
  ENTRY("ldexpf", Ldexpf);
  ENTRY("scalbnf", Ldexpf);
  ENTRY("frexp", Frexp);
  ENTRY("modf", Modf);
  ENTRY("sincos", Sincos);
  ENTRY("sincosf", Sincosf);
  ENTRY("lround", Lround);
  ENTRY("llround", Lround);
  ENTRY("lroundf", Lroundf);
  ENTRY("llroundf", Lroundf);
  ENTRY("lrint", Lrint);
  ENTRY("llrint", Lrint);
  ENTRY("lrintf", Lrintf);
  ENTRY("llrintf", Lrintf);
  ENTRY("lroundl", Llroundl);
  ENTRY("llroundl", Llroundl);
  ENTRY("nexttoward", Nexttoward);
  ENTRY("nexttowardf", Nexttowardf);
  ENTRY("__gesher_arm64_nexttoward", Arm64Nexttoward);
  ENTRY("__gesher_arm64_nexttowardf", Arm64Nexttowardf);
  // libdl.
  ENTRY("dlopen", DlOpen);
  ENTRY("android_dlopen_ext", AndroidDlOpenExt);
  ENTRY("dlsym", DlSym);
  ENTRY("dlvsym", DlSym);
  ENTRY("dlclose", DlClose);
  ENTRY("dlerror", DlError);
  ENTRY("dladdr", DlAddr);
  ENTRY("dl_iterate_phdr", DlIteratePhdr);
  // C runtime support.
  ENTRY("syscall", Syscall);
  ENTRY("__stack_chk_fail", StackChkFail);
  ENTRY("__stack_chk_guard", &g_stack_chk_guard);
  ENTRY("__cxa_atexit", CxaAtexit);
  ENTRY("__cxa_finalize", CxaFinalize);
  ENTRY("atexit", Atexit);
  ENTRY("__tls_get_addr", TlsGetAddr);
  ENTRY("__gcov_dump", GcovStub);
  ENTRY("__gcov_flush", GcovStub);
}

namespace {
// The core table's entries (libc, libdl, libm, liblog, libc++'s runtime: what
// Table() registers itself), before other libraries add theirs (GL, NDK
// media, ...): the arm64 libc.so image's functions (SetBionicSymbolLister below).
std::vector<std::pair<std::string, void*>>* g_core_symbols = nullptr;

SymbolTable& Table() {
  static SymbolTable* t = [] {
    auto* table = new SymbolTable();
    RegisterExtra(*table);  // first: the core files' definitions replace these
    RegisterLibc(*table);
    RegisterStdio(*table);
    RegisterPthread(*table);
    RegisterLocale(*table);
    RegisterPosix(*table);
    RegisterSocket(*table);
    RegisterDnsWire(*table);
    RegisterCxx(*table);
    RegisterSignal(*table);
    RegisterTime(*table);
    RegisterSyscall(*table);
    RegisterPtrace(*table);
    RegisterProcess(*table);  // last: it wraps entries already there
    g_core_symbols = new std::vector<std::pair<std::string, void*>>(table->begin(), table->end());
    return table;
  }();
  return *t;
}
}  // namespace

void* LookupBionicSymbol(const char* name) {
  auto& table = Table();
  auto it = table.find(name);
  return it != table.end() ? it->second : nullptr;
}

void AddBionicSymbol(const char* name, void* address) { Table()[name] = address; }

void InstallBionicShim() {
  Table();
  gesher::elf::SetBionicResolver([](const char* name) {
    // The arm64 stand-in libart.so's imports, only while it loads (ADR 0086).
    if (void* p = ResolveArtShimImport(name)) return p;
    return LookupBionicSymbol(name);
  });
  gesher::elf::SetBionicSymbolLister([](const std::function<void(const char*, void*)>& fn) {
    Table();  // builds g_core_symbols
    // Each name's current definition: a host program may replace one at
    // startup (the ELF runner's _exit and getauxval).
    for (const auto& entry : *g_core_symbols) {
      fn(entry.first.c_str(), LookupBionicSymbol(entry.first.c_str()));
    }
  });
  gesher::elf::SetUnresolvedHandler(ReportUnresolved);
  gesher::elf::SetRawSyscallHandler(RawSyscallX64);
  InstallSignalHook(false);
}

}  // namespace gesher::bionic

// fork (gesher/fork.h).
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::bionic::g_aligned_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::bionic::g_random_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::bionic::g_atexit_mutex);
