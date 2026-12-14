# arm64 translation (Phase 7)

Many Android apps ship their native code only for `arm64-v8a`. Gesher runs
x86-64 Android `.so` files natively (Phase 6, docs/native-libs.md); this track
runs **arm64-v8a** ones on x86-64 Windows by **translating** the guest AArch64
code, as Android's own native bridge (Houdini, Berberis) does. The decision and
the design are [ADR 0047](decisions/0047-arm64-translation.md).

## The pieces

- **The translator** is [dynarmic](https://github.com/yuzu-mirror/dynarmic)
  (0BSD; A64 frontend, x86-64 backend), pinned at commit
  `9d4582339990d4eae53f1dc7160686920fc2075c`. It lives in a **proxy DLL**,
  `gesher_arm64.dll` (`compat/arm64/dll/translator.cc`, `thunks.S`), whose one
  job is to run guest code and marshal the ABI. dalvikvm and the ELF loader do
  not link dynarmic; they `LoadLibrary` the DLL when they first meet an
  `EM_AARCH64` object (`compat/arm64/arm64_runtime.cc`). The interface is
  `compat/arm64/include/gesher/arm64_translator.h` (`gesher_arm64_init`).

- **The guest shares the host address space**: a guest `.so` is mapped like an
  x86-64 one and its virtual addresses are real host addresses, so the
  translator's memory accesses read and write host memory directly and no data
  is copied across the bridge. The host side built for Phase 6 (bionic shim,
  libandroid, EGL/GLES, the JNI proxies) is reused unchanged: the guest calls
  the very same System V entry points.

- **Guest → host**: each guest import is bound to a guest trampoline
  `SVC #n; RET`; the guest's call runs it, `CallSVC(n)` maps the guest's
  X0–X7/V0–V7 and stack arguments to System V (`gesher_call_host_sysv` in
  `thunks.S`), converting a `va_list` argument, and calls the host function.
  A host function the guest reaches as a plain pointer (dlsym, a host table)
  raises a no-execute fault in dynarmic and is called the same way. A few libc
  interfaces whose x86-64 layout differs get guest versions (`guest_libc.cc`).

- **Host → guest**: `host_entry(fn)` gives a System V x86-64 stub
  (`gesher_guest_entry_shim`) that enters the guest on the calling thread with a
  per-thread, per-nesting-depth `dynarmic::A64::Jit`, maps the System V
  arguments to AAPCS64, runs the guest until it returns to a sentinel X30, and
  returns X0/X1/V0/V1. A host call straight to a guest pointer faults (guest
  code is not executable) and the vectored handler resumes it at that stub.

- **Procedure call standard (AAPCS64 ↔ System V)**. The two bridges above do
  not know the signature of the function they call. They are right for what
  the two conventions place alike once X0–X5 are rdi–r9, X6/X7 the first two
  System V stack words, and V0–V7 are xmm0–xmm7:
  - integer and pointer arguments of 32 or 64 bits: guest → host the eight
    registers and the first 14 words of the guest's stack arguments (22
    arguments; the copy is a fixed window, `CallHost`), host → guest the
    six registers and the caller's stack words; `float`/`double` arguments
    up to eight;
  - 128-bit values in a V register, all 128 bits both ways: bionic's
    `long double` (IEEE binary128 on both ABIs) and vectors, as arguments
    and as results in V0;
  - results in X0, X0:X1 (a struct of two integers: `ldiv_t`), V0, and
    V0:V1 ↔ xmm0:xmm1 for two doubles (a `double complex`, a struct of two);
  - a struct of up to 16 bytes of integers by value that lies wholly within
    X0–X5 (rdi–r9), or wholly on the stack after X7.

  Where the conventions differ, a function needs its own entry:
  - printf-like functions called directly (`printf`, `fprintf`, `sprintf`,
    `snprintf`, `dprintf`, `asprintf`, the `__*_chk` forms, `wprintf`,
    `fwprintf`, `swprintf`, `syslog`, `__android_log_print`, `gzprintf`; the
    table in `guest_libc.cc`) are called as their `va_list` forms with a list
    over the guest's own X registers, V registers and stack
    (`AddVariadicFunction`): AAPCS64 overflows each register bank to the
    stack on its own, so the ninth `double` is on the stack while integer
    registers are free, where System V would read the seventh integer; a
    `long double` is a whole V register or a 16-byte-aligned stack slot; and
    any number of stack arguments is read in place. A guest `va_list` passed
    to a `v*` function is converted the same way, and `scanf`/`execl` take
    their pointer arguments from the list too;
  - an indirect result (x8): `mallinfo` has a guest stub that moves x8 to x0;
  - `nexttoward`, `lroundl` and the other functions of a `long double` need
    none: the whole V register reaches them;
  - a struct of more than 16 bytes by value (AAPCS64: a pointer to a copy;
    System V: on the stack): `AMediaCodec_setAsyncNotifyCallback` has a shim
    entry taking the pointer;
  - `struct stat`, `epoll_event`, `jmp_buf` and the other layouts that differ:
    the guest versions in `guest_libc.cc`.

  **Not handled** (no function the shim exports has such a signature today
  except the ones bridged above; each needs a signature-aware entry when one
  appears): a homogeneous aggregate of floats, or of three or four doubles or
  vectors, as an argument or result (AAPCS64: one V register per member;
  System V: packed, or in memory); a struct mixing integers and
  floating-point; any other indirect result or large struct by value;
  a 16-byte integer struct that starts in X5 (System V passes it in memory,
  and gives r9 to the next argument) or in X7 (System V expects it at the
  first stack word); a pair of 128-bit values returned in V0:V1 (two
  vectors, a `long double complex`: System V returns them in memory); an
  integer argument past the 22nd of a guest → host call (not copied: the
  callee reads its caller's frame, and nothing reports it, since the bridge
  cannot know the count); `bool`, `char` and `short` arguments whose
  callee relies on the caller having extended them to 32 bits (AAPCS64
  leaves the upper bits unspecified, x86-64 compilers extend at the call:
  no shim entry masks them);
  `__int128` arguments after an odd number of integer arguments (AAPCS64
  starts them at an even register); more than eight floating-point named
  arguments, or floating-point stack arguments before X6/X7 are used, in a
  function that is not in the printf table (`__android_log_buf_print` and
  `__android_log_assert`, whose `va_list` forms the shim does not export:
  `stdio_bionic.cc` is under a source qualification gate, so exporting them
  is a change of its own; and JNI's variadic
  `Call<Type>Method(env, obj, id, ...)` with more than eight `double`/`float`
  arguments, and a native method taking that many); and bionic's complex
  math functions, which the shim does not export at all.
  `arm64_smoke_test` section 5b sends 128-bit values, a pair of doubles, a
  pair of integers and twelve integers from the host through a guest function
  and back; `arm64_abi_test`'s `test_call_abi` calls the shim's functions of
  each handled class from compiled AAPCS64 code.
