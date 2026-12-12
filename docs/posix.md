# gesher-base's POSIX layer: paths, /proc, time zones, inotify, processes, ART's gtests

Phase 1 items closed by the posix track (branch `wip/posix`). Design:
[ADR 0045](decisions/0045-posix-paths-tz-procfs.md), on top of
[0005](decisions/0005-posix-layer.md), [0008](decisions/0008-linux-abi.md),
[0009](decisions/0009-socket-fds.md) and [0010](decisions/0010-paths.md).

## What is there

| Area | Where | What |
|---|---|---|
| Other drives | `compat/posix/src/path.cc` | `/mnt/<drive>/...` is `<DRIVE>:\...`; `getcwd`, `realpath`, `readlink` give it back for a drive other than the current one, so no Linux path has a colon |
| Path calls | `src/fsops.cc`, `src/links.cc`, `src/path.cc`, `src/stat.cc`, `src/dirent.cc`, `src/ftw.cc` | `access`/`faccessat`, `rename`/`renameat`/`renameat2` (atomic replace, POSIX semantics), `remove`, `unlink`/`unlinkat`/`rmdir` (POSIX delete, read-only files too), `chdir`/`fchdir`, `chmod`/`fchmod`/`fchmodat` (owner write bit = read-only attribute), `creat`, `open`'s mode and `O_NOFOLLOW`, `fopen`/`freopen` (over `open`, binary, `x`/`e`), `symlink`/`readlink`/`link` and their `*at` forms, `lstat` and `fstatat(AT_SYMLINK_NOFOLLOW)` of symbolic links, `mkdtemp`/`mkstemp`/`mkostemp`/`mkstemps`, `nftw`/`ftw`, `fdopendir`/`dirfd`/`readdir_r`/`telldir`/`seekdir`; UTF-8 names and paths past `MAX_PATH` everywhere |
| Reserved characters | `include/gesher/reserved_names.h`, `src/path.cc`, `src/dirent.cc`, `src/links.cc`, `src/inotify.cc` | a name with `< > : " \| ? *` or a control character (Firebase's `frc_...:android:..._settings.xml`, Play Store's `<package>:<process>` directories) is stored with each such character as U+F000 + c, as Cygwin does, and read back as given; the Windows root of a path (`C:` before a separator, `\\?\`, UNC) keeps its own ([ADR 0083](decisions/0083-reserved-file-name-characters.md)) |
| /proc | `src/procfs.cc` | `/proc/self` (and `/proc/<own pid>`): `cmdline comm environ status stat statm maps mounts`, `fd/<n>` links, `map_files/<start>-<end>` links, `task/<tid>/{comm,stat,status}`, `exe`, `cwd`; `/proc/meminfo cpuinfo uptime mounts`. An fd open on a name stays a /proc file or directory (`fstat`, `fstatfs`, `readlink` of `/proc/self/fd/<n>`, `getdents64`, the `*at` calls) |
| Time zones | `src/windows_zones.cc`, `gen_windows_zones.py`, `compat/libcore/collect-tzdata.sh` | `/etc/timezone` = Windows' zone as an IANA id (CLDR windowsZones from the pinned ICU, by the user's region), which libcore's `TimeZone.getDefault()` reads; the tzdata module's files from `system/timezone` in `dist/tzdata` and the installer (`ANDROID_TZDATA_ROOT`) |
| inotify | `src/inotify.cc`, `<sys/inotify.h>` | over `ReadDirectoryChangesExW`, an fd that `poll`/`epoll` wait on; libopenjdk's `LinuxWatchService.c` (`WatchService`) and libandroid_runtime's FileObserver natives are linked in |
| Processes | `src/process.cc`, `src/misc.cc` | `getppid`; `kill` to other processes (signal mailbox), `SIGKILL`/`SIGSTOP`/`SIGCONT` to any; `$GESHER_UID`; `getrlimit`/`setrlimit`/`prlimit`/`getrusage` ([resource-limits.md](resource-limits.md): enforced limits, reaped children's usage); `prctl(PR_SET_NAME)` names the Windows thread too |
| Thread names | `src/pthread.cc`, `<pthread.h>` | `pthread_setname_np`/`pthread_getname_np` enforce the 15-byte limit and a 16-byte read buffer; the calling thread's name is its Windows description, including detached ART threads. Cross-thread host setters use winpthreads with a scoped UTF-8 caller locale. `/proc/self/task/<tid>/comm` truncates descriptions on a UTF-8 boundary. |
| libcap | `src/libcap.cc` | `cap_get_proc`, `cap_set_proc`, ... with empty sets (ART's tests use them) |

## Structured logging and thread names

Structured logging caches the absolute destination and its named mutex. Each
writer, reader and clear operation acquires that mutex before opening the data
file, then closes the data handle before unlocking. The handle denies delete
sharing during that operation. There is no data handle retained by an idle
writer, so ordinary Windows deletion and recreation do not wait for another
process to log again. Rotation and replacement cannot redirect a cached writer
to an old file, and accepted extended paths have no additional 2048-character
name-query limit.

The property lookup uses one local snapshot for the tag and global settings.
An unchanged atomically read generation reuses that snapshot; a changed
generation takes the shared area's mutex before decoding. Writers publish the
generation atomically after the payload and metadata. Log writes remain best
effort, with rollback attempted after an incomplete append; they do not promise
a durable disk flush on each line.

Loggability caches 64 tag priorities in at most 20 KiB per process, keyed by
both property-area identity and its atomically published generation. A miss
records the revision returned with the property snapshot, so a concurrent
writer or device switch cannot attach new values to an old revision. Explicit
tag lengths are preserved; tags longer than 247 bytes use the uncached lookup.
Minimum priority and caller fallback remain per-call decisions. Common unchanged
session/root/destination environment values are compared without temporary heap
strings. Record assembly uses at most 8232 stack bytes and keeps one synchronous
append; it introduces no queue, batching, retained data handle or weaker fatal
visibility. See [NATIVE-13 measurements](performance/native13-logging.md).

Benchmarks from an implementation that retained data handles do not describe
this implementation. Performance must be measured again with these file
lifetimes and the required Windows regression suites.

Host thread IDs and ownership remain winpthreads' responsibility. The adapter
never borrows another thread's native handle. A cross-thread name conversion
temporarily selects UTF-8 only for the calling thread, restoring its locale
and locale mode afterward. The bionic adapter uses its own retained thread
objects under the same registry lock used for retirement; both get/set-name
and prctl share that implementation. UTF-8 descriptions and PR_SET_NAME
truncation stop before a partial character at the 15-byte limit. An unnamed
detached host thread falls back to the executable name; full Linux comm-name
inheritance at thread creation is not implemented here.

## Tests

- `probes/posix/posix_probe.cc` (`posix_probe.exe`, in the build job's
  artifact): paths (Hebrew names, a 12-level path past `MAX_PATH`, rename over
  an open file, directory renames, `RENAME_NOREPLACE`, chmod/read-only,
  fopen modes, hard and symbolic links, mkdtemp, chdir/fchdir), `/mnt/<drive>`
  on TEMP's drive when it is another one (on GitHub's runners it is),
  `/proc/self`, `/etc/timezone`, inotify (create, write, close-write, moves
  with one cookie, attrib, delete, directories, a watched file, oneshot,
  rm_watch, the watched directory deleted, in an epoll, a blocking read), and
  thread names (detached and event-synchronized joinable threads, cross-thread
  UTF-8 under the caller's original locale, empty names, `ERANGE`, `prctl`,
  `/proc/self/task/<tid>/comm`),
  processes (getppid, `GESHER_UID`, SIGUSR1 to a child in `sigwait`, SIGTERM
  default and ignored, SIGSTOP/SIGCONT, SIGKILL, ESRCH), rlimits, libcap.
- `tests/exec/property-host-probe.cc` (mandatory exec3 track): a warmed property
  cache observes another process's value and serial, including batched missing
  names; two writers delete and recreate a log while one stays alive and idle;
  rotation/replacement, cross-process clear, 16 MiB rollover and a log path
  longer than 2200 characters retain complete records.
- `tools/test_structured_logging.py`: complete production logger with a separate
  priority oracle, counted allocations and explicit short/failed-write injection.
  Linux declares its Win32/property adapters and runs ASan/UBSan. The native
  Windows CI shard runs the same contracts with actual mapped property areas,
  files and mutexes, cross-process priority publication, equal-generation device
  switches, inherited-root repair and immediate-exit fatal visibility.
- `tests/native/bionic_key_exit_test.cc` (mandatory native-libs track) also
  exercises the registered pthread/prctl name adapters on joinable and detached
  bionic threads, host pthreads and Windows threads, including remote getters,
  invalid identities and UTF-8 boundaries.
- `tests/dex-libcore/TimeZoneTest.java`: the default zone, the tzdata
  module's data loaded, and `java.util.TimeZone`, `java.time` and
  `android.icu` agreeing; `21-posix.ps1` sets Windows' zone to
  Eastern, Israel, AUS Eastern and UTC in turn and compares the offsets with
  .NET's (Windows' own rules) at every transition of 2025-2027.
- `tests/dex-libcore/LocaleDisplayTest.java`: `Locale`'s display names
  (`getDisplayCountry`/`Language`/`Script`/`Variant`/`Name`, libicu_jni's
  `LocaleNative`) are never null, after natives that leave ICU error codes on
  the stack, at several call depths: libicu_jni hands ICU an uninitialized
  `UErrorCode` and relies on Soong's `-ftrivial-auto-var-init=zero`, which
  `cmake/aosp/icu.cmake` applies too.
- `tests/dex-libcore/WatchServiceTest.java`, `tests/dex-posix/FileObserverTest.java`
  (on framework.jar).
- A Hello whose class path entry is on another drive (`/mnt/c/...`).
- ART's own gtests, below.

All run from `tests/windows/tracks/21-posix.ps1` in ci.yml's test job on
windows-2022 and windows-2025.

## ART's gtests for libartbase and libdexfile

`cmake/aosp/art_gtests.cmake` builds `art_libartbase_tests` and
`art_libdexfile_tests` with every source their Android.bp lists, plus
`common_art_test.cc`, `testing.cc` and a main (`tests/art-gtests/art_gtest_main.cc`)
doing what `art/test/common/gtest_main.cc` does except gtest_extras'
`IsolateMain`, which forks a child per test: the tests run in one process.
`tests/art-gtests/build-test-jars.sh` builds the test jars they read
(`art-gtest-jars-{Main,Nested,Lookup,GetMethodSignature,MultiDex,MainEmptyUncompressed}`).
`.github/workflows/posix.yml` builds both into the `art-gtests` artifact
(on its own it also runs them on both runners); `21-posix.ps1` lays them out
as ART's host test setup expects (a `linux-x86` build tree, core-oj.jar under
`$ANDROID_ROOT/apex/com.android.art/javalib`, `$TMPDIR`).

`patches/art/0450-posix-gtests-on-windows.patch` makes two test sources
compile off Linux: `testing.cc` assigns `std::filesystem::path` to a
`std::string` (a `wstring` path on Windows: `.string()` added), and
`fd_file_test.cc`'s `Rename` test calls `CreateSparseSourceFile`, declared only
`#ifdef __linux__` (the guard also takes `GESHER`); `hex_dump_test.cc` expects
16-digit offsets with `__LP64__`, which ART takes 64-bit Windows to be (patch
`0002`) but the compiler does not define (`_WIN64` added).
`patches/art/0451-posix-fd-file-and-thread-stat.patch` changes libartbase
itself: `fd_file.cc` uses gesher-base's `pread`/`pwrite`/`fsync` (EOF reads 0,
a negative offset is `EINVAL`) and `fcntl(F_GETFD)` (`IsOpenFd`) instead of
ART's own `_WIN32` versions (which report EOF as `EIO` and every fd as open),
and `GetOsThreadStat`/`GetOsThreadStatQuick` read `/proc/<pid>/task/<tid>/stat` (gesher-base's
procfs) as on Linux. `art_gtest_common` also builds
`runtime/common_runtime_test.cc` (libart-runtime-gtest), the fixture of
`flags_test.cc`.

