# Android ELF executables as processes (docs/exec.md, ADR 0035). Dot-sourced
# by run-tests.ps1, so Check, NoDrive, $Dir, $root, $bcp and $failed are in
# scope. The test programs come from .github/workflows/exec.yml (the "exec"
# artifact): libexectest.so, an NDK-built PIE executable with a DT_NEEDED
# libexechelper.so, and exec-test.dex (gesher.ExecTest).

# Actual NDK x64 and ARM64 programs use ordinary guest signal entry points,
# local queue/capability boundaries. The full cross-process/frame/job-control
# reference corpus also runs and preserves its unfinished observations.
& "$PSScriptRoot/../realtime-signals-contracts.ps1" -Dir $Dir -GuestOnly `
  -EvidenceDirectory (Join-Path $Dir 'realtime-signals-evidence/guest')
if ($LASTEXITCODE -ne 0) { $failed++ }

# Resource limits and reaped children's usage (roadmap N38,
# docs/resource-limits.md): over-limit denial of descriptors (EMFILE), file
# size (SIGXFSZ, EFBIG), committed memory (ENOMEM) and CPU time (SIGXCPU,
# then SIGKILL, in a child), and the CPU time of real reaped children in
# RUSAGE_CHILDREN, wait4 and times(). The same fixture passes on Linux (exec.yml).
foreach ($limitsAbi in 'x86_64', 'arm64-v8a') {
  $limitsProgram = NoDrive "$Dir/resource-limits-$limitsAbi"
  $limitsDir = Join-Path $Dir "resource-limits-$limitsAbi.d"
  New-Item -ItemType Directory -Force $limitsDir | Out-Null
  Check "exec: resource limits are enforced and reaped children's usage is measured ($limitsAbi)" {
    & "$Dir/gesher-exec.exe" --elf $limitsProgram 'resource-limits' $limitsProgram (NoDrive $limitsDir)
  } @("resource limits ABI: $limitsAbi", 'resource limits: 0 failures')
}

# Alternate signal stacks for NDK programs: x86_64 handlers on a switched host
# stack, ARM64 handlers with the translator's guest stack pointer there
# (tests/exec/altstack_contract.c, built by exec.yml). Faults reach an x86_64
# program's handlers (N19), so its overflow and refault cases run too; faults
# in translated ARM64 code are not delivered to the program's handlers.
foreach ($abi in 'x86_64', 'arm64-v8a') {
  $altstack = NoDrive "$Dir/altstack-$abi"
  $altstackCases = @('contract', 'deliver', 'nested', 'longjmp', 'autodisarm', 'load')
  if ($abi -eq 'x86_64') { $altstackCases += 'overflow', 'refault' }
  foreach ($case in $altstackCases) {
    Check "altstack $($case): NDK $abi" { & "$Dir/gesher-exec.exe" --elf $altstack 'altstack' $case }.GetNewClosure() @(
      "altstack contract: $case", 'altstack contract: 0 failures')
  }
}

# Faults and machine context for an NDK x86_64 program (roadmap #56 N19,
# tests/exec/fault_contract.c; the same fixture passes on Linux, exec.yml):
# a real fault's signal, si_code, si_addr, the faulting registers in the
# ucontext, and the handler's pc, registers, stack and MXCSR applied on return.
$faultProgram = NoDrive "$Dir/fault-x86_64"
foreach ($case in 'maperr', 'accerr', 'null', 'ill', 'fpe', 'trap', 'fpregs', 'resethand', 'longjmp', 'nodefer', 'sigmask', 'winmodule') {
  Check "fault $($case): NDK x86_64" { & "$Dir/gesher-exec.exe" --elf $faultProgram 'fault' $case }.GetNewClosure() @(
    "fault contract: $case", 'fault contract: 0 failures')
}
# A fault inside a handler that blocks SIGSEGV is not delivered: the process
# ends as killed by SIGSEGV (status 139), as on Linux.
$nestedOut = & "$Dir/gesher-exec.exe" --elf $faultProgram 'fault' nested 2>&1 | Out-String
$nestedCode = $LASTEXITCODE
if ($nestedCode -eq 139 -and $nestedOut -match 'nested: in the handler' -and $nestedOut -notmatch 'FAIL') {
  Write-Host 'PASS  fault nested: NDK x86_64 (a blocked fault ends the process with status 139)'
} else {
  Write-Host "FAIL  fault nested: NDK x86_64 (exit $nestedCode): $nestedOut"
  $failed++
}

if (-not (Test-Path "$Dir/libexectest.so")) {
  Write-Host 'FAIL  exec: the exec artifact (libexectest.so) is missing'
  $failed++
  return
}

# gesher-exec.exe on its own: the ELF executable as the main program
# (argv, environ, auxv, its DT_NEEDED library through LD_LIBRARY_PATH, init
# functions with argc/argv/envp, a thread, emulated TLS).
$env:LD_LIBRARY_PATH = NoDrive $Dir
$env:EXEC_TEST_VAR = 'from the launcher'
Check 'exec: gesher-exec runs an NDK-built ELF executable as its main program' {
  & "$Dir/gesher-exec.exe" --elf (Resolve-Path "$Dir/libexectest.so").Path 'libexectest.so' echo one
} @('argc=3', 'argv[0]=<libexectest.so>', 'argv[2]=<one>', 'getenv=<from the launcher>', 'environ has EXEC_TEST_VAR=1',
    'pagesz=4096 phdr=set random=set', 'ctor argc=3', 'helper=<hello from libexechelper (constructor ran)>',
    'thread=100 tls=7', 'echo done')
Remove-Item Env:LD_LIBRARY_PATH, Env:EXEC_TEST_VAR

# Exit statuses from the launcher itself: exit(n), abort(), a fault.
$statusProblems = @()
foreach ($case in @(@('exit', '3', 3), @('abort', '', 134), @('segv', '', 139))) {
  $a = @('--elf', (Resolve-Path "$Dir/libexectest.so").Path, 'libexectest.so', $case[0])
  if ($case[1]) { $a += $case[1] }
  $env:LD_LIBRARY_PATH = NoDrive $Dir
  $o = & "$Dir/gesher-exec.exe" @a 2>&1 | Out-String
  $code = $LASTEXITCODE
  Remove-Item Env:LD_LIBRARY_PATH
  if ($code -ne $case[2]) { $statusProblems += "$($case[0]): exit $code, not $($case[2]) ($($o.Trim()))" }
}
if (-not $statusProblems) {
  Write-Host 'PASS  exec: gesher-exec exit statuses: exit(3) is 3, abort() is 134, a fault is 139'
} else {
  Write-Host "FAIL  exec: gesher-exec exit statuses: $($statusProblems -join '; ')"
  $failed++
}

# The minimal sh.
$shOut = & "$Dir/gesher-exec.exe" --sh -c 'echo hi $EXEC_NONE there && false || exit 3' 2>&1 | Out-String
$shCode = $LASTEXITCODE
if ($shCode -eq 3 -and $shOut.Trim() -eq 'hi there') {
  Write-Host 'PASS  exec: gesher-exec --sh -c runs simple commands with &&, || and exit'
} else {
  Write-Host "FAIL  exec: gesher-exec --sh -c (exit $shCode): $shOut"
  $failed++
}

# ProcessBuilder and Runtime.exec in dalvikvm through libcore's UNIXProcess
# natives (compat/libcore/process.cc): the ELF executable in gesher-exec,
# pipes both ways, waitFor before reading (as Simon Tatham's Puzzles does),
# exit statuses, destroy(), redirects, errors, sh, cmd.exe and a .cmd file.
Check 'exec: ProcessBuilder runs an ELF executable (stdin/stdout/stderr pipes, environment, working dir, exit status, destroy), sh and Windows programs' {
  & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -Xint '-Xusejit:false' -cp (NoDrive "$Dir/exec-test.dex") gesher.ExecTest (NoDrive (Resolve-Path $Dir).Path)
} @('ExecTest all passed')

# Faults in an ART process (roadmap #56 N19): ART's implicit null and stack
# overflow checks first, then the SIGSEGV handler an app library installed
# (tests/exec/fault_art_jni.c: pc fix and siglongjmp recovery); a fault
# nobody takes ends with ART's "Fatal signal" report and status 128 + 11.
$faultArt = NoDrive (Resolve-Path "$Dir/libfaultart.so").Path
Check 'exec: in ART, faults ART declines reach the app library''s SIGSEGV handler, ART''s checks stay first' {
  & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -cp (NoDrive "$Dir/exec-test.dex") gesher.FaultArtTest $faultArt recover
} @('FaultArtTest all passed')
$faultCrash = & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
  -cp (NoDrive "$Dir/exec-test.dex") gesher.FaultArtTest $faultArt crash 2>&1 | Out-String
$faultCrashCode = $LASTEXITCODE
if ($faultCrashCode -eq 139 -and $faultCrash -match 'Fatal signal 11 \(SIGSEGV\), code 1 \(SEGV_MAPERR\)' -and
    $faultCrash -notmatch 'survived') {
  Write-Host 'PASS  exec: in ART, a fault nobody takes ends with ART''s report and status 139'
} else {
  Write-Host "FAIL  exec: unhandled fault in ART (exit $faultCrashCode): $faultCrash"
  $failed++
}