- **Faults** in guest code end the process with an Android-style
  `Fatal signal` report and exit status 128 + signal, never a hang.
- **Signals** are the shim's (`signal_bionic.cc`, docs/native-libs.md). A
  signal another thread queues for a guest thread (`pthread_kill`, `tgkill`,
  `tkill`) makes the translator stop that thread's guest code at its next
  block boundary (`gesher_arm64_interrupt_thread`, dynarmic `HaltExecution`)
  and run the shim's delivery there, below the live guest frames. A guest
  `SA_SIGINFO` handler's `ucontext_t` is Bionic's arm64 one, its
  `uc_mcontext` the kernel's `struct sigcontext` with an FPSIMD record, filled
  with the guest registers where the thread took the signal
  (`gesher_arm64_guest_context`): at a block boundary, or at the guest call of
  the host function it is in. Changes a handler makes to it are not applied;
  the FPCR/FPSR the handler leaves are (`gesher_arm64_guest_fp`), as
  sigreturn restores them. dynarmic checks for the stop when blocks link
  directly; its return-stack-buffer and fast-dispatch terminals do not, so a
  loop made only of indirect branches or returns, with no direct branch or
  host call in it, is not stopped until it leaves that loop.

- **The ELF loader** (`compat/elf`) maps `EM_AARCH64` objects with executable
  segments non-executable, applies the AArch64 relocations and TLS, and
  registers the code with the translator. x86-64 objects are unchanged.