Not built: `base/aconfig_flags_test.cc`, which `static_assert`s the release
configuration's test flag values (`test`, `v_apis` true); Gesher's aconfig
values (`config/aconfig/art.values`) leave them false.

Excluded by name (gtest filter in `21-posix.ps1`):

- `FlagsTests*` (`flags_test.cc`): their fixture, `CommonRuntimeTest`, starts
  a runtime on the host build's whole boot class path (core-libart, conscrypt,
  okhttp, bouncycastle, apache-xml, ...), which the gtest layout does not
  have; the runtime aborts without it.
- `membarrier.private_expedited`, `membarrier.private_expedited_sync_core`:
  they expect a private barrier to fail with `EPERM` before registration;
  Gesher's `art::membarrier` (patch `0014`, FlushProcessWriteBuffers) treats
  registration as a no-op.

- `ArtDexFileLoaderTest.GetMultiDexChecksumsDexFile`: reads
  `art-gtest-jars-VerifierDeps.dex`, which is assembled from smali; the build
  has no smali assembler.

## flock, ScopedFlock and links in dex locations (native2)

The native2 track ([ADR 0057](decisions/0057-native2-shim-and-filesystem.md))
closed three of this layer's leftovers:

- `flock` (`<sys/file.h>`, `src/system.cc`) over `LockFileEx` on one byte at
  offset 2^63 - 2, which blocks only other locks (Windows' locks are
  mandatory: one over the data would block other handles' I/O). A lock
  belongs to the open file object, shared by `dup`s and dropped with the last
  handle, like Linux's per open file description; converting a lock drops it
  first. `patches/art/0571-native2-scoped-flock.patch` turns ART's
  `LockedFile` (ScopedFlock) on; `ScopedFlockTest.TestLocking` runs.
- `patches/art/0570-native2-dex-canonical-location-symlinks.patch`:
  `DexFileLoader::GetDexCanonicalLocation` resolves a location through
  `realpath` when one of its components is a symbolic link (only then:
  realpath also normalizes name case and 8.3 names on Windows, which must not
  move ordinary dex locations); `ArtDexFileLoaderTest.GetDexCanonicalLocation`
  runs.
- `stat`'s execute bits and `IN_MODIFY` at the write: below.

## Known gaps

- NTFS updates a file's directory entry, which `ReadDirectoryChangesW`
  reports, lazily, often when the writer closes the file. Writes through this
  process's `write`/`pwrite` report `IN_MODIFY` at once (native2, ADR 0057);
  writes by another process still only when NTFS updates the entry.
  `IN_OPEN`, `IN_ACCESS` and `IN_CLOSE_NOWRITE` never come; `IN_MOVE_SELF`
  only for a watched file; a watched directory moved elsewhere is not
  reported.
- `fsync`/`fdatasync` without write access (`src/unistd.cc`). Linux flushes a
  regular file through any descriptor, an `O_RDONLY` one included;
  `FlushFileBuffers` needs a writable handle. A read-only descriptor is
  flushed through a second handle opened for writing (`ReOpenFile`), else
  through another descriptor of this process open for writing on the same
  file. When neither exists (the file is read-only, mode `0444`, or an ACL
  denies writing, or another open does not share writing, or the volume is
  read-only, and this process has no writable descriptor for it), `fsync`
  returns 0 after writing the cached data back through a read-only mapping
  (`FlushViewOfFile`). That waits for the data to reach the device, but **does
  not make NTFS commit the file's metadata** (its size and times in the
  directory entry are updated later, lazily) **and does not flush the
  device's write cache**. A power loss right after such an `fsync` can lose
  what the call promised on Linux. Windows offers no stronger flush without
  write access; failing instead would return an error (`EACCES`) that Linux
  never gives for this call. `file_flags_ofd_test` covers the second handle,
  the writable alias (mode `0444` and a denying ACL) and the read-only mapping
  (mode `0444`, a denying ACL and an open that does not share writing); the
  read-only volume (`ERROR_WRITE_PROTECT`) shares the alias and mapping code
  but is not tested, since CI has no read-only volume to open.
