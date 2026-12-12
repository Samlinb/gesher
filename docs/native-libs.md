# Native x86-64 libraries (Phase 6)

Wide/multibyte continuation: [ADR 0073](decisions/0073-native3-wide-character-abi.md)
and [native3-wide status](handoff/tracks/native3-wide.md) document the pinned
UTF/state, LP64 numeric, C collation and wide-time contracts. The independent
reference and compilation pass ci 40439801814; combined full ci 40439802052
at 7302b20, attempt 1, verifies both Windows suites, actual package and both
required e2e, including corrected per-ABI widths and current startup input.
Newer runtime clocks/ARM FPCR are in separate pending combined ci 40444486511.
Binary128 conversion and wide stdio/scanf stay open.

Many Android apps ship native code as ELF `.so` files built by the NDK for
Linux, under `lib/x86_64` in the APK. Windows cannot load them (`LoadLibrary`
wants PE), so Gesher loads them itself: an **ELF loader** maps the shared
object and links it against a **bionic shim** (libc/libm/libdl/liblog and the
common NDK libraries) built on gesher-base, so `System.loadLibrary` and JNI
work both ways.

This is the native-libraries track; its decisions are
[0014](decisions/0014-native-libs-fs-base.md) (%fs/TLS),
[0017](decisions/0017-native-libs-jni-bridge.md) (JNI),
[0020](decisions/0020-native-libs-libandroid.md) (libandroid, the rest of
libc, signals) and [0023](decisions/0023-native-libs-ndk-graphics.md)
(ANativeWindow, EGL/GLES over ANGLE) and
[0032](decisions/0032-native-libs-native-activity.md) (NativeActivity,
AInputQueue, AChoreographer). It builds in steps, each verified in CI
(`tracks/40-native-libs.ps1`, `.github/workflows/native-libs.yml`).

## Pieces

- **The ELF loader** (`compat/elf/`, `gesher/elf_loader.h`). For an ET_DYN
  x86-64 object it:
  - maps the `PT_LOAD` segments into a single reservation through
    gesher-base's `mmap`, as bionic's linker does: each segment is a
    `MAP_PRIVATE | MAP_FIXED` view of the file (placeholder mappings, ADR
    0036), code and read-only data mapped with their final protection (shared
    with the file and every process that loads it, not charged to commit),
    writable data copy-on-write, `.bss` anonymous zero pages. Pages that a
    text relocation patches are made writable (copy-on-write) one at a time;
    an executable segment the `%fs` rewrite patches is made writable
    (copy-on-write) as a whole, once, since each `mprotect` queries the
    mapping (`VirtualQuery`) at a cost that grows with the run of unchanged
    pages after it (page by page, libxul.so's 18k patched pages took 4-15 s;
    as a whole its rewrite takes about a second). Either way only the patched
    pages become private; `mprotect` sets each segment's final protection
    after relocation. A segment whose file offset
    and address are not congruent modulo the page size, an object loaded from
    memory, segments sharing a page, or mmap without placeholders fall back to
    copying the contents into anonymous memory;
  - parses `PT_DYNAMIC`: symbol and string tables, GNU and SysV hashes,
    `RELA`/`JMPREL`/`RELR` relocations, init/fini arrays, `PT_TLS`;
  - applies relocations — `R_X86_64_RELATIVE`/`RELATIVE64`, `RELR`,
    `GLOB_DAT`, `JUMP_SLOT`, `64`, `IRELATIVE`, and the TLS relocations
    `DTPMOD64`/`DTPOFF64`/`TPOFF64`;
  - resolves `DT_NEEDED` against already-loaded objects, the executable's
    `LD_LIBRARY_PATH`, the requesting object's `DT_RUNPATH`, the configured
    library directories and the bionic shim. A file-backed object expands
    `$ORIGIN` to its canonical parent directory. Both supported guest ABIs
    expand `$LIB` to `lib64`. Each object's RUNPATH applies to its own
    dependencies. Class-loader namespaces and paths inside ZIP archives
    remain separate gaps;
  - runs `DT_INIT`/`DT_INIT_ARRAY`, and finds exports (`JNI_OnLoad`, `Java_*`)
    by GNU/SysV hash for the JNI layer.

  Loaded code is **System V ABI** ([0006](decisions/0006-managed-abi.md)), so
  the loader calls into it (init functions, IFUNC resolvers) through
  `sysv_abi` pointers, and the shim's entry points the `.so` calls are
  `sysv_abi` too.

- **TLS and `%fs`** ([0014](decisions/0014-native-libs-fs-base.md)). Windows
  keeps no user `%fs` base across kernel entry (the `fsbase` probe), so the
  loader **rewrites the object's `%fs` accesses at load time**
  (`compat/elf/fs_rewrite.cc`, with the x86-64 length decoder
  `compat/elf/x86_decode.cc`): it decodes executable sections with FDE
  boundary anchors from `.eh_frame_hdr` (whose coverage can be partial)
  and turns `%fs:0x28` (the stack guard) into `%gs:0x30`
  (`NT_TIB.Self`) and `%fs:0` (the thread pointer) into a `TlsAlloc` slot of
  the TEB, keeping instruction lengths; register-based `%fs:(%reg)` accesses
  (initial-exec TLS) are replayed in out-of-line stubs; anything else becomes
  an `int3` with a diagnostic. Each thread that runs loaded code gets a bionic
  variant-II block (`compat/elf/tls.cc`) with 1 MiB of static TLS reserved
  below the thread pointer, so a TLS library loaded later still gets a static
  offset and is copied into every live thread's block.