- **Executables** (the exec track, ADR 0035): gesher-exec loads an arm64-v8a
  PIE like an x86-64 one, sees `ExecutableInfo::aarch64` and enters its
  `_start` through the translator (`run_program`, API version 2) with the
  Linux initial stack block copied to the top of the guest stack; bionic's
  `__libc_init`, `exit` and `getauxval` are gesher-exec's own, reached through
  trampolines. `exec_spawn` accepts EM_AARCH64, so ProcessBuilder runs arm64
  programs too.

- **Fastmem**: guest loads and stores are generated inline as host accesses
  at `[0 + vaddr]` (the shared address space) rather than a callback each;
  `GESHER_ARM64_FASTMEM=0` turns it off. Exclusives go through the CAS
  callbacks.

- **Exclusive monitor**: every live Jit (one per guest thread and nesting
  depth) has its own processor id in dynarmic's global monitor, from a free
  list (lowest id first; the monitor is sized for 4096 and its
  store-exclusive scan, patched, covers only the ids in use). Ids used to be a
  counter modulo 64: with more guest threads than that (WhatsApp has 100+)
  two Jits shared an id, and dynarmic keeps one reservation and one saved
  LDXR value per id, so a store-exclusive could succeed against the other
  thread's value and an update was lost (a corrupt lock word or counter; the
  smoke test's 128-thread LL/SC count lost 40-55% of its increments).
  The monitor's lock is one of 64 by address (patched): one spin lock for every
  exclusive access made each atomic operation of a guest with many busy
  threads wait for all the others (a Unity game's main thread spent a quarter
  of its time spinning on it beside its job workers).