- `signal()` is still the CRT's; signal dispositions set with it are not seen
  by `kill` from another process (use `sigaction`).
- Faults (`src/fault_signals.cc`, roadmap #56 N19): a Windows exception
  becomes the signal the same event raises on Linux, with Linux's `si_code`
  and `si_addr` and a `ucontext_t` holding the faulting registers (x86-64
  also `REG_TRAPNO`, `REG_ERR`, `REG_CR2`; arm64 `fault_address`); what the
  handler writes there (pc, registers, stack, flags, FPU/SSE state) is where
  execution continues. Access violations are `SIGSEGV` (`SEGV_MAPERR` with no
  committed page, else `SEGV_ACCERR`), illegal instructions `SIGILL`
  (`ILL_ILLOPN` on x86-64, `ILL_ILLOPC` on arm64), privileged x86-64
  instructions `SIGSEGV`/`SI_KERNEL`, integer division `SIGFPE`/`FPE_INTDIV`,
  unmasked floating-point exceptions `SIGFPE` with the MXCSR-derived code,
  `int3`/`BRK` `SIGTRAP` (x86-64: `SI_KERNEL`, pc after the `int3`), single
  steps `SIGTRAP`/`TRAP_TRACE`, an unreadable page of a mapped file
  `SIGBUS`/`BUS_ADRERR`, and on ARM64 an alignment fault Windows reports
  (`EXCEPTION_DATATYPE_MISALIGNMENT`) `SIGBUS`/`BUS_ADRALN` (not run in CI;
  x86-64 is under "Not covered" below). The handler in
  gesher-base's table runs first (libsigchain's in ART processes, so ART's
  implicit null, stack overflow and suspend checks stay first); a fault it
  declines or has no handler for goes to the loaded `.so`'s own handler
  (`gesher/fault_hook.h`, the bionic shim), as libsigchain passes faults ART
  does not claim to the application's handler. ART does not keep its fatal
  unexpected-signal handler in front of the application's (ART patch 0813):
  as on Android, where debuggerd reports a crash after the app's handlers,
  ART's "Fatal signal" report is the last step for a fault nobody took, and
  the process then ends with the signal's exit status (128 + signal). A
  fault whose signal the thread blocks is not delivered (the default action,
  as `force_sig_fault`). Exceptions that Windows code raises and handles
  itself (breakpoints, single steps, in-page errors, misalignment,
  floating-point and privileged-instruction exceptions) are left to Windows
  when raised in a Windows module (under the Windows directory, other than
  the C runtime), and no fault raised in one reaches a `.so`'s handler or
  ART's report; access violations, illegal instructions, integer division
  and stack overflow there still reach ART's fault handlers, as before.
  `tests/exec/fault_contract.c` checks this against Linux (exec.yml),
  `gesher_posix` and NDK x86-64 programs, and `gesher.FaultArtTest` with
  `tests/exec/fault_art_jni.c` in an ART process (42-exec). Not covered:
  faults in ARM64 code run by the x86-64 translator (the translator reports
  them and ends the process); a `PROT_NONE` anonymous page is only reserved,
  so an access to it reports `SEGV_MAPERR` where Linux reports
  `SEGV_ACCERR`; an access Windows reports at address `~0` (a
  general-protection fault) keeps that address where Linux reports
  `SI_KERNEL` with 0; a misaligned access with `EFLAGS.AC` set raises no
  `SIGBUS` (Windows' own exception dispatch does not return then, before
  any handler of Gesher's runs; `bus` runs on Linux only).
- `/proc/<pid>` exists only for this process; `/proc/self/maps` has no
  `[anon:...]` names, and its device and inode fields are those `stat`
  reports for a mapped file (0 for anonymous memory). Its first read maps
  `/system/bin/linker64` (Gesher's ELF loader under Android's name, ADR 0096)
  for the rest of the process's life, so the list has it, as every process on
  a 64-bit device has its linker; `/proc/self/maps` and `/proc/self/fd` name
  that file `/system/bin/linker64`, as `realpath` does; changes through that
  name fail with `EROFS`.
  For other mapped files, a Windows directory containing whitespace is shown
  through its existing 8.3 alias when Windows provides one without whitespace;
  the library's original basename stays intact. This lets native symbol
  resolvers that read the pathname with `%s` find the real file even under a
  Windows profile containing a space (issue #649). `map_files` uses the same
  pathname, which opens the same backing file. If directory aliases are
  unavailable, the long name remains; whitespace-sensitive resolvers may still
  fail on those volumes.
- An fd open on a `/proc` (or `/sys`) name is a snapshot in an anonymous file
  that carries the name's Linux path (the extended attribute
  `GESHER.PROCFS`): `fstat` reports what `stat` of the name does (size 0,
  procfs's device, the same inode, mode and times: the process's start for
  `/proc/<pid>/...`, boot for the rest), `fstatfs`/`statfs` report procfs
  (`0x9fa0`) or sysfs, and `readlink` of `/proc/self/fd/<n>` gives
  `/proc/<pid>/maps`. `statfs` follows a link at the end of the path as
  Linux does: `/proc/self/exe` reports the executable's volume,
  `/proc/self/fd/<n>` fd n's. A `/proc` directory opens as a directory fd
  that serves `getdents64` and the `*at` calls; `read` of it returns 0 bytes
  rather than `EISDIR`, and `fchdir` to it fails with `ENOTDIR` (the current
  directory is a Windows one; `chdir("/proc")` fails the same way).
  `O_PATH | O_NOFOLLOW` on a `/proc` link (`exe`, `fd/<n>`, `map_files/*`,
  `/proc/self`) opens the link itself: `fstat` reports the link. When the
  temp volume keeps no extended attributes (FAT), a `/proc` directory or
  link cannot be opened (`EOPNOTSUPP`), and a `/proc` file opens as a plain
  snapshot of its content.
- An fd keeps the `/proc/<pid>` it was opened on, as Linux's does: after
  `fork` or `exec` it names the parent's process. Gesher serves
  `/proc/<pid>` only for the process itself, so in the child the `*at`
  calls and `getdents64` on such a directory fd fail with `ENOENT`, as
  `/proc/<parent pid>/...` by name does (on Linux, only once the parent has
  exited). This does not depend on what the parent read before the fork: a
  child never reads on from the parent's listing, it opens the directory
  again at the shared position. `fstat`, `readlink` and the shared position
  still work.
- `/proc/self/map_files` (`dr-x------`) lists a link per file-backed line of
  `maps` (named `%lx-%lx`, as Linux names them; a name in uppercase hex is the
  same link, as the kernel parses it). `readlink` and `lstat` look the one
  mapping up directly (`VirtualQuery`), whatever the number of mappings. A
  link's mode is its file's open mode: `0600` when `mmap` was given an fd open
  for writing, `0400` otherwise; an fd opened on the link (`O_PATH |
  O_NOFOLLOW`) keeps the mode it had then, after a `munmap` too, as the
  procfs inode does. `readlinkat(fd, "")` on such a link fd (any `/proc`
  link, or a symbolic link on disk) reads the link. Following one (`open`, `stat`, `access`,
  `realpath`, `statfs`) fails with `EPERM`, as Linux refuses it to a process
  without `CAP_CHECKPOINT_RESTORE`.
- `getdents64` keeps a stream on the open file description. On disk it is a
  directory handle of its own (the fd's directory opened by its 128-bit file
  ID, not inheritable) that it enumerates with `GetFileInformationByHandleEx`, with a
  4 KB first batch, then 64 KB, freed once the listing ends. For `/proc` it
  is the directory's entries. A call that continues where the last one
  stopped reads on; one at a position the stream did not stop at (`lseek`, a
  process sharing the description after `fork`) makes a new source,
  enumerated from the start and skipped to that position, with no lock held,
  and swaps it in. The stream and its handle go when the last fd on the
  description closes. Calls on one description take turns, as Linux's
  per-file `f_pos_lock` makes them, so threads reading one fd share its
  entries out between them; calls on other fds do not wait. A call resolves
  its fd once, so a `close` and `open` of that number by another thread does
  not turn it to another file. Nothing of a stream is in the fork set, so a
  fork never waits for a `getdents64`. Each stream handle lives in a slot
  registered (under a leaf lock held only to add or remove a slot) before
  the handle is opened, and is stored in it as soon as it is open; a forked
  child closes the slots' handles it inherited and gets new streams, which
  open the directory again at the shared position. Only a fork in the few
  instructions between an open's return and that store, or between a
  slot's removal and its close, leaves the child one stream handle. A
  directory removed while the fd is open lists as empty. The fd's file
  position is the index of the next entry (`d_off` is that ordinal); `d_ino`
  is the inode `stat` reports as `st_ino`: the file ID on disk, procfs's
  inode of the name for `/proc`.
- Positions are ordinals, not cookies: after an `lseek` to a `d_off`, or in a
  forked child, the stream counts entries from the start again, so an entry
  removed before that point meanwhile shifts the rest and one live entry may
  be skipped. A listing read straight through (`readdir`, `rm -rf`) is not
  affected.
- `fstatfs` of a pipe reports pipefs (`0x50495045`), of a socket sockfs
  (`0x534f434b`), of a FIFO the volume that holds its file (as Linux reports
  the FIFO inode's file system; after a rename or unlink, the volume it was
  on when opened), and `statfs` of `/proc/self/fd/<n>` the same
  for them. `fstat` of an fd opened `O_PATH | O_NOFOLLOW` on a symbolic link
  on disk reports the link.
- Permissions are the read-only attribute only: regular files show
  `0755` (`0555` read-only) and `access(X_OK)` holds for every file (native2,
  ADR 0057), as on an NTFS volume mounted on Linux; `chmod` changes only the
  owner write bit.
- A change of Windows' zone while a process runs is not seen: libcore caches
  the default zone (Android resets it on `ACTION_TIMEZONE_CHANGED`).
- `app/build.prop` sets `persist.sys.timezone=UTC`; nothing reads it now (no
  `RuntimeInit`), but if the framework's time zone supplier is ever installed,
  that line would override Windows' zone.

## Status and next steps (2026-10-25, third agent)

**CI-verified green: ci 40198104086 at 2ba7ed6** (every job: build, posix,
package, e2e, test on windows-2022 and windows-2025, 177 PASS / 0 FAIL on
each) and **posix 40198105735** (gtests on both runners). Lines of this track:

- `PASS  art_libartbase_tests: 232 tests passed (4 excluded, docs/posix.md)`
- `PASS  art_libdexfile_tests: 119 tests passed (2 excluded, docs/posix.md)`
- `PASS  posix probe: paths, /proc, /etc/timezone, inotify, processes`
- `PASS  dalvikvm: a class path entry on another drive (/mnt/c/...)`
- `PASS  time zone {Eastern Standard Time, Israel Standard Time, AUS Eastern
  Standard Time, UTC}: ... match Windows at N transitions in 2025-2027`
- `PASS  dalvikvm: java.nio.file.WatchService over inotify`
- `PASS  dalvikvm: android.os.FileObserver over inotify (framework.jar)`
- package: the installer carries tzdata and TZDATA-NOTICES.txt; e2e: every
  app, Puzzles included.

Roadmap Phase 1 boxes ticked: time zone data, paths on another drive + the
CRT's path functions, ART's gtests. The "BoringSSL, epoll and inotify, a
process model" box stays open (BoringSSL is the net track's); its inotify and
process-model parts are noted there.

Then merged origin/phase4/integration 2d88915 (locale, net, media, lifecycle);
ci 40211480836 at e76dde3 is green too (every job; 241 PASS / 0 FAIL on
both runners, package and e2e).

**Remaining gaps:** see "Known gaps" above and the native3 brief. The historical
execute-bit, symbolic-link dex-location and LockedFile gaps are closed by
native2 (ci 40296960603, both runners): native file checks pass, as do
ScopedFlockTest and GetDexCanonicalLocation in ART's 233/120 passing gtests.
The inotify check proves same-process IN_MODIFY before close; it does not
close the cross-process notifications gap.

**Pitfalls met:**
- The Bash tool collapses `\\` to `\` inside commands and heredocs (a `'\\0'`
  became a NUL byte in path.cc once): write scripts with the Write tool.
- `GetFinalPathNameByHandleW` gives `\\?\C:\...`; made current as is, it hid
  the current drive (`_getdrive` 0). chdir/fchdir strip the prefix for short
  paths, and `CurrentDrive()` (path.cc) reads a `\\?\` cwd.
- NTFS reports writes to a directory watcher lazily (often at close).
- With GNU ld, gesher-base's weak `sigaction` was not pulled from the archive;
  the probe calls `gesher_sigaction_raw`.
- The `kill` checks start child copies of posix_probe; a hung run leaves
  `posix_probe.exe` processes that block relinking (kill them).

**Edits outside the track's own files (all additive or minimal):**
- `CMakeLists.txt`: `posix_probe` target; `include(cmake/aosp/art_gtests.cmake)`.
- `.github/workflows/ci.yml`: build job runs `compat/libcore/collect-tzdata.sh`;
  new `posix` job (posix.yml); test job `needs: posix` and downloads
  `art-gtests`; package job checks the tzdata files.
- `aosp.lock`: `system/timezone output_data/`; external/icu's sparse list gains
  `icu4c/source/data/misc/windowsZones.txt` (AOSP cache key changes).
- `tests/windows/run-tests.ps1`: copies `$Dir/tzdata` into `$root/tzdata`.
- `tests/build-test-apps.sh`: builds `posix-tests.dex` (tests/dex-posix with
  javac-only stubs in tests/dex-posix-stubs).
- `tools/package/gesher.iss` (tzdata + TZDATA-NOTICES.txt),
  `gesher.ps1` and `gesher-app.ps1` (`NoDrive` writes `/mnt/<drive>` for other
  drives; the same-drive checks for the .dex/.apk are gone;
  `ANDROID_TZDATA_ROOT` is the install folder's tzdata). Non-ASCII ancestors of
  Gesher's own roots are now written as 8.3 short names, user APK/dex paths are
  not; see installer.md, "Non-ASCII profile and install paths".
- `cmake/aosp/framework.cmake` + `compat/framework/android_runtime.cc`:
  `android_util_FileObserver.cpp` and its registration;
  `patches/frameworks/base/0450-posix-fileobserver-inotify.patch` (new).
- `patches/art/0450-posix-gtests-on-windows.patch` (new; test sources only).
- `cmake/aosp/libcore_native.cmake`: LinuxWatchService.c no longer unported
  (the exec track edits the same block for UNIXProcess_md.c).
- `compat/posix/src/signal.cc` (stack track's file): `kill` of another pid
  calls `gesher_kill_other` (process.cc) instead of failing with ENOSYS.
- `probes/posix/socket_probe.cc`: its two "/proc/self/maps and task are
  missing" checks now expect them to exist.

**For the coordinator:** process exit status for a signal death is 128 + signal
(TerminateProcess); the exec track's waitpid should decode it the same way.
`app/build.prop`'s `persist.sys.timezone=UTC` should go if RuntimeInit's time
zone supplier is ever installed.
