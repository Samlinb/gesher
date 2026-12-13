# Phase 7: arm64 translation (docs/arm64.md, ADR 0047). Dot-sourced by
# run-tests.ps1, so Check, NoDrive, $Dir, $root and $bcp are in scope.
#
# gesher_arm64.dll (the dynarmic-based translator), its smoke test and the
# arm64-v8a guest test libraries are built by .github/workflows/arm64.yml and
# downloaded into $Dir.
#
# Every arm64 run goes through A64Run, which kills the process after a timeout:
# a translated guest must never hang the test job (a fault in guest code must
# end the process with an Android-style "Fatal signal" report instead).

# gesher_arm64.dll is loaded by base name from the executable's directory
# ($Dir). Absolute paths: $Dir may be relative to the starting directory.
$a64 = (Resolve-Path $Dir).Path

# Ends what a run left behind: processes whose parent it was, and theirs (a
# guest fork's children outlive a parent that is killed, as orphans do on
# Linux; the test job must not keep them).
function A64StopDescendants([int] $ProcessId, [datetime] $Started) {
  # Most probes create no children. Enumerate the full tree only when needed.
  $children = @(Get-CimInstance Win32_Process -Filter "ParentProcessId=$ProcessId" `
    -Property ProcessId,ParentProcessId,CreationDate -OperationTimeoutSec 5 -ErrorAction Stop)
  if (-not $children.Count) { return }
  $byParent = Get-CimInstance Win32_Process -Property ProcessId,ParentProcessId,CreationDate `
    -OperationTimeoutSec 5 -ErrorAction Stop |
    Group-Object -Property ParentProcessId -AsHashTable -AsString
  $byParent[[string]$ProcessId] = $children + @($byParent[[string]$ProcessId] | Where-Object { $null -ne $_ })
  $tree = @([pscustomobject]@{ ProcessId = $ProcessId; CreationDate = $Started })
  $seen = [System.Collections.Generic.HashSet[int]]::new()
  $null = $seen.Add($ProcessId)
  for ($i = 0; $i -lt $tree.Count; $i++) {
    $parent = $tree[$i]
    $tree += @($byParent[[string]$parent.ProcessId] | Where-Object {
      $_.CreationDate -ge $parent.CreationDate -and
        $seen.Add($_.ProcessId)
    })
  }
  for ($i = $tree.Count - 1; $i -gt 0; $i--) {
    $child = $tree[$i]
    $live = Get-Process -Id $child.ProcessId -ErrorAction SilentlyContinue
    if ($live) {
      try {
        if ([Math]::Abs(($live.StartTime - $child.CreationDate).TotalMilliseconds) -lt 1) {
          Stop-Process -InputObject $live -Force -ErrorAction Stop
        }
      } catch {
        if (-not $live.HasExited) { throw }
      } finally {
        $live.Dispose()
      }
    }
  }
}

function A64Run([string] $Exe, [string[]] $Arguments, [int] $Seconds = 300) {
  $out = Join-Path $env:RUNNER_TEMP "a64-$([guid]::NewGuid()).out"
  $err = "$out.err"
  $quoted = $Arguments | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }
  $started = Get-Date
  Write-Host "ARM64_PROCESS_START exe=$Exe"
  $p = Start-Process -FilePath $Exe -ArgumentList $quoted -NoNewWindow -PassThru `
    -RedirectStandardOutput $out -RedirectStandardError $err
  Write-Host "ARM64_PROCESS_WAIT pid=$($p.Id) timeoutSeconds=$Seconds"
  try {
    $null = $p.Handle
    if (-not $p.WaitForExit($Seconds * 1000)) {
      Write-Output "TIMEOUT after $Seconds s: $Exe $($Arguments -join ' ')"
      try { $p.Kill() } catch { if (-not $p.HasExited) { throw } }
      if (-not $p.WaitForExit(5000)) { throw 'ARM64 process did not exit after termination' }
      $exitCode = 124
    } else {
      $exitCode = $p.ExitCode
    }
    Write-Host "ARM64_PROCESS_CLEANUP pid=$($p.Id) exit=$exitCode"
    A64StopDescendants $p.Id $started
  } catch {
    Write-Output "ARM64 process or descendant cleanup failed: $_"
    $exitCode = 125
  } finally {
    $p.Dispose()
    Get-Content $out -ErrorAction SilentlyContinue
    Get-Content $err -ErrorAction SilentlyContinue
    Remove-Item $out, $err -ErrorAction SilentlyContinue
  }
  $global:LASTEXITCODE = $exitCode
}

# A run that must crash the way Android reports a native crash: the expected
# lines, and an exit code (128 + signal) rather than success or a timeout.
function A64Crash([string] $Name, [string] $Exe, [string[]] $Arguments, [string[]] $Expect,
                  [int] $ExitCode) {
  $out = A64Run $Exe $Arguments 60 | Out-String
  $missing = $Expect | Where-Object { -not $out.Contains($_) }
  if ($LASTEXITCODE -eq $ExitCode -and -not $missing) {
    Write-Host "PASS  $Name"
  } else {
    Write-Host "FAIL  $Name (exit $LASTEXITCODE, wanted $ExitCode; missing: $($missing -join ', '))"
    Write-Host $out
    $script:failed++
  }
}

# Step 1: the translator itself. Hand-assembled AArch64: host->guest through
# call() and a host_entry System V stub, guest->host through a bound
# trampoline, a host->guest callback through the DEP-fault redirect, guest
# LL/SC atomics from four threads, and the overhead of a register-only loop.
Check 'arm64: translator DLL round-trips (host<->guest, dynarmic)' {
  A64Run "$a64/arm64_smoke_test.exe" @()
} @('arm64_smoke_test all passed')

# Guest faults end the process Android-style (never a hang).
A64Crash 'arm64: a guest null dereference is a SIGSEGV crash report' "$a64/arm64_smoke_test.exe" `
  @('crash-segv') @('Fatal signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0x0') 139
A64Crash 'arm64: an undefined guest instruction is a SIGILL crash report' "$a64/arm64_smoke_test.exe" `
  @('crash-ill') @('Fatal signal 4 (SIGILL)') 132
A64Crash 'arm64: a guest jump to no code is a SIGSEGV crash report' "$a64/arm64_smoke_test.exe" `
  @('crash-jump') @('Fatal signal 11 (SIGSEGV)', 'fault addr 0x40') 139

# Step 1 (guest ELF): the loader maps a self-contained arm64-v8a .so (NDK,
# -nostdlib), applies its relocations, runs its constructor through the
# translator and calls its exports; host_entry stubs enter the guest.
Check 'arm64: loader runs a self-contained arm64-v8a .so' {
  A64Run "$a64/arm64_elf_test.exe" @((NoDrive "$a64/trivial_arm64.so"))
} @('arm64_elf_test all passed')

foreach ($transactionExe in 'elf_load_transaction_test.exe', 'elf_load_transaction_failure_test.exe') {
  Check "arm64: ELF graph rollback and atomic publication through the real translator ($transactionExe)" {
    A64Run "$a64/$transactionExe" @((NoDrive "$a64/elf-load-transaction-arm64"), '--arm64') 120
  } @('elf_load_transaction_test all passed')
}
Check 'arm64: LD_LIBRARY_PATH takes priority over the requesting object RUNPATH' {
  A64Run "$a64/elf_load_transaction_test.exe" @((NoDrive "$a64/elf-load-transaction-arm64"), '--arm64', '--runpath-environment') 120
} @('elf_load_transaction_test all passed')

# Read-only relocations are applied before guest constructors execute. This
# goes through the bounded guest runner and cannot pass with a missing fixture.
Check 'arm64: TEXTREL pages relocate before guest constructors and selftest' {
  A64Run "$a64/arm64_elf_test.exe" @((NoDrive "$a64/textrel_arm64.so"))
} @('gesher_selftest() == 0', 'arm64_elf_test all passed')

# Step 2 (guest libc): an arm64-v8a .so built against bionic's libc/libm/libdl/
# liblog/pthread; its imports are bound to guest trampolines that call the host
# shim across AAPCS64 <-> System V. Runs the library's own checks.
Check 'arm64: an arm64-v8a libc/pthread .so runs its checks through the shim' {
  A64Run "$a64/arm64_elf_test.exe" @((NoDrive "$a64/libc_test_arm64.so"), (NoDrive "$a64"))
} @('libc_test: all passed', 'sleep contracts: complete', 'arm64_elf_test all passed',
    'Bionic realtime range contracts: all passed', 'Bionic tgkill contracts: all passed')

# Blocking record locks (N36) from translated arm64 guest code: the in-process
# part of tests/native/record_lock_wait_contract.inc (wakeups, OFD and process
# ownership, arrival order, EINTR and SA_RESTART through the shim).
Check 'arm64: blocking record locks (F_SETLKW, F_OFD_SETLKW) from an arm64-v8a .so' {
  A64Run "$a64/arm64_elf_test.exe" @((NoDrive "$a64/record_lock_wait_test_arm64.so"))
} @('record_lock_wait: all passed', 'arm64_elf_test all passed')

# bionic's libstdc++.so from a translated guest (tests/native/libstdcxx_test.cc):
# dlopen/dlsym of every export, operator new/delete crossing malloc/free, and
# the static-local guard protocol with threads racing on one guard.
Check 'arm64: bionic libstdc++.so (new/delete, __cxa_guard_*) through the shim' {
  A64Run "$a64/arm64_elf_test.exe" @((NoDrive "$a64/libstdcxx_test_arm64.so"))
} @('libstdcxx: all passed', 'arm64_elf_test all passed')

# The guest-ABI checks (tests/native/arm64_abi_test.c): ELF TLS through
# TLSDESC in several threads, the stack protector, setjmp/longjmp, struct stat
# and epoll_event layouts, arm64 syscall numbers, AT_HWCAP, C11 atomics,
# va_list conversion, a host pointer called by guest code; and the overhead
# of the translated compiled kernel against the same code built natively.
Check 'arm64: guest ABI (TLS, stack protector, setjmp, stat, epoll, syscall, atomics, va_list)' {
  A64Run "$a64/arm64_elf_test.exe" @((NoDrive "$a64/arm64_abi_test.so"), (NoDrive "$a64"))
} @('arm64_abi_test: all passed', 'arm64_elf_test all passed', 'INFO  arm64 perf: compiled C kernel',
    'Bionic setjmp contracts: all passed')

# IC IALLU is an EL1 instruction, UNDEFINED at EL0: guest code executing it
# gets SIGILL, as on a device. The guest reads the mode with getenv, which the
# shim answers from this process's environment, inherited by A64Run's process.
$env:GESHER_ARM64_ABI_CRASH = 'ic-iallu'
try {
  A64Crash 'arm64: guest IC IALLU (EL1 only) is a SIGILL crash report' "$a64/arm64_elf_test.exe" `
    @((NoDrive "$a64/arm64_abi_test.so"), (NoDrive "$a64")) @('Fatal signal 4 (SIGILL)') 132
} finally {
  Remove-Item Env:GESHER_ARM64_ABI_CRASH -ErrorAction SilentlyContinue
}

# Code the guest unmapped is gone (N13): a call of it is SIGSEGV, as a jump to
# any unmapped address is on a device, never a run of the translation made
# while it was mapped.
foreach ($gone in @(
    @('unmapped-code', 'arm64: a guest call of code it unmapped is a SIGSEGV crash report'),
    @('unmapped-svc', 'arm64: a guest call of code it unmapped with a raw syscall is a SIGSEGV crash report'),
    @('exec-removed', 'arm64: a guest call of code it made non-executable is a SIGSEGV crash report'))) {
  $env:GESHER_ARM64_ABI_CRASH = $gone[0]
  try {
    A64Crash $gone[1] "$a64/arm64_elf_test.exe" `
      @((NoDrive "$a64/arm64_abi_test.so"), (NoDrive "$a64")) `
      @('unmapped code: calling', 'Fatal signal 11 (SIGSEGV)') 139
  } finally {
    Remove-Item Env:GESHER_ARM64_ABI_CRASH -ErrorAction SilentlyContinue
  }
}

# ADR 0086: the arm64 stand-in libart.so and libdexfile.so for NetEase Yidun's
# libnesec.so, loaded by LoadArtShimArm64 (their imports bound to recording
# host fakes, Runtime::instance_ set) and run by the translator: the OpenCommon
# entry as ART calls it and OpenCommon as a device calls it (X8, stack
# arguments), the Runtime functions and LoadClass, each argument where the
# fake reads it; a load that failed after libdexfile.so retries without
# loading it twice; the imports are visible to nothing else.
Check 'arm64: the stand-in libart.so/libdexfile.so run translated with each argument in place' {
  $artScratch = Join-Path $env:RUNNER_TEMP "gesher-art-shim-arm64-$([guid]::NewGuid())"
  try {
    A64Run "$a64/art_shim_arm64_test.exe" @((NoDrive $artScratch)) 120
  } finally {
    Remove-Item -LiteralPath $artScratch -Recurse -Force -ErrorAction SilentlyContinue
  }
} @('PASS  ... with X8 first and each argument in its place',
    'PASS  the retry loaded each object exactly once', 'art_shim_arm64_test all passed')

# android_dlopen_ext from guest code (tests/native/dlext_test.c): the guest's
# android_dlextinfo reaches the loader as it is; RESERVED_ADDRESS loads an
# arm64-v8a library at the start of the guest's reservation (its ELF header is
# readable there, as Chrome reads it) or fails without touching it.
Check 'arm64: android_dlopen_ext reserved address space, hints, dlclose and flag checks' {
  A64Run "$a64/arm64_elf_test.exe" @((NoDrive "$a64/dlext-arm64/dlext_test.so"), (NoDrive "$a64/dlext-arm64"))
} @('dlext_test: all passed', 'gesher_selftest() == 0', 'arm64_elf_test all passed')
$env:GESHER_MMAP_NO_PLACEHOLDERS = '1'
Check 'arm64: android_dlopen_ext with copied segments (no placeholder mappings)' {
  A64Run "$a64/arm64_elf_test.exe" @((NoDrive "$a64/dlext-arm64/dlext_test.so"), (NoDrive "$a64/dlext-arm64"))
} @('dlext_test: all passed', 'gesher_selftest() == 0', 'arm64_elf_test all passed')
Remove-Item Env:GESHER_MMAP_NO_PLACEHOLDERS

# Step 3/4 (guest JNI): dalvikvm runs gesher.Arm64Jni, whose System.load of an
# arm64-v8a .so goes through ART's host libnativeloader path to the ELF loader,
# the translator and the JNI bridge's guest proxy tables: JNI_OnLoad,
# RegisterNatives, natives by name, calls back into ART both ways, the
# va_list forms, nesting, and a guest pthread attached to the VM.
Check 'arm64: System.load of an arm64-v8a .so; JNI both ways, Call*MethodV, nesting, an attached guest thread' {
  A64Run "$Dir/dalvikvm.exe" @("-Xbootclasspath:$bcp", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
    '-Xint', '-Xusejit:false', '-cp', (NoDrive "$Dir/arm64-jni.dex"), 'gesher.Arm64Jni',
    (NoDrive (Resolve-Path "$Dir/jni_test_arm64.so").Path))
} @('JNI_OnLoad ran: ok', 'GetEnv guest boundary: all passed',
    'GetEnv attach/detach: all passed', 'Arm64Jni all passed')

# arm64-v8a ELF executables (the exec track's launcher, ADR 0035): the exec
# test program built for arm64 (arm64.yml, $Dir/arm64-exec) runs in
# gesher-exec, whose loader maps it and its DT_NEEDED library as guest objects
# and enters its _start through the translator at the Linux stack block; the
# same checks as tracks/42-exec.ps1.
$a64exec = Join-Path $a64 'arm64-exec'
if (Test-Path "$a64exec/libexectest.so") {
  $env:LD_LIBRARY_PATH = NoDrive $a64exec
  $env:EXEC_TEST_VAR = 'from the launcher'
  Check 'arm64: gesher-exec runs an arm64-v8a ELF executable (argv, environ, auxv, DT_NEEDED, init functions, a thread, TLS) through the translator' {
    A64Run "$a64/gesher-exec.exe" @('--elf', "$a64exec/libexectest.so", 'libexectest.so', 'echo', 'one')
  } @('argc=3', 'argv[0]=<libexectest.so>', 'argv[2]=<one>', 'getenv=<from the launcher>', 'environ has EXEC_TEST_VAR=1',
      'pagesz=4096 phdr=set random=set', 'ctor argc=3', 'helper=<hello from libexechelper (constructor ran)>',
      'thread=100 tls=7', 'echo done')
  Remove-Item Env:EXEC_TEST_VAR
  $statusProblems = @()
  foreach ($case in @(@('exit', '3', 3), @('abort', '', 134), @('segv', '', 139))) {
    $a = @('--elf', "$a64exec/libexectest.so", 'libexectest.so', $case[0])
    if ($case[1]) { $a += $case[1] }
    $o = A64Run "$a64/gesher-exec.exe" $a 120 | Out-String
    if ($LASTEXITCODE -ne $case[2]) { $statusProblems += "$($case[0]): exit $LASTEXITCODE, not $($case[2]) ($($o.Trim()))" }
  }
  Remove-Item Env:LD_LIBRARY_PATH
  if (-not $statusProblems) {
    Write-Host 'PASS  arm64: gesher-exec exit statuses of an arm64 program: exit(3) is 3, abort() is 134, a fault is 139'
  } else {
    Write-Host "FAIL  arm64: gesher-exec exit statuses of an arm64 program: $($statusProblems -join '; ')"
    $failed++
  }
  # ProcessBuilder / Runtime.exec of the arm64 program (gesher.ExecTest from
  # the exec artifact, pointed at the arm64 directory).
  if (Test-Path "$Dir/exec-test.dex") {
    Check 'arm64: ProcessBuilder runs an arm64-v8a ELF executable (pipes, environment, working dir, exit status, destroy)' {
      A64Run "$Dir/dalvikvm.exe" @("-Xbootclasspath:$bcp", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
        '-Xint', '-Xusejit:false', '-cp', (NoDrive "$Dir/exec-test.dex"), 'gesher.ExecTest', (NoDrive $a64exec)) 600
    } @('ExecTest all passed')
  }
} else {
  Write-Host 'FAIL  arm64: the arm64 executable (arm64-exec/libexectest.so) is missing'
  $failed++
}

# fork/vfork/clone/wait4/exit in guest code (ADR 0092): real child processes
# made with RtlCloneUserProcess. Exit codes, copy-on-write, a pipe, __WCLONE/
# __WALL/WNOHANG, signals, pthread_atfork, Ijiami's two check shapes (0086),
# a child that forks, and 120 forks while four threads run translated code.
Check 'arm64: guest fork, vfork and raw clone make real children; wait4 reports their status' {
  A64Run "$a64/gesher-exec.exe" @('--elf', "$a64/arm64-fork-exec", 'arm64-fork-exec', (NoDrive "$a64/arm64-fork-exec")) 300
} @('arm64_fork_exec all passed', 'NETLINK_ROUTE replies and file status are shared across guest fork',
      'fork + execve: the program''s death by SIGTERM is the child''s',
    'fork + raw execve system call: the program runs with the pipe as its output',
    'fork + raw execve of a missing program: -ENOENT',
    'fork + posix_spawn in the child: it starts the program and waits for it')
# Forks while other threads hold each system call path's locks (and threads
# start and leave, holding ntdll's loader lock), signals sent at once, a fork
# from a library constructor, forks from four threads and nested forks.
foreach ($forkCase in 'malloc', 'mmap', 'stdio', 'thread', 'env', 'prop', 'dlopen', 'exit', 'epoll', 'fifo') {
  Check "arm64: fork while three threads use $forkCase (no child or parent hangs)" {
    A64Run "$a64/gesher-exec.exe" @('--elf', "$a64/arm64-fork-adversarial", 'arm64-fork-adversarial',
      'contend', '40', $forkCase) 300
  } @("contend $forkCase", 'hung=0 bad=0 of 40')
}
foreach ($forkSignal in '10', '23') {
  Check "arm64: signal $forkSignal sent right after fork reaches the child's handler" {
    A64Run "$a64/gesher-exec.exe" @('--elf', "$a64/arm64-fork-adversarial", 'arm64-fork-adversarial',
      'killrace', '40', $forkSignal) 300
  } @("handled=40 killed=0 lost=0 of 40")
}
Check 'arm64: a library constructor forks; the loader works in both processes' {
  $env:LD_LIBRARY_PATH = NoDrive $a64
  A64Run "$a64/gesher-exec.exe" @('--elf', "$a64/arm64-fork-adversarial", 'arm64-fork-adversarial',
    'ctor', (NoDrive "$a64/libarm64forkctor.so")) 120
  Remove-Item Env:LD_LIBRARY_PATH
} @('loader usable after: ok')
Check 'arm64: a library constructor waits for a thread that forks (#683); the loader works in both processes' {
  $env:LD_LIBRARY_PATH = NoDrive $a64
  A64Run "$a64/gesher-exec.exe" @('--elf', "$a64/arm64-fork-adversarial", 'arm64-fork-adversarial',
    'ctorthread', (NoDrive "$a64/libarm64forkctor.so")) 120
  Remove-Item Env:LD_LIBRARY_PATH
} @('ctorthread: forks from a thread a constructor waits for: 5 of 5 children ok', 'loader usable after: ok')
Check 'arm64: a fork while another thread is in a dl_iterate_phdr callback; the child unmaps the reservation' {
  $env:LD_LIBRARY_PATH = NoDrive $a64
  A64Run "$a64/gesher-exec.exe" @('--elf', "$a64/arm64-fork-adversarial", 'arm64-fork-adversarial',
    'cbfork', (NoDrive "$a64/libarm64forkctor.so")) 120
  Remove-Item Env:LD_LIBRARY_PATH
} @('cbfork: the child unmapped the reservation: ok',
    'cbfork: forked 100 callbacks deep, the child unmapped the reservation: ok')
Check 'arm64: four threads fork at once; a chain of nested forks' {
  A64Run "$a64/gesher-exec.exe" @('--elf', "$a64/arm64-fork-adversarial", 'arm64-fork-adversarial', 'multi', '25') 300
  A64Run "$a64/gesher-exec.exe" @('--elf', "$a64/arm64-fork-adversarial", 'arm64-fork-adversarial', 'chain', '8') 300
} @('multi: 100 of 100 ok', 'chain depth 8: ok')
# The same fork checks inside ART: dalvikvm loads the arm64 JNI library, and
# the guest forks while ART's and a Java thread run.
Check 'arm64: guest fork inside dalvikvm (ART threads running); children compute and exit' {
  A64Run "$Dir/dalvikvm.exe" @("-Xbootclasspath:$bcp", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
    '-Xint', '-Xusejit:false', '-cp', (NoDrive "$Dir/arm64-fork.dex"), 'gesher.Arm64Fork',
    (NoDrive (Resolve-Path "$Dir/libarm64fork.so").Path)) 600
} @('arm64_fork_exec all passed', 'Java thread computed while forking: true', 'Arm64Fork all passed')
# Forks while Java threads keep starting and leaving: a thread's exit
# callbacks run under ntdll's loader lock, which the clone waits for.
foreach ($churnRun in 1..3) {
  Check "arm64: 200 guest forks inside dalvikvm while four Java threads churn threads (run $churnRun)" {
    A64Run "$Dir/dalvikvm.exe" @("-Xbootclasspath:$bcp", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
      '-Xint', '-Xusejit:false', '-cp', (NoDrive "$Dir/arm64-fork.dex"), 'gesher.Arm64ForkChurn',
      (NoDrive (Resolve-Path "$Dir/libarm64fork.so").Path), '4', '200') 600
  } @('forkLoop n=200 fail=0 hung=0 bad=0', 'Arm64ForkChurn all passed')
}

# An arm64-only APK through gesher-app: tests/apps/nativeactivity built with
# only lib/arm64-v8a (arm64.yml). gesher-app picks arm64-v8a (NativeLibs.abiFor,
# ApplicationInfo.primaryCpuAbi), NativeActivity loads the guest .so, and its
# android_native_app_glue thread, libandroid (ALooper, AInputQueue, AAssetManager,
# AChoreographer), EGL/GLES 2 and ANativeWindow_lock all run translated: the
# same checks and pixels as the x86_64 app (tracks/41-native-activity.ps1).
if (Get-Command NativeActivityCheck -ErrorAction SilentlyContinue) {
  NativeActivityCheck 'arm64: gesher-app runs nativeactivity-arm64.apk (only lib/arm64-v8a, translated): the ABI picked, ANativeActivity_onCreate, the glue thread, GLES 2 (glReadPixels, PrintWindow), AChoreographer, a click and a key through AInputQueue, an ANativeWindow_lock frame; WM_CLOSE finishes it' `
    @('com.gesher.app.Main', '--hidden-window', '--display', '400x800@160', (NoDrive "$Dir/nativeactivity-arm64.apk")) 'close' `
    ($nativeActivityLines + @('native library (arm64-v8a)', 'closed by the user', 'gesher-app: done'))
} else {
  Write-Host 'FAIL  arm64: NativeActivity (tracks/41-native-activity.ps1 did not define NativeActivityCheck)'
  $failed++
}

# The perf lines, for the job summary (docs/arm64.md records them).
A64Run "$a64/arm64_smoke_test.exe" @() | Select-String 'INFO  arm64 perf' | ForEach-Object { Write-Host $_.Line }
A64Run "$a64/arm64_elf_test.exe" @((NoDrive "$a64/arm64_abi_test.so"), (NoDrive "$a64")) |
  Select-String 'INFO  arm64 perf' | ForEach-Object { Write-Host $_.Line }