- **LSE atomics** (FEAT_LSE: LD<op>/ST<op>, SWP, CAS, CASP; and LDAPR):
  dynarmic does not decode them, and AT_HWCAP does not offer
  HWCAP_ATOMICS, so code that checks (outline atomics) stays on the
  translated LL/SC paths. Code built for ARMv8.1 or later runs them anyway
  (Appdome's loader); dynarmic hands each to `InterpreterFallback`, which
  performs it as one sequentially consistent host atomic (LDAPR as an
  acquire load) and continues at PC+4. An access that crosses a 16-byte
  boundary is SIGBUS (BUS_ADRALN), as on Arm hardware with or without
  FEAT_LSE2. The monitor's store-exclusive compares values, so an LL/SC
  sequence another thread runs fails after such a write when the value
  changed, as after any plain store; unlike on hardware, a write that leaves
  the value it found (or an A-B-A pair) does not clear the reservation. The
  write wakes WFE waiters blocked on its granule. Each one leaves translated
  code, so it is slow, but correct.

- **Hints**: WFE waits for an event instead of being a no-op that turned a
  WFE spin-wait into a busy loop. An event is the thread's event register
  (SEVL, or a SEV since its last WFE) or its Jit's reservation in the
  monitor being clear (no LDXR before the WFE, or another thread's successful
  store-exclusive to the granule cleared it): WFE then returns at once. For
  the first ~1 ms of a wait it polls for one with pauses and yields; after
  that it blocks on the reservation granule's bucket (a 64-entry hashed
  table), which store-exclusives to that granule and SEV wake. A plain-store
  release (STLR) cannot wake it, so such a block lasts one timer tick
  (WaitOnAddress's 1 ms timeout is 1-16 ms at the default timer resolution).
  YIELD is a pause.
  `MRS CNTPCT_EL0` reads QPC with CNTFRQ_EL0 at its frequency (it read 0).
  If that frequency exceeds CNTFRQ_EL0's 32 bits, both use a 1 GHz scale;
  conversion uses a 128-bit intermediate so long-running hosts do not overflow.

- **vDSO** (`compat/arm64/arm64_vdso.cc`): when the translator loads, the
  arm64 runtime maps `linux-vdso.so.1` into the process, as arm64 Linux does
  for every process. It is one read-only page registered as guest code.
  - **What the image has:** an ET_DYN object linked at 0, with one PT_LOAD and
    a PT_DYNAMIC, a SysV hash, version definitions and section headers. It
    exports the arm64 kernel's symbols at `LINUX_2.6.39`:
    `__kernel_rt_sigreturn`, `__kernel_gettimeofday`, `__kernel_clock_gettime`
    and `__kernel_clock_getres`.
  - **What each function does:** each one is the system call that the
    kernel's own vDSO falls back to (`mov x8, #nr; svc #0; ret`). That makes
    it position-independent, so a copy runs too.
  - **Where it shows up:**
    - `getauxval(AT_SYSINFO_EHDR)` and `/proc/self/auxv` (first entry) give
      its address;
    - `/proc/self/maps` names it `[vdso]`;
    - from then on, `/proc/self/auxv` describes the translated CPU: AT_HWCAP
      and AT_HWCAP2 as `getauxval` reports them, and AT_PLATFORM `aarch64`.
      Before this, the file gave arm64 code the host's x86 CPUID bits.
  - **Why:** Appdome's loader (Clalit, #683) sizes a buffer from the vDSO's
    symbols. Without a vDSO the size was 0, and the loader went on with a
    failed `mmap`.

- **libc.so and the debug map** (`compat/arm64/arm64_libc.cc`, #683): on a
  device libc.so is arm64 code. Code finds a libc function in its symbol
  table and may patch the function's first instructions (an inline hook:
  Appdome, ShadowHook, Dobby, frida-gum). Gesher's libc is host code, so
  until now arm64 code found nothing to patch. When the translator loads, the
  arm64 runtime maps an arm64 `libc.so` image built in memory.
  - **What the image has:** an ET_DYN object linked at 0, with one PT_LOAD
    and a PT_DYNAMIC, DT_SONAME `libc.so`, a SysV hash and a dynamic symbol
    for each function of the shim's core table (libc, libdl, libm, liblog and
    libc++'s runtime; not the libraries other parts of the shim add, such as
    GL). Each symbol is a 32-byte thunk, long enough for an inline hook:
    - a copy of the translator's trampoline for the host function
      (`SVC #n; RET`; the translator dispatches by the number alone);
    - or, for a function the translator defines as guest code (`setjmp`,
      `longjmp`, `mallinfo`), `LDR X16, #8; BR X16` to it.
    Data symbols (`environ`, `__fe_dfl_env`, ...) and Gesher's own
    `__gesher_*` entry points are not in it. libc.so also carries libm's,
    libdl's, liblog's and libc++'s runtime functions, which the shim
    implements together: `dladdr` names libc.so for them, and a hooker that
    looks one up in `libm.so` by name does not find it there.
  - **Who gets the thunks:** arm64 objects' imports bind to them (the image
    is listed before every loaded arm64 object, and is searched after the
    importer's own dependencies, as before the shim was). arm64 `dlsym` of a
    libc function returns the thunk. A hook placed on a thunk therefore sees
    calls made through relocations, `dlsym` and the image's own symbol table.
    x86_64 code never binds to the image: `LookupGlobal`, name lookups and
    x86_64 relocations skip it. `dl_iterate_phdr` and `dladdr` list it for
    every caller, as they list arm64 libraries.
  - **Where it shows up:** `dl_iterate_phdr` and `dladdr` report it as
    `/apex/com.android.runtime/lib64/bionic/libc.so`, and `/proc/self/maps`
    names its pages by that path (with their offset in the image). The data
    it describes (headers, hash, symbols) is read-only. A guest `mprotect`
    can make its pages writable, and writes to them retranslate as for any
    guest code.
  - **The main program and the debug map:** bionic's dynamic linker keeps
    an `r_debug` whose `r_map` lists every loaded object. Code finds it from
    `AT_PHDR` through the program's `PT_DYNAMIC` and `DT_DEBUG`. The arm64
    runtime maps one page of program headers (an ELF header, PT_PHDR, a
    PT_LOAD and a PT_DYNAMIC with DT_DEBUG). `/proc/self/auxv` and arm64
    code's `getauxval` give it as AT_PHDR, AT_PHENT and AT_PHNUM in arm64
    processes, and `dladdr` reports it under the executable's path
    (AT_EXECFN). The loader keeps the list:
    the program, libc.so, then each arm64 library in load order. Entries are
    added when a library is published and removed when it is unloaded, under
    the loader lock. Readers walk the list without a lock, as on bionic. An
    unlinked entry is kept for reuse, never freed, so a reader still on it
    reads valid memory. Each entry is allocated before the load is
    published. `r_brk` is a `RET` in the program page. No debugger
    attaches to it, so the loader does not call it.
  - **Limits:** the image has no symbol versions, GNU hash or section
    headers, and no file on disk at its path, so a reader that opens the
    file finds nothing. In an ELF-runner program (`gesher-exec --elf`), the
    debug map and `/proc/self/auxv` describe the program page, not the arm64
    executable itself, whose own DT_DEBUG stays 0. The program's
    `getauxval(AT_PHDR)` still gives its own headers. As for every arm64
    library, `/proc/self/maps` shows the image's code without `x`: the host
    pages are not executable, and the translator runs them.