- **Raw system calls and code that is not on disk**
  ([0084](decisions/0084-native-libs-self-unpacking-code.md)). A `syscall`
  instruction the rewrite decodes becomes `ud2`, which the vectored handler
  emulates through the shim (`compat/bionic/syscall_bionic.cc`: x86-64
  numbers to shim functions, also `syscall(2)`'s fallback). A self-unpacking
  object (UPX: `.eh_frame_hdr` or FDEs outside its executable file bytes) is
  not rewritten at load; its pages, and any pages of a loaded object that
  loaded code makes executable again (`mmap`/`mprotect` through
  `ProtectLoadedMemory`/`MapLoadedMemory`), stay non-executable until their
  first execution, which rewrites the code reachable from there. Ijiami's
  `libexec_x86.so` is such an object.

- **A stand-in libart.so for packers that hook ART by symbol**
  ([0086](decisions/0086-packer-art-hooks.md)). Ijiami's shell finds
  `libart.so` in `/proc/self/maps` and hooks `ClassLinker::LoadClass` to write
  the method bodies it left out of the dex file back in. When an app loads such
  a shell (`libexec*.so`), `compat/bionic/art_shim.cc` writes and loads a small
  ELF `libart.so` exporting that symbol, and ART's `LoadClass`
  (`patches/art/0800`) calls it first. For NetEase Yidun's arm64 shell
  (`libnesec.so`) it writes two arm64 stand-ins instead: `libart.so`
  (`LoadClass`, `Runtime::DisableVerifier`, `IsVerificationEnabled`,
  `IsVerificationSoftFail`, `OatHeader::kOatVersion`, `Runtime::instance_`)
  and `libdexfile.so` (`DexFileLoader::OpenCommon`, which ART calls through
  the stand-in, `patches/art/0802` and `0803`). `GESHER_ART_SHIM=0` turns it
  off.

- **The ART symbol layer for ART-hooking frameworks**
  ([0098](decisions/0098-art-symbol-layer.md)). Every app process that loads
  x86-64 code gets the x86-64 stand-in `libart.so` (which also serves the
  packers above): LSPatch's and LSPosed's LSPlant, Pine or SandHook find it in
  `/proc/self/maps`, call the ART functions it exports (each does what ART's
  does, on Gesher's ART) and hook its hookable ones inline; once loaded code
  patches it, ART calls those through it (`patches/art/0805`), so the hooks
  run as on a device. `/proc/self/maps` shows private file mappings as `p`.

- **The ELF loader as `/system/bin/linker64`**
  ([0096](decisions/0096-elf-loader-as-system-linker64.md)). The loader is
  the process's dynamic linker, so it has Android's name for one:
  `/system/bin/linker64` is a file (read-only through that name: `EROFS`)
  whose ELF header says ELF64,
  little-endian, `EM_X86_64` (the machine the loader runs natively) and names
  itself as Gesher's ELF loader (a `Gesher` note, `.comment`), and
  `/proc/self/maps` lists a mapping of it in every process, as a 64-bit
  device does (`compat/posix/src/system_linker.cc`). There is no
  `/system/bin/linker`: Gesher runs no 32-bit code. Code that reads the
  linker's `e_machine` or looks for `/bin/linker64` in its maps to choose its
  libraries (Ijiami's Java shell does both) then picks x86-64.
  `linker64 PROGRAM ARGS` runs PROGRAM; the file itself has no code, and the
  loader refuses to `dlopen` it.

- **360 Jiagu shells pick their library by the device's ABI**
  ([0095](decisions/0095-jiagu-shell-abi-selection.md)). The stub copies
  `libjgcge_x86.so`/`libjgcge_x64.so` from the APK's assets when
  `Build.CPU_ABI` (and its other probes) say x86. An app that ships only
  `arm64-v8a` native libraries sees `arm64-v8a` as its ABI on Gesher (0095),
  so the stub takes its arm64 library, which runs through translation.

- **The bionic shim** (`compat/bionic/`, CMake target `gesher_bionic`,
  `gesher/bionic_shim.h`): the libc/libm/libdl/liblog/pthread symbols an app
  `.so` imports, as System V entry points over gesher-base and the CRT, with
  bionic's LP64 types and Linux struct layouts
  ([0008](decisions/0008-linux-abi.md)). `InstallBionicShim()` registers it
  with the loader.
  - `shim.cc`: memory (CRT malloc; over-aligned blocks from
    `posix_memalign`/`memalign` are tracked so `free`/`realloc` accept them;
    `mallinfo` walks that heap and fills the fields bionic's jemalloc fills:
    mapped, allocated, free; `mallopt`'s `M_PURGE`/`M_PURGE_ALL` compact it
    with `HeapCompact`; `M_BIONIC_SET_HEAP_TAGGING_LEVEL` accepts only
    `M_HEAP_TAGGING_LEVEL_NONE`, as there are no memory tags; settings the
    Windows heap cannot apply, such as `M_DECAY_TIME` (which Android's own
    allocators accept), return 0, mallopt's error result, rather than claim
    them),
    strings, FORTIFY `__*_chk`, ctype, `long`-returning functions widened to
    64 bits (`strtol`, `lseek`, `sysconf`, `lround`...), `__errno` (the CRT's
    errno, which gesher-base keeps in Linux numbering), time (`clock_gettime`
    with Linux clock ids and a 64-bit `tv_nsec`), fd-level files, `stat`
    (gesher-base's Linux-layout struct with widened `tv_nsec`), `mmap`, libm,
    `qsort`/`bsearch` with a System V comparator, libdl over the loader
    (`dlopen`, `dlsym`, `dladdr`, `dl_iterate_phdr`; as on bionic, which
    gives `soinfo::get_realpath()`, `dladdr`'s `dli_fname` and
    `dl_iterate_phdr`'s `dlpi_name` are the absolute path of the file the
    object was loaded from: Gecko's `FFVPXRuntimeLinker` takes
    `dladdr(&malloc)` (libmozglue.so's), puts `libmozavcodec.so` in place of
    the file name and loads that, so with only the soname Firefox had no
    FFmpeg decoders at all: no Vorbis, Opus, FLAC or MP3, `Error no decoder
    found for audio/vorbis`), `__cxa_atexit`/
    `__cxa_finalize`, `__stack_chk_fail`, `__tls_get_addr`. The environment
    is the CRT's (`environ` is its `_environ`); gesher-base's `setenv`/
    `unsetenv`, which `putenv` uses too, keep every string they replace or
    remove, as bionic does: before a change the CRT gets a copy of the
    variable's string to free, and the original stays valid, so what
    `getenv` returned and what `environ` pointed at keep their bytes.
    mozglue reads `environ` through its own `getenv` and keeps
    `MOZ_ANDROID_LIBDIR`'s value in a static while GeckoLoader `putenv`s it
    again (the freed bytes became the next allocation: `dlopen failed:
    cannot open cko_mozglue_GeckoLoader_loadNSSLibsNative/libxul.so`).
    Setting the value a variable already has changes nothing.
  - `android_dlopen_ext` (`shim.cc`, `<android/dlext.h>`): `dlopen` with
    bionic's extended options. As bionic's `do_dlopen`, a flag outside
    `ANDROID_DLEXT_VALID_FLAG_BITS`, `USE_LIBRARY_FD_OFFSET` without
    `USE_LIBRARY_FD` and `USE_NAMESPACE` with a null namespace fail with its
    dlerror texts; a null `extinfo` is `dlopen`. The valid flags gesher does
    not implement fail the call with `android_dlopen_ext: extended flags
    0x... are not supported` before any lookup, so also for a library
    already loaded, rather than being ignored: `WRITE_RELRO`, `USE_RELRO`,
    `USE_LIBRARY_FD` (and `_OFFSET`: the fd is not read),
    `RESERVED_ADDRESS_RECURSIVE` and `USE_NAMESPACE` (no linker namespaces
    exist here). `FORCE_LOAD` only skips bionic's match of a loaded library
    by its file: a library not loaded yet loads as usual, a bare name finds a
    loaded one by soname as bionic does, and a path to a loaded one fails the
    same way (this loader cannot load a second copy). Otherwise a library
    already loaded is returned where it is, whatever reservation is offered.
    `RESERVED_ADDRESS` loads the library with its first page at
    `reserved_addr` (load bias `reserved_addr - page_start(min p_vaddr)`), its
    segments mapped `MAP_FIXED` over the caller's reservation; beyond the
    load span (`page_end(max p_vaddr + p_memsz) - page_start(min p_vaddr)`)
    the reservation is left as it was, and pages of the span between
    segments are `PROT_NONE` (the caller's own with file views; mapped
    `PROT_NONE` when segments are copied, as without placeholders, which
    loads anywhere also do). If the span exceeds `reserved_size` the call
    fails with bionic's text (`reserved address space <reserved_size - span>
    smaller than <span> bytes needed for "<realpath>"`) without touching the
    reservation; only the span is checked against the end of the address
    space. bionic maps over whatever is at `reserved_addr`; gesher-base's
    `MAP_FIXED` replaces only its own mappings, each within one mapping of the
    caller's (one placeholder group, or one plain anonymous region without
    placeholders). Every mapping the load will make is checked against
    exactly that first (`gesher_mmap_fixed_replaces`), so a span reaching
    address space nobody mapped, or a mapping crossing from one of the
    caller's mappings into another, fails before anything is mapped (`... is
    not one mapping of the caller's at [...]`). A reservation made of several
    mappings works when no single mapping of the load crosses between them:
    file-view loads map each segment on its own, a copied load maps the
    whole span at once. `RESERVED_ADDRESS_HINT` loads the same way when the
    span fits and anywhere when it does not; with `RESERVED_ADDRESS` too, the
    strict one wins. A load that fails after mapping into the reservation
    maps exactly the ranges it mapped back `PROT_NONE`, as bionic's
    `soinfo_free` does (`Library::caller_ranges`); if that fails it unmaps
    what of the library is left there and logs it. That happens inside the
    load, under the loader's lock, so no other load (into the same
    reservation or not) runs in between. Only the named library goes there;
    its dependencies load anywhere.
  - A library loaded into a reservation remains resident after `dlclose`
    releases its reference. The caller may still unmap its
    reservation after `dlclose`, or map over it, as the contract allows: once
    such a `munmap` or anonymous `MAP_FIXED` `mmap` through the shim is
    certain to take place (valid arguments, and for `MAP_FIXED` a range of one
    of gesher-base's mappings) - or, for a `MAP_FIXED` file mapping, which can
    also fail on the file (`EACCES`, an executable view, seals), once it
    succeeded - the library leaves `dlsym`, `dl_iterate_phdr`, `dladdr`,
    symbol binding of later loads and the arm64 translator's code ranges
    without running any of its code (`ForgetReservedMappings`). A call that
    fails leaves it listed; one that fails natively after the check (out of
    resources) leaves it unlisted but mapped; between a successful file
    `MAP_FIXED` and the retirement, a lookup on another thread can still read
    the replaced pages. A `dl_iterate_phdr` in progress skips a library
    unmapped since its snapshot, and the unmap waits (a condition variable,
    no timeout) for callbacks already running for that library on other
    threads before the pages go, as bionic's `dl_iterate_phdr` holds the
    loader lock while `dlclose` unmaps. It does not wait when the unmapping
    thread is itself inside a `dl_iterate_phdr` callback or holds the
    loader's lock (a constructor or IFUNC resolver), where waiting could
    deadlock with a callback that unmaps in turn or looks symbols up; then a
    callback still running on another thread for that library may read its
    unmapped program headers. The in-callback count is undone when a
    callback returns or is unwound; a `longjmp` out of a callback (gesher's
    `longjmp` skips host frames without running their cleanups) leaves it
    counted, and a later unmap of that library's reservation from another
    thread then waits for good. Its `PT_TLS` initialization image is copied into
    loader memory at load time, so threads created after the unmap still
    initialize its (still registered) TLS. Its unresolved-import stubs and
    data placeholders stay allocated (a few pages). Code another library
    bound to it, or addresses handed out by `dlsym`, point into whatever the
    caller maps there next, as on Android after an unload. `GESHER_TRACE_DL`
    prints the flags, `reserved_addr` and `reserved_size` of each call, and
    each library retired so. Tested from x86-64 and arm64-v8a code, with and
    without placeholder mappings, by `tests/native/dlext_test.c`.
  - `stdio_bionic.cc`: `FILE` functions (also mapping API < 23's `__sF`), and
    the **variadic** ones — `printf`, `fprintf`, `snprintf`, `sprintf`,
    `asprintf`, `dprintf`, `sscanf`, `syslog`, `__android_log_print`,
    `__android_log_assert`, `__sprintf_chk`, `__snprintf_chk` — through an
    assembly trampoline per function that spills the argument registers into
    a System V register save area, builds a System V `va_list` over it and
    calls the `va_list` form. The formatter takes each argument from that
    `va_list` by its conversion and formats one conversion at a time with the
    CRT (`%ld` is 64-bit, `%p` is `0x...`, `%m`, `%ls` from UTF-32, `%Lf`
    narrowed from binary128). `vsnprintf` & co. take the `.so`'s `va_list`
    directly.
  - `pthread_bionic.cc`: bionic's pthread ABI over Windows threads and
    `WaitOnAddress` futexes on 32-bit words inside the bionic-sized objects,
    honouring bionic's static initializers (recursive/error-check type in
    bits 14-15 of the mutex's first word): attrs, create/join/detach/exit,
    mutexes (normal/recursive/error-check, timed; bionic's own layout, the
    lock state in the first word and the owner's tid in the second, and wakes
    that also reach futex system calls on the word, since a library with its
    own copy of bionic's mutex code, such as Appdome's loader, may lock a
    mutex it then passes to `pthread_cond_wait`), condition variables
    (timed, monotonic), rwlocks, once, keys with destructors at thread exit,
    `__cxa_thread_atexit_impl`. On a thread the shim did not start (ART's,
    or a Windows thread host code calls back on), the first key set arms a
    winpthreads key whose destructor runs one round of the bionic destructors
    per winpthreads round, so a library's destructor that detaches the
    thread from the VM runs before ART's key comes round a second time (an
    abort: "Native thread exited without calling DetachCurrentThread");
    `bionic_key_exit_test`. A thread that ends still attached (Waze's arm64
    daemon threads never detach) only warns, as on Android: ART's
    `ThreadExitCallback` gives `Thread::Current()` the thread back without
    re-setting its key, as bionic's build does (patches/art/0770), where
    winpthreads would call it a second time and it would abort; `JniTest`.
  - Imports nothing defines: the loader binds a function import it cannot
    resolve to a stub that names the symbol and aborts **when called**, so a
    `.so` with unused missing imports still loads (`LoadOptions::
    stub_unresolved_functions`).

  - `locale_bionic.cc`: what libc++ needs of `<locale.h>`, `<wchar.h>` and
    `<wctype.h>`: `newlocale`/`uselocale` (C and UTF-8 locales, UTF-8 by
    default), `MB_CUR_MAX`, UTF-8 `mbrtowc`/`wcrtomb`/`mbsnrtowcs`/... on
    32-bit `wchar_t` and bionic's 8-byte `mbstate_t`, the `*_l`
    classification functions, wide string parsing, `strtold` (binary128).
    `syscall` (in `shim.cc`) does `futex` wait/wake (libc++abi's guards,
    `std::atomic::wait`) and `gettid`.
  - `posix_bionic.cc`: directories with bionic's 280-byte `struct dirent`
    (`opendir`, `fdopendir` owning its fd, `readdir`/`readdir_r`, `dirfd`,
    `scandir`/`alphasort`); the `*at()` calls (`openat`, `fstatat`,
    `unlinkat`, `mkdirat`, `renameat`, `faccessat`, `fchmodat`, `utimensat`,
    `readlinkat`, `linkat`, `symlinkat`) by resolving the directory fd's
    path; `unlink`/`rmdir`/`remove` with a POSIX delete disposition (the name
    goes at once even while open, as Linux's); `getcwd`, `chdir`, `realpath`,
    `truncate`/`ftruncate`, `fchmod`, `statvfs` (bionic's 24 reserved bytes),
    `sendfile`, `pathconf` and **`sysconf` by bionic's own `_SC_*`/`_PC_*`
    numbers** (the shim used to pass them to gesher-base, which uses glibc's);
    `fcntl` (record locks are always granted: not modelled), `ioctl`,
    `getauxval`, `uname`, ids, rlimits; `environ`/`__progname` data; the
    FORTIFY `__read_chk`/`__write_chk`/`__pread_chk`/`__getcwd_chk`/... forms;
    `stpcpy`, `memrchr`, `strsep`, `strcasestr`, `basename`, `dirname`.
  - `socket_bionic.cc`: BSD sockets over gesher-base's Winsock layer (same
    Linux structures; `SO_RCVTIMEO`/`SO_SNDTIMEO` convert bionic's 64-bit
    `timeval`), `getaddrinfo`/`getnameinfo` with bionic's BSD `addrinfo`
    field order and `AI_*`/`EAI_*`/`NI_*` values, `inet_*`, `poll`/`ppoll`,
    `select`/`pselect` over `poll` with bionic's 1024-bit `fd_set` and
    `__FD_*_chk`, `epoll_*`, `eventfd`, `pipe`/`pipe2`, `readv`/`writev`;
    `in6addr_any`/`in6addr_loopback` data.
  - `signal_bionic.cc`: signals in user space, separate from gesher-base's and
    ART's (libsigchain): `sigaction` (bionic's LP64 layout, System V
    handlers, `SA_SIGINFO` with a Linux `siginfo_t`, `SA_RESETHAND`,
    `SA_NODEFER`), `signal`, per-thread masks, `raise`/`kill`/`sigqueue`/
    `pthread_kill`/`tgkill`/`tkill`, `sigpending`, `sigwait*`, `sigsuspend`, `pause`,
    `strsignal`, and `abort()` running a `SIGABRT` handler first. See "Not
    done" for what Windows does not allow.
  - `time_bionic.cc`: bionic's 56-byte `struct tm` (`tm_gmtoff`, `tm_zone`):
    `localtime(_r)`, `gmtime(_r)`, `mktime`, `timegm`, `tzset` with the
    `tzname`/`timezone`/`daylight` data, `asctime`/`ctime`, and a C-locale
    `strftime`/`strftime_l` with every conversion and flag bionic's has (the
    CRT's aborts on unknown ones).
  - In `stdio_bionic.cc` too: `fscanf`/`scanf`/`vfscanf` (and `%Lf` into
    binary128 for the whole scanf family), `getline`/`getdelim`, wide stdio
    (`fgetwc`/`getwc`, `ungetwc`, `fputwc`/`putwc`, `fputws`, `fwide`,
    `swprintf`/`vswprintf`), `freopen`, `fgetpos`/`fsetpos`, the FILE FORTIFY
    forms; `fopen` modes are always binary (`e` and `x` understood), and
    `fopen` opens through gesher-base's `open`, which shares delete access,
    so an open file can be unlinked or renamed as on Linux.
- **libandroid** (`compat/bionic/libandroid.cc`, target `gesher_libandroid`
  in `compat/bionic/jni.cmake`, linked into dalvikvm next to the framework's
  natives): the NDK's non-graphics `libandroid.so` APIs as System V entries
  that its static initializer adds to the shim's table, so an app's
  `DT_NEEDED libandroid.so` is satisfied symbol by symbol like `libc.so`:
  - `AAssetManager_fromJava` → the Java `AssetManager`'s native
    `AssetManager2` (through `android_util_AssetManager.cpp`'s
    `NdkAssetManagerForJavaObject`; the `.so`'s `JNIEnv` is the bridge's
    proxy, so the bridge's `RealJniEnv` gives the runtime's), `AAssetManager_
    open`/`openDir`, all `AAsset_*` (64-bit `off_t`), `AAssetDir_*` — the
    APK's assets as on Android;
  - `AConfiguration_*` on a `ResTable_config`, `fromAssetManager` reading the
    `AssetManager2`'s configuration;
  - `ALooper_*`: an `ALooper*` is libutils' `Looper*`, as on Android, so the
    main thread's `ALooper_forThread()` is the Java main Looper;
    `ALooper_addFd`'s System V callback is wrapped in a `LooperCallback` that
    sets the thread up for loaded code; `ALooper_pollOnce`/`pollAll`/`wake`/
    `removeFd`/`acquire`/`release`;
  - `ASensorManager_*`/`ASensorEventQueue_*`/`ASensor_*`: the Windows sensor inventory and sampled events shared with Java
    (docs/devices.md). Direct channels are unavailable;
  - `ATrace_*`: no-ops, `isEnabled` false;
  - `AStorageManager_*`: mounting OBBs is not supported (the callback gets
    `AOBB_STATE_ERROR_INTERNAL` from another thread, as the platform's comes
    from a binder thread); `AObbScanner_getObbInfo`/`AObbInfo_*` read the
    file with androidfw's `ObbFile`;
  - `ASharedMemory_create`/`getSize`/`setProt` over gesher-base's
    `memfd_create`;
  - `ANativeWindow_fromSurface`/`toSurface` over libandroid_runtime's, with
    the runtime's `JNIEnv`; the other `ANativeWindow_*` are in
    `libandroid_window.cc` ("Graphics" below);
  - `ANativeActivity_*`, `AInputQueue_*`/`AInputEvent_*`/`AKeyEvent_*`/
    `AMotionEvent_*` and `AChoreographer_*`: "NativeActivity" below.
- **Graphics** ([0023](decisions/0023-native-libs-ndk-graphics.md),
  `compat/bionic/ndk_graphics.cmake`: the OBJECT library
  `gesher_ndk_graphics`, linked into dalvikvm and `gl_window_test`):
  - `vulkan_core.cc` and `vulkan_wsi.cc` expose Vulkan 1.0 and WSI
    (`VK_KHR_surface`, `VK_KHR_android_surface`, `VK_KHR_swapchain`) through
    typed guest ABI thunks to the Windows system Vulkan loader. A real Windows
    ICD owns the instances, devices, queues, surfaces, swapchains and memory.
    A missing loader returns `VK_ERROR_INCOMPATIBLE_DRIVER` at instance
    creation. When the host loader supports `VK_KHR_surface` and
    `VK_KHR_win32_surface`, `VK_KHR_android_surface` translates
    `ANativeWindow` surfaces to Win32 surfaces (taking over painting on
    `Win32Surface` windows, or using a hidden helper window with staging-buffer
    readback into `ANativeWindow_lock`/`ANativeWindow_unlockAndPost` for child
    `ANativeWindow`s). A child surface offers only the host's 8-bit RGBA/BGRA
    formats that readback can post. As on Android, its swapchain may take any
    extent from 1x1 up to the device's `maxImageDimension2D` (`currentExtent` is
    the window's size): the swapchain sets the window's buffers to its extent,
    which the consumer scales, and to RGBA_8888 when their format is not a
    4-byte one, and the last swapchain of a window gives the buffers back their
    own size. A frame that does not reach the window is reported as
    `VK_ERROR_SURFACE_LOST_KHR`. Zero layers are exposed and only the default
    allocator is supported; external memory and synchronization, custom allocation
    callbacks and framework `android.hardware.vulkan.*` feature flags remain
    outside this implementation. See
    [the focused contract](../tests/native/vulkan-core/README.md).
  - `libandroid_window.cc`: `ANativeWindow_acquire`/`release`/`getWidth`/
    `getHeight`/`getFormat`/`setBuffersGeometry`/`lock`/`unlockAndPost`/
    `setBuffersTransform`/`setBuffersDataSpace`/`getBuffersDataSpace`/
    `getBuffersDefaultDataSpace`/`setFrameRate`/
    `setFrameRateWithChangeStrategy`/`tryAllocateBuffers` as System V thunks
    over dalvikvm's Microsoft-ABI functions
    (`compat/hwui/window/gesher_native_window.h`: hostgraphics' and the
    graphics track's), which work on any hostgraphics `Surface` — a
    `Win32Surface` for a Gesher window. `ANativeWindow_clearFrameRate` is
    inline in the NDK's header.
  - `egl_gles.cc` + `gen_gl_thunks.py`: every function of AOSP's
    `frameworks/native/opengl/include` (EGL 1.5 and extensions, GLES 1.x,
    2.0, 3.0-3.2 and extensions: 1,182, 14 of them handwritten) as a System V
    thunk to ANGLE's `libEGL.dll`/`libGLESv2.dll` (loaded from the
    executable's directory on first use; a function ANGLE lacks aborts naming
    itself), so an app's `libEGL.so`/`libGLESv1_CM.so`/`libGLESv2.so`/
    `libGLESv3.so` imports and `eglGetProcAddress` all resolve. The
    extensions ANGLE adds to `GL_EXTENSIONS` beyond those headers
    (`GL_ANGLE_*`, `GL_CHROMIUM_*`) get thunks too, from ANGLE's own
    `gl2ext_angle.h` at the DLLs' commit (`compat/bionic/third_party/angle`):
    a client calls the functions of an extension it sees advertised
    (WebRender calls `glProvokingVertexANGLE` for `GL_ANGLE_provoking_vertex`;
    Firefox's GPU process panicked, "gles function was not loaded", while
    `eglGetProcAddress` returned null for it). `gl_extension_procs_test.so`
    checks every advertised extension's entry points; only
    `glBlobCacheCallbacksANGLE` (`GL_ANGLE_blob_cache`), which takes callbacks,
    is not provided.
    `EGL_DEFAULT_DISPLAY` is ANGLE's Direct3D 11 display on the hardware
    adapter, else WARP (`GESHER_EGL_DEVICE=warp` forces WARP; the choice is
    printed as `gesher EGL: default display: ...`, with the adapter and the
    OpenGL ES version the device declares for it). ES 3.0 only on a GPU:
    without one, WARP is capped at feature level 10_0, ES 2.0 only (no ES 3
    config, ES 3 contexts refused with `EGL_BAD_MATCH`). Processes after the
    system server's probe give exactly the boot's `ro.opengles.version`, and no
    context above it (docs/system-features.md). `eglCreateWindowSurface`
    (and the platform forms) takes the `ANativeWindow*` and creates ANGLE's
    window surface on its HWND (`gesher_window_hwnd`), holding a reference
    to the window until `eglDestroySurface`. Android-only config attributes
    are dropped/answered, `EGL_NATIVE_VISUAL_ID` is a HAL pixel format,
    callbacks get Microsoft-ABI trampolines.
    `eglInitialize`/`eglTerminate` on the default display are counted as
    Android's libEGL counts them (an app's libraries, the Java bindings and
    hwui share the display): an `eglTerminate` gives back only its caller's
    reference; the last one destroys the contexts and surfaces made on the
    display through these entry points, and until the next `eglInitialize`
    configs, contexts and surfaces are refused with `EGL_NOT_INITIALIZED`.
    ANGLE's display itself stays initialized, since Gesher's own GPU work in
    the process shares it (on Android that runs in another process).
  - **Presenting when GL owns the HWND**: the Gesher window paints its CPU
    back buffer on `WM_PAINT`; while an EGL window surface is on it,
    `egl_gles.cc` subclasses the HWND so `WM_PAINT` only validates (the
    swap chain presents), and restores it with the last surface. Nothing in
    `compat/hwui/window` changed.
  - **AHardwareBuffer, ASurfaceControl and their EGL half**
    ([0089](decisions/0089-hardware-buffers-and-surface-control.md)):
    `hardware_buffer.cc` (`AHardwareBuffer_*`: buffers are memfds shared with
    `send`/`recvHandleFromUnixSocket`; `isSupported` answers what is served:
    RGBA8/RGBX8/RGB8/RGB565/RGBA16F/RGBA1010102/R8/BLOB, one layer, CPU and
    GPU/composer usage), `gpu_interop.cc` (the process's GPU thread: a
    Direct3D 11 device of its own beside ANGLE's, which keeps each buffer's
    texture, shared with ANGLE's device, and composes; it makes no ANGLE
    context current),
    `egl_native_buffer.cc` (`eglGetNativeClientBufferANDROID`, EGLImages of
    buffers, `EGL_ANDROID_native_fence_sync`; the three extensions are added
    to the default display's `EGL_EXTENSIONS`), `surface_control.cc`
    (`ASurfaceControl_*`/`ASurfaceTransaction_*`/`ASurfaceTransactionStats_*`:
    each window's layer tree is composed on the GPU thread into the window,
    callbacks on a thread of their own) and, with the JNI bridge,
    `ASurfaceControl_fromJava` (libandroid.cc) and `input_receiver.cc`
    (`AInputTransferToken_*`; `AInputReceiver_create*` return null: Gesher's
    window manager grants no input channels to layers). Checked by
    `tests/native/surface_control_test.c` through
    `surface_control_host_test.exe`. `hardware_buffer_java.cc` adds
    `AHardwareBuffer_fromHardwareBuffer` for Java allocations and
    `ImageReader`'s pooled RGBA8 buffers ([media.md](media.md)). The caller
    borrows the same native storage. Keeping it beyond Java close requires
    `AHardwareBuffer_acquire`. `tests/native/reader_buffer_test.c` exercises
    both sources. This file also registers `android.hardware.SyncFence`'s
    natives over the native fences.

- **NativeActivity** ([0032](decisions/0032-native-libs-native-activity.md),
  `compat/bionic/native_activity.cmake`: the OBJECT library
  `gesher_native_activity` in dalvikvm, registered by one row of
  libandroid_runtime's table):
  - `native_activity.cc`, after core/jni's `android_app_NativeActivity.cpp`:
    `android.app.NativeActivity`'s natives. `loadNativeCode` dlopen()s the
    app's library (the ELF hook) and calls `ANativeActivity_onCreate` (or the
    manifest's `android.app.func_name`) through a System V pointer with an
    `ANativeActivity` whose `vm`/`env` are the JNI bridge's proxies
    (`ProxyJavaVm`/`ProxyJniEnv`), `clazz` a global reference, the data/OBB
    paths, `sdkVersion` and the Java AssetManager's `assetManager`. The
    callbacks the library fills in are called as System V functions
    (`CallSysv`, with `EnterLoadedCode()` first) for onStart/onResume/onPause/
    onStop/onDestroy/onWindowFocusChanged/onConfigurationChanged/onLowMemory/
    onSaveInstanceState (its buffer freed with the shim's `free`),
    onNativeWindowCreated/Resized/RedrawNeeded/Destroyed (the Activity's
    Surface, taken with `Window.takeSurface`, as an `ANativeWindow`: the
    window's `Win32Surface`), onInputQueueCreated/Destroyed and
    onContentRectChanged. `ANativeActivity_finish`/`setWindowFormat`/
    `setWindowFlags`/`showSoftInput`/`hideSoftInput` write to a pipe the main
    Looper reads, which calls the Activity's methods.
  - The same file, after `android_view_InputQueue.cpp` and libandroid's
    `input.cpp`: `android.view.InputQueue`'s natives and `AInputQueue_*`
    (events from ViewRootImpl's native input stages wait in a queue whose fd
    the library's Looper watches; `attachLooper`'s System V callback is wrapped
    in a `LooperCallback`; finished events go back to Java on the main thread),
    `AInputEvent_*`, `AKeyEvent_*`, `AMotionEvent_*` (all getters, the
    historical ones, `fromJava`/`toJava`), `AInputQueue_fromJava`.
  - `choreographer.cc`: `AChoreographer_getInstance` (per thread, on its
    Looper), `postFrameCallback`/`64`/`Delayed`/`Delayed64`,
    `postVsyncCallback` and `AChoreographerFrameCallbackData_*`, the refresh
    rate callbacks; the vsync of the monitor showing the app's window
    (`display_timing.cc`: the DXGI output's vertical blank at the rate
    Windows reports), callbacks run from the thread's Looper when it is polled.

- **Unresolved data imports** no longer fail a load: the loader binds each to
  its own slot in a reserved, inaccessible region and prints "data '...' is
  not provided"; touching it is caught by a vectored handler that names the
  symbol and aborts (like the stubs for missing functions).

- **The JNI bridge** ([0017](decisions/0017-native-libs-jni-bridge.md),
  `compat/bionic/jni_bridge.cc`, linked into dalvikvm). ART's host
  `OpenNativeLibrary` calls plain `dlopen`; gesher-base's `dlopen` hands a
  file with the ELF magic to the loader registered through
  `<gesher/elf_dlopen.h>`, which is this bridge. `dlsym` on such a handle
  gives ART a Microsoft-ABI stub for `JNI_OnLoad`/`JNI_OnUnload`, and for
  `Java_*` (and functions passed to `RegisterNatives`) a System V entry stub
  that sets the thread up (`SetupThreadTls`) and swaps ART's `JNIEnv*` for a
  per-thread proxy. The `.so` only sees proxy `JNIEnv`/`JavaVM` objects whose
  System V tables forward to ART's Microsoft-ABI ones; variadic and `va_list`
  calls are turned into `jvalue` arrays by the method's parameter types.
  The APK's extracted library directory is a default DT_NEEDED search path.

- **gesher-app** copies the APK's `lib/x86_64/*.so` into
  `ApplicationInfo.nativeLibraryDir` before launching
  (`app/java/com/gesher/app/NativeLibs.java`), which the app's class loader
  searches for `System.loadLibrary`.

- **Libraries stored in an APK** (`compat/bionic/zip_library.cc`, issue
  #695). bionic's linker opens a path with `!/` as a zip file and an entry
  in it (`linker.cpp` `open_library_in_zipfile`): LSPatch's patched APKs call
  `System.load("<data>/app/<pkg>-1/base.apk!/assets/lspatch/so/x86_64/liblspatch.so")`,
  and an app that keeps `extractNativeLibs="false"` has such paths in its
  library search path on a device. gesher-base's `dlopen` (what
  `System.load` reaches) hands such a path to the JNI bridge, and the bionic
  shim's `dlopen`/`android_dlopen_ext` (an app library's own) handle it the
  same way, with bionic's rules:
  - the path is normalized as bionic's `normalize_path` does (`//`, `/./`,
    `<dir>/..`; it must be absolute: `/...`, or on Windows `D:/...`); the
    zip is the part before the first `!/`, the entry what follows it;
  - a normalized path of 512 bytes or more, a zip that is missing or not a
    zip, a missing entry, a compressed (not `STORED`) entry, or one whose
    data does not start at a multiple of 4096 in the file (`zipalign -p`
    aligns them) is not loaded: then the path is opened as a file, and when
    there is none the error is bionic's `dlopen failed: library "<path>"
    not found`, with the path as given;
  - the library is mapped from the zip itself (`gesher::elf::LoadFileRange`),
    through the descriptor its entry was read from, as bionic does: each
    segment is a private view of the APK at the entry's offset plus the
    segment's (copied only where a segment cannot be a view, as for any
    file), within the entry's bytes;
  - it is named, and `dladdr`/`dl_iterate_phdr` report it, as the zip's
    realpath (of its open descriptor) + `!/` + the entry; a second load of
    that path returns the same handle. That path string is what identifies
    it: bionic matches the file's device, inode and offset instead, so two
    names of one APK (hard links) would load two copies here. An APK path
    never returns a library of the same base name
    loaded from a directory. The other way round, `gesher::elf::Load` (the
    JNI bridge's, `System.load` of a file) never returns the APK's library
    for its base name or soname; the bionic shim's `dlopen` of a path still
    returns any loaded library whose soname or base name matches first, as it
    does for every path (this loader's one-object-per-name rule). Without a
    `DT_SONAME` no bare name finds it (bionic gives API 23+ apps' libraries
    none);
  - its `DT_NEEDED` libraries are looked up in the app's library
    directories (its extracted `lib/<abi>`, as bionic's namespace search
    path has it), never in the zip, whose "directory" is never noted as a
    library directory: a `zip!/dir` on a search path is not searched (an app
    whose `lib/<abi>` were not extracted would need it; Gesher extracts them);
  - `RTLD_NOLOAD` (gesher-base's and the shim's `dlopen`) returns the library
    only when it is loaded, else fails with bionic's `library "<path>" wasn't
    loaded and RTLD_NOLOAD prevented it` (`not found` when the path names no
    usable entry); for other ELF paths `RTLD_NOLOAD` is still not honoured.
    `android_dlopen_ext` with `ANDROID_DLEXT_FORCE_LOAD` of one already
    loaded fails with `android_dlopen_ext: extended flags 0x40 are not
    supported`, as for any path (this loader cannot load a second copy),
    and with `RTLD_NOLOAD` too it fails with the `RTLD_NOLOAD` text, as
    bionic, which then does not look for a loaded library;
  - the stand-in libart.so of ART-hooking packers (`LoadArtShimFor`, ADR
    0086) is not provided for a library stored in an APK: it is chosen by
    reading the library's file, which such a path does not name.
  Gesher still extracts `lib/<abi>/*.so` at install, so `System.loadLibrary`
  keeps finding them there. `tests/native/apk_zip_dlopen_test.cc` checks
  these rules on APKs it writes around `apk_zip_lib.so`, and `gesher.ApkZipTest`
  (`tests/native/java`) `System.load`s such a path through ART and the JNI
  bridge.

## Steps and status

1. **Loader on a self-contained object.** `tests/native/trivial.c` is built by
   the NDK with `-nostdlib` (no `DT_NEEDED`, no TLS, no stack guard);
   `elf_load_test` loads it, checks the constructor ran, and calls its exports.
   Exercises mapping, `RELATIVE`/`RELR` and the init array, and the `fsbase`
   probe decides the `%fs` approach. **Done.**
2. The bionic shim: libc/libm/libdl/liblog symbols; a `.so` that uses
   `malloc`, `stdio`, `pthread`, `errno` (`tests/native/libc_test.c`).
   **Done.**
3. `%fs` for bionic TLS and the stack guard: stack-protected `.so` files
   with emulated (API 26) and ELF (API 29) thread-locals, threads, sleeps, and
   a TLS library loaded while a thread runs (`tests/native/fs_test.c`,
   `fs_late.c`). **Done.**
4. The JNI path: `System.loadLibrary`, `JNI_OnLoad`, `RegisterNatives`,
   `Java_*`, and `JNIEnv` calls from the `.so` back into ART
   (`tests/native/jni_test.c`, `tests/native/java/gesher/JniTest.java`).
   **Done.**
5. libc++_shared and a C++ exception (`tests/native/libcxx_test.cpp`); a test
   APK under `lib/x86_64`, run through gesher-app in CI
   (`tests/apps/nativeapp`). **Done.**
6. libandroid's non-graphics APIs and the shim's gaps (directories, the
   `*at()` calls, sockets, poll/select, signals, time, `fscanf`, wide stdio,
   the libc++ imports `std::filesystem` needs); the test APK's native code
   uses them through gesher-app. **Done.**
7. libandroid's graphics half and EGL/GLES: an NDK library draws into a
   Gesher window with `ANativeWindow_lock` and with GLES 3/2 on an EGL window
   surface through ANGLE, read back in CI (`tests/apps/glapp`,
   `tests/native/gl_window_test.cc`). **Done.**
8. `android.app.NativeActivity`: an app with no Java code on
   `android_native_app_glue` runs in its Activity's own window, draws with
   GLES 2 and `ANativeWindow_lock`, gets AChoreographer frames and its input
   through AInputQueue, single process and on the device
   (`tests/apps/nativeactivity`, `tracks/41-native-activity.ps1`). **Done.**

## Building the test libraries

`.github/workflows/native-libs.yml` builds the `.so` files with a pinned
Android NDK (r27c, `27.2.12479018`) on the Linux runner, the JNI test's dex
(javac + d8 9.5.26), and `nativeapp.apk` (`tests/apps/nativeapp/build.sh`:
the NDK, aapt2/zipalign from build-tools r36.1, the SDK's `android.jar` from
`platform-36_r02`, d8), `glapp.apk` and `libglapp.so`
(`tests/apps/glapp/build.sh`, C against libandroid/libEGL/libGLESv3), and uploads them as the `native-libs` artifact; the
Windows `test` job runs them through `elf_load_test`, dalvikvm and
gesher-app.

## Status and next steps

_Last updated 2026-10-24 by the native-libraries track; branch
`wip/native-libs`. Steps 1-8 are done and CI-verified (latest: ci
`40056663098`, commit 8752003, green on windows-2022 and windows-2025);
see "After that" for what is left._

### Done and CI-verified

- **Step 1 — loader on a self-contained object.** `compat/elf/`, the
  `fsbase` probe and `elf_load_test`; the NDK builds `trivial.so` with
  `-nostdlib`; the loader maps it, applies RELATIVE/RELR, runs its constructor
  and calls its exports. First green: ci `39944128455`
  (`PASS  ELF loader: load a trivial .so and call it`, both runners).
- **Step 2 — the bionic shim.** `compat/bionic/` is the `gesher_bionic`
  target (`compat/bionic/bionic.cmake`, `include()`d from `CMakeLists.txt`),
  linked into `elf_load_test`, which calls `InstallBionicShim()` before
  loading. `native-libs.yml` builds `tests/native/libc_test.so` with the NDK
  (API 26, `DT_NEEDED` libc/libm/libdl/liblog, GNU hash only,
  `-fno-stack-protector`, no `thread_local`), and
  `tracks/40-native-libs.ps1` runs it: **ci `39948261535`, green on
  windows-2022 and windows-2025**:
  `PASS  bionic shim: a libc/pthread .so runs its checks` (and the step-1
  line). The `.so`'s own checks (each printed through the shim's `printf`)
  cover malloc/realloc/calloc/`posix_memalign(256)` + `free`, strings and
  64-bit `strtol`, `snprintf` (ints, `%ld`, widths, doubles, `%zu`/`%lld`/
  `%hhd`, `*` width/precision, `%p`, 18 arguments so some come from the
  stack, truncation), `sscanf`, `errno == ENOENT` from `open`, `fwrite` to
  `stdout`, `nanosleep`/`CLOCK_MONOTONIC`/`CLOCK_REALTIME`, libm, `qsort`/
  `bsearch` with a `.so` comparator, 4 threads on a mutex, a condition
  variable handshake, `pthread_once`, keys and their destructors at thread
  exit, a recursive mutex (and `trylock` from another thread gives `EBUSY`),
  `pthread_cond_timedwait` timing out, `dlsym(RTLD_DEFAULT)`/`dlerror`,
  `dl_iterate_phdr` finding the library's own `PT_LOAD`, `dladdr` (its
  `dli_fname` the absolute path of the library's file, the same as
  `dl_iterate_phdr`'s `dlpi_name`, and a path built from its directory
  opening the same library), and `__android_log_print`.
- **Step 3 — `%fs` by load-time rewrite** (ADR 0014's revised decision).
  `compat/elf/x86_decode.cc` (length decoder), `compat/elf/fs_rewrite.cc`
  (rewrite, stubs, vectored handler for `int3` sites and diagnostics),
  `compat/elf/tls.cc` (TLS slot, per-thread blocks with a static surplus,
  late modules, dynamic-only fallback, blocks freed at thread exit through
  FLS). `WRFSBASE` is gone from the loader. `native-libs.yml` builds
  `fs_test26.so` (API 26, emulated TLS), `fs_test29.so` (API 29, ELF TLS:
  general-dynamic, local-dynamic and initial-exec variables) and `fs_late.so`
  (API 29, initial-exec + general-dynamic), all `-fstack-protector-strong`;
  the build log counts 14, 25 and 4 instructions using `%fs` in them,
  including `movq %fs:0x28`, `movq/addq %fs:0x0`, `movl %fs:(%rcx)`,
  `cmpl $0x7, %fs:(%r15)`, `cmpb $0x0, %fs:(%rcx)` and
  `movl $0x63, %fs:(%rax)`. **ci `39955700023`, green on windows-2022 and
  windows-2025**:
  `PASS  native libs: stack-protected .so with emulated TLS (API 26) under the %fs rewrite`,
  `PASS  native libs: stack-protected .so with ELF TLS (API 29), threads and a late TLS library`
  (and the step-1/2 lines). `elf_load_test` requires that the library's
  expected kinds of rewrite happened (stack guard; thread pointer;
  out-of-line for API 29) and that nothing was left un-rewritable; the
  library checks the guard and thread pointer are non-zero, per-thread and
  stable across sleeps (a stack-protected function sleeps between prologue
  and epilogue), its thread-locals' initial values in new threads and their
  per-thread values across sleeps in 4 threads, `&tls` inside the thread's
  block, and, for API 29, `dlopen("fs_late.so")` while a thread is running:
  that thread sees the late library's initial TLS values and keeps its own.
  The rewriter and stubs were also exercised locally with a hand-built ELF
  image (every form above plus indexed, store and flag-preserving cases, the
  `int3` and `jmp` entries, and the abort diagnostic), and the decoder was
  compared with `objdump` (identical boundaries over 7.2 M instructions of a
  GCC binary; an AVX-512 OpenBLAS differed only on `fwait`-merged x87 mnemonics
  and data in `.text`).
- **Step 4 — the JNI path** ([0017](decisions/0017-native-libs-jni-bridge.md)).
  `<gesher/elf_dlopen.h>` and the hook in gesher-base's `dlfcn.cc`;
  `compat/bionic/jni_bridge.cc` (+ `jni.cmake`) in dalvikvm. dalvikvm runs
  `gesher.JniTest` (dex built in `native-libs.yml`), whose `System.load` of
  `jni_test.so` (API 29, stack protector, an initial-exec thread-local) goes
  through ART's unpatched host libnativeloader path. **ci `39981957010`, green
  on windows-2022 and windows-2025**:
  `PASS  native libs: System.load of an NDK .so; JNI_OnLoad, RegisterNatives, Java_* and JNIEnv calls into ART`.
  The check requires `JNI_OnLoad ran: ok` and `JniTest all passed`, i.e.:
  `JNI_OnLoad` (GetEnv, FindClass, NewGlobalRef, RegisterNatives of a static
  and an instance native), natives by name with strings both ways, 15
  arguments of mixed types (two integer and one double on the stack),
  `ThrowNew` caught in Java; from native code: `FindClass`, static/virtual/
  non-virtual calls in variadic and `jvalue` forms, 10 mixed variadic
  arguments (some on the stack), fields, `NewObject`, arrays, a Java
  exception seen and cleared, `GetJavaVM`/`GetEnv` giving the same proxy,
  local frames; a variadic call with a `jmethodID` from
  `FromReflectedMethod` (parameter types by reflection); a pthread of the
  library's own that attaches, calls Java and detaches; and initial-exec TLS
  on the main thread and on another thread ART created (each starts at its
  initial value and keeps its own).
- **Step 5 — libc++_shared and C++ exceptions; the test APK.**
  `locale_bionic.cc` and `syscall` (futex) in the shim. `libcxx_test.so`
  (API 29, C++, `DT_NEEDED libc++_shared.so`, the NDK's copy beside it), run
  by `elf_load_test`: **ci `39981957010`, both runners**:
  `PASS  native libs: libc++_shared through the loader; C++ exceptions thrown and caught in the .so`
  (requires `libcxx_test: all passed`): `std::runtime_error` thrown and
  caught, `std::out_of_range` thrown by libc++ itself (`vector::at`) and
  caught in the library, an exception through 6 frames caught as a base class
  with 6 destructors run during unwinding, `catch (...)` and rethrow,
  `exception_ptr`, `std::stoi`'s `invalid_argument`, `dynamic_cast`/`typeid`/
  `bad_cast`, 4 `std::thread`s throwing and catching 50 times each,
  `std::to_string`. The unwinder is libc++_shared's own (LLVM libunwind),
  finding `.eh_frame_hdr` through the shim's `dl_iterate_phdr`; it needed no
  loader change. `nativeapp.apk` (`tests/apps/nativeapp`:
  `lib/x86_64/libnativeapp.so`, C++ against `libc++_shared.so`, both in the
  APK, stored) through gesher-app: **ci `39981957010`, both runners**:
  `PASS  native libs: gesher-app runs nativeapp.apk; lib/x86_64 loaded from the APK, native result checked in onResume`
  (requires `extracted 2 native libraries (x86_64)`,
  `NativeActivity onResume, native=Hello from C++, caught std::out_of_range, callBack(12)=145`,
  `gesher-app: com.gesher.nativeapp.NativeActivity onResume` and
  `gesher-app: done`): gesher-app extracts `lib/x86_64`, the Activity's
  `onCreate` calls `System.loadLibrary("nativeapp")` through the app's
  `PathClassLoader`, the library loads `libc++_shared.so` from the same
  directory, catches a libc++ exception, and calls back into the Activity
  through C++'s `JNIEnv::CallIntMethod` (which uses the `va_list` form).
- **Step 6 — libandroid and the shim's gaps.** `libandroid.cc`,
  `posix_bionic.cc`, `socket_bionic.cc`, `signal_bionic.cc`,
  `time_bionic.cc` and the stdio additions (see "Pieces"). `nativeapp.apk`
  now carries `assets/hello.txt` (and `assets/data/inner.txt`), its library
  links `-landroid -llog`, and the Activity's `onCreate` calls
  `platformChecks(getAssets(), dataDir)`; one gesher-app run gives both
  nativeapp lines. **ci `39987881014`, green on windows-2022 and
  windows-2025** (all earlier lines still pass):
  `PASS  native libs: gesher-app runs nativeapp.apk; libandroid assets/looper and libc sockets/readdir/std::filesystem/signals from the .so`.
  It requires
  `NativeActivity platform: asset=Hello from an asset, assets=hello.txt, config=ok, sensors=0, looper=ok, mainlooper=armed, socketpair=ok, tcp=ok, getaddrinfo=ok, readdir=a.txt/b.txt/sub, fscanf=ok, filesystem=ok, signals=ok, strftime=ok, sysconf=ok`
  and `NativeActivity main looper: fd callback ran`, i.e.: the asset's
  contents through `AAssetManager_fromJava`/`AAssetManager_open`
  (`AASSET_MODE_BUFFER`, `getBuffer`, `seek`/`read`/`getRemainingLength`),
  a missing asset giving `nullptr`, `AAssetManager_openDir("")` listing only
  the regular file; `AConfiguration_fromAssetManager` and a setter/getter;
  an empty sensor list; on the library's own thread `ALooper_prepare`, a pipe
  with a callback and an eventfd with ident 7 on `ALooper_addFd`, both seen by
  `ALooper_pollOnce` (fd, events, data), then `ALooper_wake` from a third
  thread ending a 10 s poll with `ALOOPER_POLL_WAKE`; a pipe added to the main
  thread's Looper (Java's), whose callback the Java message loop ran before the
  message `onResume` posted; `socketpair` with `poll`, `select` (fortified
  `FD_SET`), `send`/`recv`; TCP over loopback (`bind` to port 0,
  `getsockname`, `SO_RCVTIMEO` round trip, `connect`, `accept`); numeric
  `getaddrinfo` and `EAI_NONAME`; `readdir` names and `d_type`; `fscanf` and
  `getline`; `std::filesystem` (`create_directories`, `ofstream`/`ifstream`,
  `file_size`, `copy_file` (sendfile), `rename`, `recursive_directory_iterator`,
  `canonical`, `current_path`, `remove_all` of 5 entries while a file in it is
  still open); `SIGUSR1` with `SA_SIGINFO` through `raise`, a blocked
  `SIGUSR2` from `kill` pending and delivered by `sigprocmask`, `SIG_IGN`;
  `strftime` (`%Y-%m-%d %H:%M:%S %a %j %z %e|%k|%P`), `timegm`,
  `localtime_r`/`mktime`; `sysconf(_SC_PAGESIZE)` and
  `_SC_NPROCESSORS_ONLN`. With the new shim, `libc++_shared.so` loads with no
  "not implemented (stubbed)" import at all (it had 26).
  The first run of this check (ci `39987006747`) failed only on `remove_all`
  (`ENOTEMPTY`: Windows' delete-pending names), which led to the POSIX
  delete disposition and the share-delete `fopen`.
- **Step 7 — ANativeWindow and EGL/GLES** ([0023](decisions/0023-native-libs-ndk-graphics.md)).
  `libandroid_window.cc`, `egl_gles.cc`, `gen_gl_thunks.py`
  (`ndk_graphics.cmake`); `tests/apps/glapp` (`libglapp.so`, C, `DT_NEEDED`
  libandroid/libEGL/libGLESv3) and `tests/native/gl_window_test.cc`.
  **ci `40013029994` (commit a6b8891), green on windows-2022 and
  windows-2025**:
  `PASS  native libs: ANativeWindow_lock from an NDK .so into a Win32 window, read back with PrintWindow`,
  `PASS  native libs: EGL/GLES 3 and 2 from an NDK .so through ANGLE onto a window surface; glReadPixels`,
  `PASS  native libs: the GLES 3 and 2 frames presented in the window, read back with PrintWindow`,
  `PASS  native libs: the same EGL/GLES window surfaces on WARP`,
  `PASS  native libs: gesher-app runs glapp.apk; ANativeWindow_fromSurface and lock into a Surface, read back`,
  `PASS  native libs: gesher-app runs glapp.apk; EGL/GLES 3 and 2 on a Surface's window from the .so`
  (and every earlier line). `gl_window_test` makes 160x96 windows with
  `gesher_window_create`, shows them and loads `libglapp.so` through the
  loader: the library checks `getWidth`/`getHeight`/`getFormat`, sets RGBA_8888
  with `setBuffersGeometry`, locks (160x96, stride 160, format 1), writes four
  colored quadrants and posts; PrintWindow reads all 15,360 pixels back
  correct. Then, per window, EGL on `EGL_DEFAULT_DISPLAY` ("gesher EGL:
  default display: ANGLE, Direct3D 11 hardware device"; the runners'
  hardware adapter is the Basic Render Driver), `eglChooseConfig` with
  `EGL_RECORDABLE_ANDROID`, `EGL_NATIVE_VISUAL_ID` 1 into
  `setBuffersGeometry`, `eglCreateWindowSurface` on the `ANativeWindow*`, an
  ES 3 (then ES 2) context, `eglGetProcAddress("glClearColor")` called, a
  blue clear and a green triangle (GLSL ES 3.00 with a VAO, then GLSL ES
  1.00), `glReadPixels`: 1,920 green, 13,440 blue, 0 other, `eglSwapBuffers`;
  `PrintWindow(PW_RENDERFULLCONTENT)` then reads the presented frame back
  from the window (center green, corners blue, 1,920 green). The same again
  with `GESHER_EGL_DEVICE=warp` ("Direct3D 11 WARP device"). Through
  gesher-app, `glapp.apk`'s Activity makes windows with gesher-app's
  `NativeWindow` (reflection; Activities have no windows yet), passes their
  `android.view.Surface` to the library (`ANativeWindow_fromSurface`), reads
  the locked frame back with `NativeWindow.capture()` and gets ES 3 and ES 2
  frames checked by `glReadPixels`. ES 2 contexts report "OpenGL ES 3.0.0"
  (ANGLE gives the newest compatible version, as Android drivers may). The
  first runs found that Windows widens a captioned window's client area to
  about 120 pixels (a 96-pixel request gave a 120-pixel window while
  `ANativeWindow_getWidth` said 96: noted for the graphics track), and that
  on windows-2022 a shown window's read-back can precede its repaint (the
  test retries for up to 2 s); copying the screen under the window never
  sees it on the runners.
- **Step 8 — NativeActivity** ([0032](decisions/0032-native-libs-native-activity.md)).
  `native_activity.cc`, `choreographer.cc` (`native_activity.cmake`), one row
  in libandroid_runtime's table, `ProxyJniEnv`/`ProxyJavaVm`/`EnterLoadedCode`
  in the JNI bridge, a `mount` stand-in with no storage volumes (NativeActivity
  asks for `getObbDir`/`getExternalFilesDir`, which threw without one).
  `tests/apps/nativeactivity`: `android:hasCode="false"`, its Activity
  `android.app.NativeActivity`, `lib/x86_64/libnativeactivity.so` (C, API 33,
  the NDK's `android_native_app_glue` built in, entry point named by
  `android.app.func_name`). **ci `40056663098` (commit 8752003), green on
  windows-2022 and windows-2025**:
  `PASS  native libs: gesher-app runs nativeactivity.apk (NativeActivity, no Java code): ANativeActivity_onCreate, GLES 2 on the Activity's window (glReadPixels, PrintWindow), AChoreographer, a click and a key through AInputQueue, an ANativeWindow_lock frame; WM_CLOSE finishes it (single process)`,
  `PASS  native libs: the Gesher device: nativeactivity.apk's process (started by the system server) runs the NativeActivity in its own window: GLES 2, AChoreographer, a click and a key reach the .so; Escape calls ANativeActivity_finish, the process ends`
  (and every earlier line). Each requires, in the order of the run: the
  func_name entry called with `sdk 36`, the data path, an asset manager,
  callbacks and `getPackageName()` through `activity->env` on
  `activity->clazz`; on the glue's thread an asset read and
  `getPackageName()` after `AttachCurrentThread`; the lifecycle START, RESUME,
  INPUT_CHANGED (the AInputQueue), INIT_WINDOW (a 400x800 window, format 1),
  GAINED_FOCUS, and on the main thread onContentRectChanged (0, 0, 400, 800)
  and onNativeWindowRedrawNeeded; EGL 1.5 on ANGLE, a 400x800 window surface,
  glReadPixels 40,000 green / 280,000 blue / 0 other, `eglSwapBuffers`; the
  refresh rate callback (the period of the monitor Windows reports), a vsync
  callback with three consistent frame timelines, 30 `postFrameCallback64`
  frames with increasing times no closer than a refresh period; the window
  read back with `PrintWindow(PW_CLIENTONLY | PW_RENDERFULLCONTENT)` (40,000
  green, 280,000 blue, the triangle centred); a posted WM_LBUTTONDOWN/UP at
  (100, 150) reaches the library as AMotionEvent DOWN/UP at (100, 150)
  (`SOURCE_MOUSE`), which destroys its EGL surface and draws an
  `ANativeWindow_lock` frame (400x800, stride 400, RGBA_8888) read back as
  1,600 white pixels at the click and 318,400 red; a posted WM_KEYDOWN/UP of
  A arrives as AKEYCODE_A (scan code 30) down and up; then WM_CLOSE (single
  process) or Escape, on which the library calls `ANativeActivity_finish`
  (device), ends it: PAUSE, TERM_WINDOW, STOP, INPUT_CHANGED, DESTROY,
  `android_main` returns, the window goes and the process exits 0 (on the
  device the system server ends it). On windows-2022 the GL frame of a window
  shown off the desktop (ADR 0029's hidden mode) reads back all white; the
  check then moves the window onto the desktop (not activated) and reads it
  again, which gives the frame (INFO lines say which); windows-2025 reads it
  where it is. The first full run (ci `40055843083`) passed everything but
  that read-back; its EGL config was ANGLE's first, a 10-bit one (visual id
  43); the app now takes the first 8-bit one, as the NDK's samples do.
- Roadmap: the "ELF loader" box (ci `39955700023`), the
  "`System.loadLibrary` of an app's NDK library from its APK's `lib/x86_64`,
  with JNI calls both ways" box (ci `39981957010`) and the bionic box
  (libc, libm, libdl, liblog and libandroid's non-graphics APIs, ci
  `39987881014`; `libc_test.so` covers libm, libdl and liblog, the app covers
  libc and libandroid) are ticked, the NDK graphics box (`ANativeWindow`
  and EGL/GLES from an app's `.so`, ci `40013029994`), and the NativeActivity
  box (ci `40056663098`).

### Not done / stand-ins in what exists

- **Thread setup for initial-exec TLS.** The stack guard (`%gs:0x30`) and
  `__tls_get_addr` work on any thread; `%fs:0`-derived (initial-exec)
  accesses need the thread's block, made by `SetupThreadTls()`: the shim's
  `pthread_create` threads, the JNI bridge's native entry stub, its
  `JNI_OnLoad` bridge and `AttachCurrentThread`, and `elf_load_test`'s main
  thread call it. Loaded code reached any other way (a `.so` function pointer
  that Windows code calls directly) would fault with a named diagnostic from
  the loader's vectored handler.
- **JNI** ([0017](decisions/0017-native-libs-jni-bridge.md)): `@CriticalNative`
  natives in an app library pass the entry stub untouched, but that is not
  tested. `GetEnv` bridges only the existing JNI `0x0001xxxx` version family;
  the host VM validates individual versions, including older JNI versions.
  JVMTI, ART tooling interfaces and all other families (including later
  standard JNI versions such as JNI 9) return `JNI_EVERSION` and null output
  before any host call. JVMTI remains unimplemented: successful host
  [`GetEnv`](https://docs.oracle.com/en/java/javase/24/docs/specs/jvmti.html#environments)
  calls create environments requiring disposal, and their host tables are
  not guest-callable. This uses the
  [unsupported-version contract](https://docs.oracle.com/en/java/javase/21/docs/specs/jni/invocation.html#getenv),
  without advertising a tooling capability. `tools/test_jni_getenv_boundary.py`
  tests the exact production body against an accepting host; `--source-ref`
  retains identical assertions for a negative control. The guest checks run
  in Windows tracks 40 and 47; the host fixture is not ART/ARM execution.
  `dlsym` results
  other than `JNI_OnLoad`/`JNI_OnUnload`/`Java_*` are raw System V
  addresses. No linker namespaces: all app libraries share one global scope.
- **`dlclose` unloads at the last reference** (N06, issue #738), as bionic's
  `soinfo_unload` does. Every handle that `dlopen`, `android_dlopen_ext`,
  ART's `System.loadLibrary` (through the host `dlopen`) and `RTLD_NOLOAD`
  return holds a reference (an already loaded library is found by the
  identity of its file); `dlclose` releases one (`elf::Close`), and a
  `dlclose` of a handle with none left fails with `dlerror`. When nothing
  keeps a load group any more, its finalizers run (each library's
  `DT_FINI_ARRAY` in reverse, then `DT_FINI`, libraries in reverse order of
  initialization, all before any of them is withdrawn), it leaves `dlsym`,
  `dl_iterate_phdr` (`dlpi_subs` counts it), `dladdr` and the arm64
  translator's code ranges, the JNI entry stubs made for its functions are
  forgotten, and its pages are unmapped. The next `dlopen` maps it afresh:
  its constructors run again over fresh `.data`/`.bss`, which is what an
  engine that unloads and reloads its libraries in one process (Unity's
  `libmain.so` reloading `libunity.so`/`libil2cpp.so`) needs. What keeps a
  library loaded:
  - another open reference to it or to any library of its load group (bionic
    counts references on the group's root);
  - a live library whose `DT_NEEDED` names it, or whose relocations bound to
    it, also through gesher's global-scope fallback (bionic counts only
    `DT_NEEDED`; keeping the bound library is the safer choice here);
  - `RTLD_NODELETE` or `DF_1_NODELETE`, and the main executable. `RTLD_GLOBAL`
    alone does not keep a library, as in bionic;
  - a pending `thread_local` destructor (`__cxa_thread_atexit_impl`) of the
    library, until it ran, and an NDK camera or sensor callback (lifetime
    pins); a library whose finalizer registers one is still finalized but
    stays mapped until the destructor ran;
  - an `atexit`/`__cxa_atexit(…, NULL)` registration of its code, or
    `pthread_atfork` handlers registered without a dso: those run for the
    life of the process, so the library stays loaded for good. Entries with
    the library's `__dso_handle` do not keep it: its own finalizer's
    `__cxa_finalize(dso)` runs its `__cxa_atexit` entries and then
    unregisters its `pthread_atfork` handlers (the NDK's `pthread_atfork`
    passes the dso), as bionic's `__unregister_atfork`, waiting for a fork
    that is running handlers; a fork after the unload runs none of them;
  - a library in a caller's reservation (see `android_dlopen_ext` above),
    whose TLS module stays registered with it.
  A library with thread-locals (`PT_TLS`) is unloaded like any other, as in
  bionic: once no pin is left (a pending `thread_local` destructor may still
  use its TLS), its TLS module is retired before its pages go. On x86-64
  (`compat/elf/tls.cc`) its static range is cleared in every thread and free
  for a later module, every thread's dynamic copy is freed, threads set up
  later no longer copy its image, and other threads drop their cached
  addresses on their next `__tls_get_addr`; module ids are never reused, so a
  reload is a new module (a new `dlpi_tls_modid`) with its initial values in
  every thread, also in a thread that was alive across the unload. A
  `__tls_get_addr` with a retired module's id ends the process with a
  message instead of returning freed storage. On arm64 the translator's
  `tls_retire` (API version 5) clears the range in every guest thread's
  block and frees it; the reload's publication writes its image into every
  thread.
  A `dl_iterate_phdr` callback running for a library keeps its pages mapped
  until it returns. A `dlopen` from a finalizer of a library being unloaded
  does not return that library; a `dlopen` from another thread is serialized
  with the unload under the loader's lock and then loads a fresh copy. In a
  forked child, libraries another thread was finalizing at the fork stay
  loaded and are never finalized again. Each `dlclose` with
  `GESHER_TRACE_DL` set names the libraries it unloads or keeps and why
  (open references, a pin, nodelete, a reserved mapping, `DT_NEEDED`,
  relocation-dependent), and each `dlopen` its flags. Full ART class-loader
  unloading does not exist (ART never closes its handles). Tested by
  `tests/native/dlext_test.c` (x86-64 and arm64-v8a: reload, `RTLD_GLOBAL`,
  `RTLD_NODELETE`, `RTLD_NOLOAD`, an open racing a close, a `PT_TLS` library
  reloaded with fresh thread-locals in the main thread and in one alive
  across the unload, 200 TLS load/unload cycles), `tools/test_elf_finalizers.py`
  (the production collection, pins, the open's wait, the forked child and TLS
  retirement before the unmap), `tools/test_elf_tls_rollback.py` (x86-64
  retirement, stale caches, reuse and 200 cycles),
  `tools/test_arm64_tls_lifecycle.py` and `tools/test_arm64_*_rollback.py`
  (the translator's and native bridge's `tls_retire`) and
  `tools/test_jni_stub_retirement.py`; `tests/native/elf-close-lifecycle` is
  the standalone Android/Linux oracle.
- **libc++**: every import of the NDK's `libc++_shared.so` now resolves.
  Locales other than C/UTF-8 do not exist (collation and `strftime_l` are the
  C locale's). Symbolic links: `symlink` fails with `EPERM` and `readlink`
  with `EINVAL` (gesher-base's), so `std::filesystem`'s symlink operations
  report errors.
- **Signals** (`signal_bionic.cc`) are the shim's own bookkeeping, since
  Windows has none: a signal for the calling thread runs its handler before
  `raise`/`kill`/`pthread_kill`/`tgkill` returns; one for another thread (or
  blocked) is pending and runs at that thread's next delivery point (lowering
  its mask, `sigsuspend`/`pause`, and the shim's sleeps, `poll`, `select`,
  `epoll_wait`, `ALooper_pollOnce`). `tgkill`/`tkill` (also as raw
  `syscall(SYS_tgkill/SYS_tkill)`, both ABIs' numbers) address any live thread
  of the process by its `gettid()` ID with Linux's errors (`EINVAL` for a bad
  signal or ID, `ESRCH` for an exited or unknown thread or another thread
  group; signal 0 checks existence); a thread of another process can only be
  checked (signal 0), a signal for it is `ENOSYS`. A thread running
  translated ARM64 code is stopped at the translator's next block boundary to
  take a signal queued for it, and an ARM64 `SA_SIGINFO` handler gets Bionic's
  arm64 `ucontext_t` with the guest registers there (as Chromium's SIGURG
  stack sampler reads them; its FPCR/FPSR changes do not reach the interrupted
  code). A thread-directed signal the target does not block also interrupts
  its futex wait (`syscall(SYS_futex, FUTEX_WAIT*)`: the handler runs, then an
  untimed wait restarts under `SA_RESTART`; a timed one, or one whose handler
  lacks `SA_RESTART`, returns `EINTR`, as Linux's restart rules give) and the
  shim's pthread waits (a spurious wake after the handler), through
  `gesher/futex_interrupt.h`. x86-64
  code cannot be interrupted, and other blocking calls take the signal only at
  a delivery point. Not done: **synchronous signals from faults** (`SIGSEGV`,
  `SIGBUS`, `SIGFPE`, `SIGILL`, `SIGTRAP`) do not reach the `.so`'s handlers
  (a crash reporter's): Windows exceptions in loaded code go to ART's fault
  handling and the loader's diagnostics; the handler gets no machine context
  (`ucontext` is zeroed); `alarm`/`setitimer` timers; `kill` of other
  processes is `ESRCH`. `sigaltstack` follows Linux (`SS_ONSTACK` while in
  use, `EPERM` for a change then, `SS_DISABLE`, `SS_AUTODISARM`,
  `MINSIGSTKSZ`/`ENOMEM`), and an `SA_ONSTACK` handler runs on the supplied
  stack: an x86-64 handler on a switched stack, a translated ARM64 handler
  with its guest stack pointer there (`gesher/signal_stack.h`). A `SIG_DFL` that would
  terminate does (`abort()` for the core-dumping signals).
- **libandroid stand-ins**: sensors (none), tracing (off), performance hints
  (unsupported; `APerformanceHint_getManager` returns `nullptr`, sessions
  fail cleanly), OBB mounting (unsupported; scanning works),
  (AChoreographer follows the real display: see `choreographer.cc` above). Not provided at
  all (they bind to the aborting stubs):
  `ASurfaceTexture_*`, `AHardwareBuffer_toHardwareBuffer`, `ASurfaceTransaction_fromJava`,
  `ASurfaceTransaction_setLuts`, `AThermal_*`,
  `ASharedMemory_dupFromJava`, `android_getaddrinfofornetwork` & co.
  AInputReceivers are refused (null): no input channels for layers.
- **NativeActivity** (0032): `onConfigurationChanged`, `onLowMemory` and
  `onSaveInstanceState` are dispatched but nothing in CI triggers them;
  `showSoftInput`/`hideSoftInput` reach InputMethodManager, which shows no
  soft keyboard on Windows; `setWindowFormat`/`setWindowFlags` reach the
  Window, but the window session ignores formats (a `Win32Surface` is 8-bit
  RGBA: NativeActivity's default RGB_565 is not honoured, so a library that
  locks the window without `ANativeWindow_setBuffersGeometry` gets RGBA_8888)
  and most flags. A GL window shown off the desktop (hidden mode) may not be
  readable with PrintWindow on windows-2022 (above). The test app's switch
  from EGL to `ANativeWindow_lock` on the same window is valid on Android too
  (the EGL surface is destroyed first).
- **Graphics limits**: EGL window surfaces need a Gesher window (a
  `Win32Surface`, found by `gesher_window_hwnd`); other `ANativeWindow`s give
  `EGL_BAD_NATIVE_WINDOW`; pixmap surfaces are passed through to ANGLE and
  fail. An ES 2 context is ANGLE's ES 3.0 (backward compatible, as Android
  drivers may do). GLES 1 (`libGLESv1_CM.so`) resolves but is untested.
  `ASurfaceTexture` is not provided. `eglDestroySurface` of a surface that is
  still current releases the window at once (Android defers it).
- **AHardwareBuffer and ASurfaceControl limits** (ADR 0089): local fence
  creation records asynchronous DXGI completion. Exporting a native fd waits
  for completion outside ANGLE's mutex and returns an immutable native event;
  this preserves server-wait isolation with ANGLE's shared immediate queue,
  but native export still costs CPU/GPU overlap. Of the `sync_file`
  ioctls only `SYNC_IOC_FILE_INFO` is provided (one signaled fence, timed
  when Gesher saw it complete); `SYNC_IOC_MERGE` fails with `ENOTTY`. GPU writes to a buffer reach another process's mapping
  only after the writing process reads the buffer back (a CPU lock there, or
  when it sends the buffer); a window's layers and frames the app posts to
  the same window directly replace each other; damage regions, data spaces,
  HDR metadata, frame rates and frame timelines are accepted without effect;
  the stats have no present fences (-1) and previous release fences of -1;
  YUV, multi-layer, protected and video-encoder buffers are not served;
  layers under an `ASurfaceControl_fromJava` layer are not shown (Gesher's
  Java SurfaceControls are stand-ins).
- **The test APK** is built against the public SDK's `android.jar`
  (platform 36 r2), not Gesher's framework classes; its native code is API 26
  (emulated TLS) and its `libc++_shared.so` is the NDK's.
- The stack cookie is the TEB address: correct, not secret.
- Un-rewritable `%fs` forms (other TCB displacements, RIP-relative, VEX with a
  register-based `%fs` operand, partial writes of the base register) load as
  `int3` sites that abort with a message if reached; none occur in the test
  libraries.
- Shim gaps left: `fork`/`exec*`/`posix_spawn`/`popen`/`system`, `getopt`,
  `getpwnam`/`getpwuid`, `dl*` namespaces, `wordexp`/`glob`, `iconv`,
  `strptime`, `wprintf`/`fwprintf`/`vfwprintf`/`fgetws`/`wscanf`,
  wide-character `%ls` in `scanf`, and `__system_property_get` (every
  property reads as ""). `fcntl` record locks always succeed (not modelled).
  `environ` is the environment as the shim found it. Missing **function**
  imports load as stubs that print the name and abort when called; missing
  **data** imports load as inaccessible placeholders that name the symbol if
  touched.
- `__system_property_get` returns "" for everything; `__android_log_*` writes
  `P/tag: text` to stderr.
- Closing a library (its last reference) unmaps it and releases its TLS
  (see the dlclose entry above); a library in a caller's reservation keeps
  both until the caller unmaps the reservation.

### After that (not started)

- The remaining shim gaps as real apps need them; `ASurfaceTexture`; Java
  HardwareBuffer's natives beyond ImageReader images' buffers (and
  `AHardwareBuffer_toHardwareBuffer`); YUV
  hardware buffers (AImageReader); RGB_565 windows.
- Faults in loaded code as `SIGSEGV`/`SIGBUS` to the `.so`'s own handlers
  (crash reporters), chained with ART's fault handling; asynchronous delivery
  to a running thread (suspend, redirect to a handler trampoline, resume).
- Real-world APKs through gesher-app: the NDK samples (hello-jni,
  hello-libs, native-activity: `AChoreographer_postFrameCallback` and an
  RGBX_8888 `ANativeWindow_lock`), and C++ code registering natives from tables.
- A correction to this file's earlier plan: JNI was not "System V on both
  sides already". ART's `JNIEnv`/`JavaVM` tables are Microsoft ABI
  (`GESHER_JNI` only wraps natives the framework registers); the bridge's
  proxies are what make a `.so`'s `JNIEnv` calls work
  ([0017](decisions/0017-native-libs-jni-bridge.md)).

### Open problems and decisions

- `%fs`: solved by load-time rewriting (ADR 0014, revised). Code generated
  at run time inside the app (its own JIT) that uses `%fs` is not covered.
- **Static TLS reserve**: 1 MiB per thread of address space (committed on
  demand); a module beyond it is dynamic-only (general-dynamic works,
  initial-exec relocations against it fail the load with a message).
- The variadic bridge saves all six argument GPRs and eight XMMs regardless
  of `%al`, and assumes a `va_list` the `.so` passes is bionic's (a pointer to
  the 24-byte struct); both hold for NDK clang output.

### Dead ends ruled out

- **`WRFSBASE` per thread** (ADR 0014's first decision): the base does not
  survive kernel entry on windows-2022/2025 (the probe, every run); replaced
  by the load-time rewrite.
- **Matching `%fs` byte patterns without decoding**: the plan's first idea;
  replaced by decoding from FDE starts, which also finds the register-based
  and immediate forms the compiler emits (`cmpl $7, %fs:(%r15)`,
  `addq %fs:0, %r15`) and never mistakes data for a prefix.
- **Forwarding bionic pthread to winpthreads**: impossible; bionic's
  `pthread_mutex_t` is 40 bytes with a different layout than winpthreads', and
  the `.so` allocates the bionic-sized object. The shim implements the ABI
  directly instead.
- **`va_start` in a `sysv_abi` function** (to forward `printf`): not allowed
  on Windows targets; the assembly trampolines in `stdio_bionic.cc` replace
  it.
- **File-backed fixed segment mappings** for `PT_LOAD`: done (ADR 0080).
  Until then the loader copied every segment into anonymous memory, so each
  library was private, resident and charged to commit in full (libwaze.so: a
  67 MB private region per Waze process). While a process maps a library,
  its file cannot be truncated (`ERROR_USER_MAPPED_FILE`, so opening it with
  `O_TRUNC` to rewrite it fails) and writes to it in place reach the running
  code, as on Linux; renaming or deleting it works (POSIX semantics), and the
  installer stops the package and writes a new code directory on update.

### How to work on this

- Loader/shim logic can be syntax-checked locally without AOSP or WSL with the
  WinLibs UCRT `g++` already on the machine:
  `g++ -std=gnu++20 -fsyntax-only -Wall -Wextra -Werror -mfsgsbase -DGESHER
  -D_FILE_OFFSET_BITS=64 -D_WIN32_WINNT=0x0A00 -I compat/elf/include
  -I compat/elf -I compat/bionic/include -I compat/bionic
  -I compat/posix/include <file.cc>`.
  It is not the CI toolchain (llvm-mingw clang) but catches most `-Werror`
  issues cheaply before a full CI build; clang still finds a few more (e.g.
  `-Wunused-const-variable`).
- Poll CI gently (`gh run watch -i 90`, or the unauthenticated
  `https://api.github.com/repos/gesher-runtime/gesher/actions/runs/<id>`):
  several agents share the token and GitHub's secondary rate limit has
  blocked `gh run view` for minutes at a time.
- Full verification is CI only: `gh workflow run ci --ref wip/native-libs`
  (the reusable `native-libs.yml` runs because `ci` calls it; it cannot be
  dispatched on its own until it reaches the default branch).

## native2 track: shim gaps, platform dlopen, file-system leftovers (ADR 0057)

native3 follows this verified track; its current work is described in
[ADR 0062](decisions/0062-native3-ndk-coverage.md) and
[the brief](handoff/tracks/native3.md). The software Bitmap/Minikin font
foundation is merged as f677944, fully verified at 1e881b5 in ci 40344682373
attempt 2. Process's proc-line/file/parser follow-up is fully verified in
ci 40367959106 at 644e7f8, with both zero-failure Windows summaries, package
cleanup and required e2e logs personally read; newer Unicode source does not
inherit that result. Remaining public API coverage and filesystem limits
stay open. The Unicode bridge replaces Windows ICU/16-bit CRT classification/
case mappings with pinned ICU4C. Full ci 40386670586 at 6f6ac6f verifies every
code point and four invalid values for 14 plain/locale entries against the
locked ICU4X beta2 reference, plus NDK boundaries/handles/errors in both
ABIs/modes. Both zero-failure summaries, package and required e2e logs are
personally read. wcwidth, collation and other wide/POSIX contracts remain
open; see handoff/tracks/native3-unicode.md.

Design: [ADR 0057](decisions/0057-native2-shim-and-filesystem.md). Brief:
`docs/handoff/tracks/native2.md`. Branch `wip/native2`.

### What was added
- `compat/bionic/extra_bionic.cc`, `extra_sys_bionic.cc`, `zlib_bionic.cc`
  (+ `extra_bionic.h`): registered first in `shim.cc`'s `Table()`, so the
  core files' definitions win. libm extras and the x86-64 fenv, div/ldiv,
  rand48, getopt/getopt_long (GNU permutation), mkstemp family, pwd/grp,
  strverscmp and `*_l` forms, all 32-bit wchar_t string/class functions,
  wprintf/fwprintf/fgetws, unlocked stdio, fmemopen (read), strptime,
  `__system_property_*` (runtime's properties via libandroid.cc, else
  `$ANDROID_ROOT/build.prop`), android_get_application_target_sdk_version;
  sem_*, sched_*, pthread spin/barrier/rwlockattr/timed+clock forms,
  getrusage, times, utime(s), clock_nanosleep, sysinfo, prctl, getrandom,
  getentropy, memfd_create, madvise, dup3, tgkill, flock, lockf,
  posix_fadvise/fallocate, inotify_*, **setjmp/longjmp/sigsetjmp for x86-64**
  (asm; were missing: libpng/libjpeg aborted); libz.so (shadow z_stream, gz*).
- `shim.cc`: `dlopen` of platform libraries by name and `/system/lib64`
  path (pseudo handles, `PlatformLibraryHandle`), bare names searched in app
  library dirs (noted by `jni_bridge.cc`) and `$LD_LIBRARY_PATH`; `dlsym`
  falls back to the shim table for RTLD_DEFAULT and library handles.
- `cxx_bionic.cc`: bionic's `libstdc++.so` (the platform library on every
  device, and the NDK's "system" C++ runtime). It registers exactly the LP64
  exports of `bionic/libc/libstdc++.map.txt` (android-16.0.0_r4):
  `_ZSt7nothrow`; `_Znwm`, `_Znam` and their `RKSt9nothrow_t` forms;
  `_ZdlPv`, `_ZdaPv` and their nothrow forms; `__cxa_guard_acquire`,
  `__cxa_guard_release`, `__cxa_guard_abort`; `__cxa_pure_virtual`. The sized
  deletes that bionic's `new.cpp` defines are local in the map and are not
  exported. `dlopen("libstdc++.so")` (probe `__cxa_guard_acquire`) succeeds
  because of them; before, it failed with "library not found" (the NetEase
  Yidun packer's `libnesec.so` opens it). Semantics follow bionic:
  - operator new/new[] call the shim's `malloc` (so their memory crosses with
    `free`, and `malloc`'s with operator delete); on failure they end the
    process as `async_safe_fatal` does ("new failed to allocate N bytes",
    "new[] ..."): stderr, the log (tag `libc`, FATAL), the abort message,
    then `abort()` (a SIGABRT handler runs). The nothrow forms return null.
    Delete calls `free`;
  - the guards use bionic's state word in the first four bytes of the 64-bit
    guard (0 not started, 1 complete, 0x100 underway, 0x200 underway with a
    waiter), so the compiler's inline check of the first byte (bit 0 on
    arm64) agrees. A waiter sleeps in `WaitOnAddress` on the word while it
    is 0x200, as bionic's futex wait does; release/abort wake every waiter
    when one announced itself;
  - `__cxa_pure_virtual` ends the process with bionic's message.

  An arm64 guest calls the same entry points through its host-call
  trampolines (integer and pointer arguments only, no guest-specific form).
  Symbol lookup is unchanged: relocations search the object, its dependencies
  and every loaded object before the shim, and `dlsym(RTLD_DEFAULT)` searches
  loaded objects first, so an app's own `libc++_shared.so` (or a static
  libc++) keeps its operator new and guards. As for every platform library,
  `dlsym` on any platform handle reaches the whole shim table, and a
  translated guest's bound import and the `dlsym` result are different
  addresses for the same host function (trampoline vs. host entry).
  Tests: `tests/native/libstdcxx_test.cc` (x86_64 via `elf_load_test`,
  arm64-v8a via `arm64_elf_test`: exports, new/delete, the guard protocol,
  eight threads racing on a guard with abort and retry, compiler-generated
  guards) and `tests/native/libstdcxx_order_test.cc` (an app library with
  `libc++_shared.so`). The fatal paths are not exercised.
- `compat/arm64/dll/guest_libc.cc`: the ~50 fallbacks removed (now in the
  shim); pseudo dlopen handles removed; kept arm64-specific: stat/epoll,
  syscalls (+inotify, flock numbers), setjmp, getauxval, FP environment, and
  new O_DIRECTORY/O_NOFOLLOW/O_DIRECT/O_LARGEFILE translation for
  open/openat/fcntl (libc++ remove_all failed on arm64 without it).
- gesher-base: `<sys/file.h>` + `flock` (system.cc), stat execute bits
  (stat.cc), inotify `IN_MODIFY` at write (`InotifyNoteWrite`, fd.cc,
  unistd.cc, inotify.cc). ART patches 0570 (dex canonical location through
  symlinks), 0571 (ScopedFlock on). `21-posix.ps1` exclusions for those two
  gtests removed; `posix_probe.cc` mode check now masks 0666.
- Tests: `.github/workflows/native2.yml` (job `native2` in ci.yml; artifact
  `native2` into `dist/native2`), `tests/native2/*`, `tests/apps/native2app`,
  `tests/windows/tracks/44-native2.ps1`.

### Status and next steps

_Last updated 2026-10-26 (continuation after handover)._

- **Verified: ci 40296960603 at d380a3e0190f5b418cfa3ee042691db601092e25.**
  Personally read every job's conclusion (success/skipped), all 26 native2
  PASS lines per runner, and both `0 test(s) failed` summaries. Both ABIs
  pass extras (Unicode BMP/supplementary case/classes, datagram batches,
  timeout/header bounds, mremap growth/copy/shrink), platform dlopen/dlsym,
  file checks, import gates, seven third-party executable tests and APKs
  in single-process/device modes. ART gtests pass 233/120 (3/1 exclusions).
  Package checks install, launch, input and uninstall cleanup; e2e reports
  `0 unexpected failures` (TIC-80 remains an owned surfaces known failure).
  No retry was needed. Merged later integration 5fc521a; its diff from the
  verified tree is docs only.
- Remaining native/POSIX work is assigned to native3 (ADR 0062 reserved;
  docs/handoff/tracks/native3.md). In particular the public NDK API report
  still contains missing functions: a passing real-app import gate does not
  establish complete NDK coverage. Platform handles absent in this run are
  libjnigraphics, libmediandk, libcamera2ndk and libvulkan. Windows ICU data
  version parity, record locks and cross-process inotify are not closed.
- The run/failure notes below are historical and explain the fixes.

- Read ci 40285714522's windows-2025 job log (121456663287): it ends with
  `12 test(s) failed`. The dalvikvm and APK checks all call the missing
  `android_get_device_api_level` and abort with exit -1073740791; the loader
  names that unresolved function. Added the System V entry to the common shim,
  reading `ro.build.version.sdk` through the existing property bridge for both
  ABIs. The existing extras check compares it with that property. Not verified
  yet: rerun full CI after merging the current integration branch.
- Running: ci 40291049581 at e1e99c0 (the API-level fix plus integration
  a462e9c). Integration has since merged windows3 as 80cb28b; after reading
  these results, merge the latest integration before the final verification.

- ci 40291049581 failed on both runners (8 checks each). The API-level
  abort is fixed: extras now reaches a Greek case-mapping failure, while
  dlopen/files and the third-party program runs pass. The import gate reports
  `mremap`, `__cmsg_nxthdr`, `sendmmsg`, `recvmmsg`, plus executable-only
  `__libc_init`. Added the missing shim entries, datagram batch/timeout tests,
  ancillary-header bounds checks and anonymous remap growth/copy/shrink tests.
  Wide case and classification use Windows' ICU C API instead of the CRT C
  locale or treating every supplementary character as a letter. Tests cover
  Greek, Deseret, emoji, an unassigned code point and WEOF. Windows ICU's data
  version can differ from AOSP's ICU; full version parity is not established.
  The symbol generator now marks __libc_init as launcher-owned only for an
  ELF with PT_INTERP; the report names it separately. Its existing real
  gesher-exec program runs exercise startup; no dummy dalvikvm export was added.
  Local g++ syntax checks pass for the four changed Gesher implementation files
  with the build's WIN32_LEAN_AND_MEAN/NOMINMAX defines (the first invocation
  omitted them and hit Winsock header collisions in socket.cc). The NDK tests
  and runtime behavior still need CI.
- Running: ci 40296960603 at d380a3e, including integration a98dda9
  (windows3). Verify both ABIs, both runners and the full job set before merge.

- Tip includes merge of origin/phase4/integration 8ff9219 (exec2).
- **ci 40263281040** (commit before the setjmp fix, both runners): build
  green; art_libartbase_tests 233 passed (3 excluded) and
  art_libdexfile_tests 120 passed (1 excluded) — i.e. ScopedFlockTest and
  GetDexCanonicalLocation now pass; posix probe PASS; all other tracks green
  (one media tone-frequency FAIL on windows-2025 only, not this track's).
  native2 PASS lines there: x86_64 zlib example, minigzip, SQLite (WAL, FTS5),
  OpenSSL, libc++; arm64 zlib example, minigzip, pngtest, tjunittest, SQLite,
  OpenSSL. FAILs then: x86_64 pngtest/tjunittest (setjmp missing → fixed),
  arm64 libc++ remove_all (open flags → fixed), and every dalvikvm-based
  check (the script ran dalvikvm from RUNNER_TEMP while $bcp is relative →
  fixed: N2Run now defaults to the current directory).
- **ci 40285714522** (commit b6a7d88: setjmp, arm64 flags,
  cwd fix) was **in progress** at stop; build green; tests not seen. Check
  its `test (windows-2022/2025)` logs for `native2` lines first.
- Not yet verified at all: the dalvikvm checks (extras/dlopen/files parts),
  the symbol-coverage gate (`native2 symbols ...` INFO lines list what the
  e2e apps / third-party programs import that the shim lacks — close those),
  the native2app APKs single process and on the device.
- Next steps: read 40285714522's results; fix what the native2 lines report
  (expect some symbol gaps and possibly test-expectation tweaks); rerun ci;
  when green on both runners, tick roadmap boxes (Phase 6/7) and fill
  this section with the PASS lines; merge origin/phase4/integration again
  before the final run.
- Pitfalls: the Bash tool collapses `\` in heredocs/inline python (it broke
  asm strings and a NUL once) — write such scripts with the Write tool.
  CI artifacts cannot be downloaded locally (NetFree blocks the blob URL);
  read job logs via `gh api repos/.../actions/jobs/<id>/logs`. g++'s
  syntax check works for the shim, but top-level `asm` with `.text` fails to
  assemble under g++ (SEH) for existing files too — clang is fine.