- **Instruction cache**: a guest's `IC IVAU` lines (CTR_EL0's IminLine,
  64 bytes) collect into a per-thread range that goes to every live Jit at
  the next `ISB` (`hook_isb`; `__builtin___clear_cache` ends with one), or
  before a line that does not extend it, a WFE/YIELD hint or the thread's
  next host call or syscall. A Jit running guest code on another thread halts
  at its next block boundary and drops the range, as `IC IVAU` is broadcast
  on ARM: a thread spinning in guest code sees the rewrite. Only a Jit that
  translated code from the range's pages gets it (each Jit records the pages
  it read code from), so a JIT's flushes of new code neither stop other
  threads' Jits nor build up in a paused one (an outer Jit under a blocking
  host call, a pooled Env's), which keeps its cache; past 256 ranges waiting
  for its next dispatch they go to it rounded to whole pages. dynarmic has no
  hook for `DSB`: a thread whose `IC IVAU` lines are followed by `DSB ISH`
  but no `ISB`, hint, host call or syscall (it spins in guest code waiting
  for another thread to run the new code) does not broadcast them until one
  of those; other threads keep running the old code until then.
  `__builtin___clear_cache` and ARM's documented sequence end with `ISB`.
  `IC IALLU`/`IC IALLUIS` are EL1-only and UNDEFINED at
  EL0: SIGILL. As a conservative choice (Linux does not guarantee it for a
  page that already ran), an `mprotect` that makes pages executable drops the
  translations of those that were writable or not executable before (an
  inline hook written RWX, then mapped R-X); a range that stays R-X keeps
  them. An executable `mmap` drops its whole range (a reused address).
  An `mprotect` that takes `PROT_EXEC` away makes the pages data: they
  leave the guest code regions with their translations, and a call there is
  SIGSEGV until the guest makes them executable again.
  A translation does not outlive the mapping it came from: `munmap`, the
  tail of a shrinking `mremap`, the source of a moving one and a `mmap` that
  is not executable (a `MAP_FIXED` data mapping, a `PROT_NONE` decommit) take
  their pages out of the guest code regions and drop every Jit's translations
  of them, so a call there is SIGSEGV as on a device, and whatever is mapped
  at the address next is run as what it is: host code as a host function, a
  library the loader maps there (`add_code` drops the range's translations
  too: a load into address space the guest reserved) as that library. A
  moved mapping keeps its protection: executable at its new address if it was
  at the old one, as are the pages an executable mapping grows by in place
  and a duplicate made with an old size of 0. `host_entry` stubs name an
  address, not its contents, and stay valid across these guest mapping calls
  (ART keeps a registered native method's while a packer remaps the method's
  text). They do not survive the loader withdrawing a library's code
  (`remove_code`: a rolled-back load, an unloaded library), which retires the
  stubs of its range.
  Only the affected pages' translations go; other code keeps its cache.
  dynarmic records each translated block's address range, and the ranges
  waiting to be invalidated, in boost::icl interval containers. Their
  `equal_range` and `add` take `std::map::lower_bound`/`upper_bound` of a
  range that several elements overlap, expecting the first and the one past
  the last of them; libc++ 23 (llvm-mingw) returns the first equivalent node
  its search meets. An invalidated range then dropped one of its blocks, and
  a block overlapping two recorded segments (a loop head inside an earlier
  block) was recorded in part, so guest code kept running after it was
  rewritten and flushed. The DLL, dynarmic included, is built with
  `_LIBCPP_ENABLE_LEGACY_TREE_LOWER_UPPER_BOUND` (`compat/arm64/dll/
  CMakeLists.txt`), which restores the search the containers rely on;
  `arm64_smoke_test` starts by checking them against a brute-force model
  (three overlapping blocks, then random ones), so a toolchain without the
  macro fails there. With it, every translation that overlaps an invalidated
  range is dropped (`arm64_smoke_test` 10f4 and 10f5, `arm64_abi_test`'s
  `test_partly_unmapped_code`).
  The guest's `mprotect`/`mmap`/`munmap`/`mremap` change the host mapping
  and this record as one step (one lock), so racing calls on the same pages
  cannot leave a writable page recorded as clean R-X.
  `arm64_abi_test`'s `test_rewritten_code`,
  `test_rewritten_code_other_thread` and `test_code_patched_under_callers`
  (a function rewritten version after version under three calling threads);
  `arm64_smoke_test`'s section 10 (address reuse by the loader, by host code
  and by the guest, with the host's mapping calls stood in by whole Windows
  allocations); `GESHER_ARM64_ABI_CRASH=ic-iallu` runs the SIGILL case and
  `unmapped-code`, `unmapped-svc` (the raw syscall) and `exec-removed` the
  SIGSEGV ones. Not covered: contents the kernel changes under an executable
  mapping without a mapping call the translator sees: `madvise` with
  `MADV_DONTNEED`, `MADV_FREE` or `MADV_REMOVE`, `fallocate(PUNCH_HOLE)` or
  `ftruncate` of a memfd that backs code (the translations stay until an
  `IC IVAU` or a protection change of those pages); `pkey_mprotect`, which
  the guest syscall table does not have (ENOSYS, so no protection changes
  behind the record); and the DSB-without-ISB case above.

- **Thread reuse**: the Env of an exited guest thread (its Jits with their
  translated code, guest stack and TLS block) is pooled, at most 8
  (`GESHER_ARM64_ENV_POOL=<n>`, 0 disables), and taken by the next new guest
  thread with a fresh TLS block and an empty stack. A parked Env's guest
  stack (8 MiB, committed) is decommitted below its guard pages and committed
  again on reuse (a failed commit frees the Env and makes a new one), so a
  pooled Env keeps only its code caches' commit.

- **Profiling**: `GESHER_ARM64_PROFILE=<ms>` samples every busy guest thread
  each 10 ms and reports, every `<ms>`, the live guest threads, Jits and Env
  creations/reuses, then each thread above a quarter of a core: guest -> host calls, raw syscalls (and the last number), exclusive
  loads/stores, store CAS failures and monitor refusals, hint instructions,
  WFE waits, `Run()` entries, and the hottest guest PCs (object+offset),
  host functions and host RIPs. A second line per thread gives the
  translator's own work for it, per second: guest code words read for
  translation (and the runs they came in, about the blocks translated),
  access violations the vectored handler saw on the thread and the acquire
  loads among them it completed, the translator's `VirtualQuery` calls, guest
  code-region lookups that missed the thread's cache (a shared lock), guest
  mapping calls that updated the code record, invalidations the thread
  broadcast and those that reached its Jits (with their pages), and whole
  code caches Gesher dropped (`JitCode::Clear`; dynarmic emptying a full
  cache by itself is not counted). `GESHER_ARM64_PROFILE_PC=1` also turns off
  block linking so the sampled PC is the current block's, not the last
  dispatched one (slower).

- **ABI selection**: `NativeLibs.abiFor` picks x86_64, else arm64-v8a; the
  installer extracts to `lib/arm64` and sets `primaryCpuAbi`; gesher-app logs
  the ABI; System.loadLibrary of an arm64 object logs
  `gesher arm64: <lib> is arm64-v8a: translated`.

## Building the DLL

`gesher_arm64.dll` is built by its own reusable workflow
(`.github/workflows/arm64.yml`) with the pinned llvm-mingw clang, like ANGLE's
DLLs (ADR 0018). The workflow clones dynarmic at the pinned commit and applies
two patches so its 2024-era vendored externals build with the 2026 llvm-mingw
clang (clang 23):

- **fmt**: `externals/fmt/include/fmt/base.h` — force `FMT_USE_CONSTEVAL 0`
  (fmt's `FMT_STRING` in its own sources trips a consteval-evaluation error on
  this clang); the bundled fmt is also replaced with 11.0.2, whose
  `fmt/ostream.h` does not include the removed libc++ `<__std_stream>` header.
- **mcl**: `externals/mcl/include/mcl/mp/typelist/lift_sequence.hpp` — the
  template-template parameter `template<class, T...> class` no longer matches
  `std::integer_sequence` on this clang; rewritten as
  `template<class VT, VT...> class`.

`compat/arm64/dll/patch-dynarmic-fpsr.py` then patches pinned dynarmic
sources (each file hash-checked against the pin): the FPSR corrections,
memory ones (ADR 0080) - the A64 fast dispatch table has 64Ki entries
(1 MiB per Jit instead of 16 MiB) and holds each descriptor's complement, so
the empty entry is zero: the table is its own VirtualAlloc, never filled
(clearing it decommits it) and only the entries a Jit uses become resident;
each Jit's code cache commits 4 MiB up front instead of 16 MiB; the constant
pool is no longer memset (fresh committed pages are zero; code space is
cleared only once reused after the prelude; it keeps its 2 MiB, now
commit-only until used) - the exclusive monitor's `SetActiveProcessorCount` (above),
and acquire loads: a fastmem LDAR/LDARH/LDARB/LDLAR is a plain x86 load instead
of dynarmic's `lock xadd [m], 0` (x86-TSO loads are acquires and ordered stores
stay `xchg`, so STLR followed by LDAR keeps its RCsc order). The locked form
took every acquire-loaded cache line exclusive, and faulted as a write on a
page the guest may only read (V8's read-only heap and R-X code, Dart's VM
isolate), where the vectored handler completed it; that handler path remains
for the 128-bit ordered load.

Boost headers (interval containers) are needed to build dynarmic; the workflow
fetches a pinned Boost. The DLL links the CRT and libunwind statically, so it
ships as a single file next to dalvikvm. Its license notice is installed as
`licenses/DYNARMIC-NOTICES.txt`.

## Performance

Measured on the CI runners (windows-2022/2025, 4 cores), printed as
`INFO  arm64 perf` by `tracks/47-arm64.ps1`:

| Workload | Translated | Native | Overhead |
|---|---|---|---|
| Register-only loop, 2·10⁸ iterations (smoke test, hand-written A64) | ~310 ms | ~62 ms | ×5.0 |
| Compiled C kernel: sieve, table CRC-32, LCG (`arm64_perf_kernel.h`, NDK -O2 vs. llvm-mingw -O2), 100 rounds | ~95 ms | ~26 ms | ×3.6 |

(ci `40213822267`, before fastmem; the first agent's ×1.3–1.6 compared against
a native loop with a `volatile` store per iteration.) dynarmic keeps guest
registers in memory between blocks and materialises NZCV, which a tight
compare-and-branch loop pays for on every iteration; compiled code with real
memory traffic fares better. The time includes translating each block once
(dynarmic caches translations per Jit). Fastmem (inline guest memory
accesses) took the kernel from ~×4.5 to ~×4.0 locally.

## Status and next steps

The FPCR-rounding slice of arm64-2 is verified in full ci 40451978087 at
49ade205, attempt 2, on both Windows runners, actual JNI/APK/native ELF
processes, installed input/uninstall and both required e2e suites. Real
dynarmic FPCR state supplies modes 0..3, preserves other bits, propagates
through nested callbacks and pthread inheritance, and restores native host
fenv. Host calls now leave Run and resume through a fresh dispatch. See
[ADR 0067](decisions/0067-arm64-2-fpcr-rounding.md) and the
[exact verification report](handoff/tracks/arm64-2-fpcr-verified.md).

The bounded sticky-FPSR slice is also verified in full ci 40498782924 at
8ec4bf3c (attempt 1, both zero suites, actual JNI/APK/ELF, package and both
ten-app e2e zeros). Five real flag operations preserve QC and pinned mask
0x9f across nesting/threads; eight scalar32/64 add/sub/mul/div status paths
match 10384 independent QEMU numeric/status cases, retaining cold controls
and native host fenv restoration. See the
[verified evidence and exact limits](handoff/tracks/arm64-2-fpsr.md).

Full environment/default-object ABI, traps, rounding-sensitive
host CRT/libm calls and the other arm64-2 contracts remain open. Native
compilation and fixtures are CI-only. The older implementation notes below
are historical observations, not permission to build or run locally.

_Last updated 2026-10-25 by the successor arm64 agent; branch `wip/arm64`._

### Review of the first implementation (this agent)

The first agent's ci `40196210581` hung both test jobs for hours: guest
store-exclusives always failed (dynarmic's default callbacks), so the first
guest atomic spun forever. Reproduced locally (the CI artifacts run on the
local machine; the DLL builds locally with llvm-mingw in a few minutes) and
fixed, with the other review findings: ADR 0047's "Revision" section lists
them all (crash path instead of re-run loops, DEP redirect to the host_entry
stub instead of running inside the VEH, xmm6-15 saved in the System V thunk,
stack arguments 7+, TCB slots, TLSDESC, JNI proxies per side, guest libc
differences, arch-filtered symbol binding, an honest overhead figure).

### Done and CI-verified (final: ci `40240210807` at 8d7bede, both runners; also ci `40217845117`, `40237320424`)

`tracks/47-arm64.ps1`, every line PASS on windows-2022 and windows-2025:

- `arm64: translator DLL round-trips (host<->guest, dynarmic)` (with LL/SC
  atomics from four threads)
- `arm64: a guest null dereference is a SIGSEGV crash report`, `... an
  undefined guest instruction is a SIGILL crash report`, `... a guest jump to
  no code is a SIGSEGV crash report`
- `arm64: loader runs a self-contained arm64-v8a .so`
- `arm64: an arm64-v8a libc/pthread .so runs its checks through the shim`
- `arm64: guest ABI (TLS, stack protector, setjmp, stat, epoll, syscall,
  atomics, va_list)`
- `arm64: System.load of an arm64-v8a .so; JNI both ways, Call*MethodV,
  nesting, an attached guest thread`
- `arm64: gesher-exec runs an arm64-v8a ELF executable (...)`, its exit
  statuses (3, 134, 139), and `ProcessBuilder runs an arm64-v8a ELF
  executable`
- `native libs: arm64: gesher-app runs nativeactivity-arm64.apk (only
  lib/arm64-v8a, translated): the ABI picked, ANativeActivity_onCreate, the
  glue thread, GLES 2 (glReadPixels, PrintWindow), AChoreographer, a click and
  a key through AInputQueue, an ANativeWindow_lock frame; WM_CLOSE finishes it`
- `INFO arm64 perf`: register loop ×3.7–4.2, compiled kernel ×2.0–2.3 (fastmem).

The arm64 workflow alone (run `40215298386`) ran the smoke test on both
runners too.

### e2e: TIC-80

TIC-80 1.01.00 (`com.nesbox.tic`, F-Droid versionCode 10100, MIT; its APK
ships native code only for arm64-v8a) is in tests/e2e/apps.json. In ci
`40237320424`: `libtic80.so` loads translated (`gesher arm64: libtic80.so is
arm64-v8a: translated`), SDL's JNI_OnLoad and its three `nativeSetupJNI`
natives run and call into ART, the window opens and the app closes cleanly
(exit code 0). It stays black because SDL draws into an `SDLSurface`, a
SurfaceView. The surfaces stage now supplies it: ci 40307919084 attempt 2
passes TIC-80 on both Windows runners (install, nonblank frame, input,
close/process exit), with 0 unexpected failures. Its knownFailure was removed.
On the way there, the DLL gained fallbacks for ~50 libc/libm functions the
shim lacks (sem_*, 32-bit wchar_t functions, acosh/erf/lgamma..., div,
getrusage, sched params), bound only when the shim has no such name.

### Not yet done

- A real arm64-only app now reaches its first frame in e2e (TIC-80,
  ci 40307919084 attempt 2); the remaining shim gaps above belong to the
  shim (compat/bionic) so x86_64 apps get them too.
- Guest JIT code (RWX pages the guest writes), and the signatures listed as not handled under "Procedure call
  standard" above (float HFAs, mixed and large aggregates, more than eight
  floating-point arguments outside the printf table).

### Dead ends ruled out

- **Berberis** (AOSP's native bridge): only riscv64 is implemented at
  android-16.0.0_r4; its arm64 guest would have to be written.
- **QEMU TCG user mode**: GPLv2, incompatible with ADR 0001.

### Local loop (no WSL, no AOSP)

Download a CI run's `windows-x64` and `arm64` artifacts into one directory,
build `gesher_arm64.dll` locally (llvm-mingw release for Windows, cmake and
ninja from pip, dynarmic/fmt/Boost fetched and patched as `arm64.yml` does),
copy it over, and run `arm64_smoke_test.exe` / `arm64_elf_test.exe <so> <dir>`.
Loader or shim changes still need CI (they are in the main build).
