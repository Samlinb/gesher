# Runs on a Windows machine against the CI build output.
#   pwsh tests/windows/run-tests.ps1 <dir with *.exe, hello.dex, hello.apk>
param([Parameter(Mandatory)] [string] $Dir, [string] $Web3Observer = '',
  [switch] $FrameworkContractsOnly, [switch] $Web3CohostNativeNetwork,
  [ValidateSet('all', 'native', 'desktop', 'windowing', 'services', 'contracts', 'media', 'compilation')]
  [string] $Shard = 'all', [switch] $ListTracks)

$ErrorActionPreference = 'Stop'
$failed = 0
if ($FrameworkContractsOnly -and $Shard -ne 'all') {
  throw 'FrameworkContractsOnly cannot be combined with Shard'
}
$trackPlan = if ($Shard -ne 'all') {
  & "$PSScriptRoot/helpers/Get-TestTrackPlan.ps1" -Shard $Shard
}
if ($ListTracks) {
  if ($FrameworkContractsOnly) { throw 'ListTracks does not support FrameworkContractsOnly' }
  if ($trackPlan) { $trackPlan.Tracks.Name }
  else { (Get-ChildItem "$PSScriptRoot/tracks" -Filter *.ps1 | Sort-Object Name).Name }
  exit 0
}

# Tracks may launch a child with this directory as its working directory.
# Resolve it before constructing classpaths so relative inputs do not double it.
$Dir = (Resolve-Path -LiteralPath $Dir -ErrorAction Stop).Path

if ($Web3Observer) {
  $script:web3Observer = (Resolve-Path -LiteralPath $Web3Observer).Path
  . "$PSScriptRoot/web3/Observer.ps1"
  Web3ObserverControl
}

# A failed check runs once more, so a one-off failure on a busy hosted runner
# (scheduling, timing) does not fail the whole job. The retries a run may spend
# are bounded (GESHER_CHECK_RETRIES, default 3; 0 turns retrying off), so a
# change that breaks many checks fails without doubling the job's time. A check
# that passes only on its retry is never silent: its line says so, the first
# attempt's output stays in the log, a workflow warning names it and the end of
# the run lists it, as an intermittent failure to investigate.
$script:checkRetries = if ($env:GESHER_CHECK_RETRIES -match '^[0-9]{1,6}$') { [int] $env:GESHER_CHECK_RETRIES } else { 3 }
$script:retriedChecks = [Collections.Generic.List[string]]::new()
function Use-CheckRetry([string] $Name, [string] $FirstAttempt, [string] $Output) {
  if ($script:checkRetries -le 0) { return $false }
  $script:checkRetries--
  Write-Host "RETRY $Name (first attempt: $FirstAttempt)"
  Write-Host $Output
  return $true
}
function Register-RetriedCheck([string] $Name, [string] $FirstAttempt) {
  $script:retriedChecks.Add("$Name (first attempt: $FirstAttempt)")
  $message = "$Name passed only on its retry (first attempt: $FirstAttempt)" -replace '%', '%25' -replace "`r", '%0D' -replace "`n", '%0A'
  Write-Host "::warning title=Intermittent check::$message"
}

function Check([string] $Name, [scriptblock] $Run, [string[]] $Expect) {
  $out = & $Run 2>&1 | Out-String
  $code = $LASTEXITCODE
  $missing = @($Expect | Where-Object { -not $out.Contains($_) })
  $first = "exit $code; missing: $($missing -join ', ')"
  $retried = $false
  if (($code -ne 0 -or $missing) -and (Use-CheckRetry $Name $first $out)) {
    $retried = $true
    $out = & $Run 2>&1 | Out-String
    $code = $LASTEXITCODE
    $missing = @($Expect | Where-Object { -not $out.Contains($_) })
  }
  if ($code -eq 0 -and -not $missing) {
    if ($retried) {
      Write-Host "PASS  $Name (passed on retry; first attempt: $first)"
      Register-RetriedCheck $Name $first
    } else {
      Write-Host "PASS  $Name"
    }
  } else {
    $again = if ($retried) { "; the retry failed too, first attempt: $first" } else { '' }
    Write-Host "FAIL  $Name (exit $code; missing: $($missing -join ', ')$again)"
    Write-Host $out
    $script:failed++
  }
}

Check 'platform probe' { & "$Dir/platform_probe.exe" } @('0 probe(s) failed')
Check 'socket probe' { & "$Dir/socket_probe.exe" } @('all passed')
Check 'epoll probe' { & "$Dir/epoll_probe.exe" } @('all passed', 'eventfd edge contracts: complete', 'eventfd edge wait contracts: complete', 'virtual epoll owner contracts: complete', 'readonly epoll owner contracts: complete', 'readonly edge contracts: complete', 'epoll readiness contracts: complete')
Check 'libutils probe' { & "$Dir/libutils_probe.exe" } @('all passed')

Check 'dexdump: disassemble .dex' { & "$Dir/dexdump.exe" -d "$Dir/hello.dex" } @(
  "Class descriptor  : 'Lgesher/Hello;'",
  "name          : 'main'",
  'const-string v0, "Hello from ART on Windows"')

Check 'dexdump: read .dex from compressed .apk' { & "$Dir/dexdump.exe" -f "$Dir/hello.apk" } @(
  "hello.apk', DEX version '038'",
  'class_defs_size     : 1')

# The runtime starts.
Check 'dalvikvm: runtime starts' { & "$Dir/dalvikvm.exe" -showversion } @('ART version')

# dalvikvm runs Hello with the interpreter: without a boot image, the runtime
# defines and links the core classes from the boot jars, loads libcore's
# native libraries (libicu_jni maps ICU's data) and runs gesher.Hello.main.
# ART separates class path entries with ':', so paths are given without the
# drive letter.
function NoDrive([string] $p) { ($p -replace '\\', '/') -replace '^[A-Za-z]:', '' }
$root = Join-Path $env:RUNNER_TEMP 'gesher-root'
foreach ($d in 'system/framework', 'art', 'data', 'i18n/etc/icu', 'tzdata') { New-Item -ItemType Directory -Force (Join-Path $root $d) | Out-Null }
# ICU's data, where the i18n module keeps it on Android.
Copy-Item "$Dir/icudt*l.dat" (Join-Path $root 'i18n/etc/icu')
# Time zone data, where the tzdata module keeps it (docs/posix.md).
if (Test-Path "$Dir/tzdata") { Copy-Item -Recurse -Force "$Dir/tzdata/*" (Join-Path $root 'tzdata') }
$env:ANDROID_ROOT = NoDrive "$root/system"
$env:ANDROID_ART_ROOT = NoDrive "$root/art"
$env:ANDROID_DATA = NoDrive "$root/data"
$env:ANDROID_I18N_ROOT = NoDrive "$root/i18n"
$env:ANDROID_TZDATA_ROOT = NoDrive "$root/tzdata"
# Gesher's boot image (docs/boot-image.md), where -Ximage below looks for it:
# with GESHER_REQUIRE_BOOT_IMAGE, a run that cannot load it fails instead of
# falling back to imageless running (tracks/60-boot-image.ps1 times both).
if (Test-Path "$Dir/framework/x86_64/boot.art") {
  New-Item -ItemType Directory -Force (Join-Path $root 'system/framework/x86_64') | Out-Null
  Copy-Item "$Dir/framework/x86_64/*" (Join-Path $root 'system/framework/x86_64')
  $env:GESHER_REQUIRE_BOOT_IMAGE = '1'
}
$bcp = (('core-oj', 'core-libart', 'core-icu4j') | ForEach-Object { NoDrive "$Dir/$_.jar" }) -join ':'
$env:GESHER_TRACE_FAULTS = '1'  # report a fault where it happens (crash.cc)
$out = & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
  -Xint '-Xusejit:false' '-verbose:jni' -cp (NoDrive "$Dir/hello.dex") gesher.Hello 2>&1 | Out-String
$code = $LASTEXITCODE
Remove-Item Env:GESHER_TRACE_FAULTS
if ($code -eq 0 -and $out.Contains('Hello from ART on Windows')) {
  Write-Host 'PASS  dalvikvm: runs Hello with the interpreter'
} else {
  Write-Host ('FAIL  dalvikvm: runs Hello with the interpreter (exit 0x{0:X8})' -f $code)
  # Addresses as symbols, from the linker map (tools/symbolize.py).
  if (Test-Path "$Dir/dalvikvm.map") {
    $out | python "$PSScriptRoot/../../tools/symbolize.py" "$Dir/dalvikvm.map" | Out-Host
  } else {
    Write-Host $out
  }
  $failed++
}

# Runs a class from natives.dex with the interpreter; passes when it exits 0
# and prints "all passed" (tests/dex-natives).
function RunDex([string] $Name, [string] $Main, [string[]] $Extra = @(), [string[]] $Arguments = @(), [string] $Bcp = $bcp) {
  $out = & "$Dir/dalvikvm.exe" "-Xbootclasspath:$Bcp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -Xint '-Xusejit:false' @Extra -cp (NoDrive "$Dir/natives.dex") $Main @Arguments 2>&1 | Out-String
  if ($LASTEXITCODE -eq 0 -and $out.Contains('all passed')) {
    Write-Host "PASS  dalvikvm: $Name"
  } else {
    Write-Host ("FAIL  dalvikvm: $Name (exit 0x{0:X8})" -f $LASTEXITCODE)
    if (Test-Path "$Dir/dalvikvm.map") {
      $out | python "$PSScriptRoot/../../tools/symbolize.py" "$Dir/dalvikvm.map" | Out-Host
    } else {
      Write-Host $out
    }
    $script:failed++
  }
}

# The framework natives (docs/framework-natives.md): libandroid_runtime's
# registrations and the @CriticalNative ABI canary (step 2), then the
# framework's message loop over its MessageQueue natives with both queue
# implementations (step 3), then libandroidfw through the asset natives on
# res.apk (step 4).
RunDex 'framework natives (libandroid_runtime)' gesher.NativeTest
RunDex 'Looper, Handler, HandlerThread (legacy MessageQueue)' gesher.LooperTest
RunDex 'Looper, Handler, HandlerThread (concurrent MessageQueue)' gesher.LooperTest @('-Dgesher.mq.concurrent=true')
RunDex 'resources: ApkAssets, AssetManager, XmlBlock on res.apk' gesher.ResourcesTest @() @(NoDrive "$Dir/res.apk")

# libopenjdk's EPoll natives over gesher-base's epoll (tests/dex-libcore).
$out = & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
  -Xint '-Xusejit:false' -cp (NoDrive "$Dir/libcore-tests.dex") gesher.EPollTest 2>&1 | Out-String
if ($LASTEXITCODE -eq 0 -and $out.Contains('EPollTest all passed')) {
  Write-Host 'PASS  dalvikvm: EPoll natives over a pipe'
} else {
  Write-Host ('FAIL  dalvikvm: EPoll natives over a pipe (exit 0x{0:X8})' -f $LASTEXITCODE)
  Write-Host $out
  $failed++
}

# framework.jar on the boot class path (tests/dex-framework): its classes
# that need no natives run.
$bcpFramework = (('core-oj', 'core-libart', 'core-icu4j', 'framework') | ForEach-Object { NoDrive "$Dir/$_.jar" }) -join ':'
$out = & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcpFramework" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
  -Xint '-Xusejit:false' -cp (NoDrive "$Dir/framework-tests.dex") gesher.FrameworkSmoke 2>&1 | Out-String
if ($LASTEXITCODE -eq 0 -and $out.Contains('FrameworkSmoke all passed')) {
  Write-Host 'PASS  dalvikvm: framework.jar on the boot class path'
} else {
  Write-Host ('FAIL  dalvikvm: framework.jar on the boot class path (exit 0x{0:X8})' -f $LASTEXITCODE)
  Write-Host $out
  $failed++
}

# libandroid_runtime on framework.jar (steps 3 and 5): every table registered
# on the framework's own classes, MessageQueue, Parcel and an in-process Binder.
RunDex 'framework natives on framework.jar: MessageQueue, Parcel, Binder' gesher.FrameworkNativesTest @() @() $bcpFramework

Check 'framework shared memory: MemoryFile and MemoryIntArray' {
  & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcpFramework" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -Xint '-Xusejit:false' -cp (NoDrive "$Dir/framework-tests.dex") gesher.FrameworkMemoryTest
} @('FrameworkMemoryTest all passed')

Check 'framework Scrypt: RFC 7914 and invalid parameters' {
  & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcpFramework" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -Xint '-Xusejit:false' -cp (NoDrive "$Dir/framework-tests.dex") gesher.FrameworkScryptTest
} @('FrameworkScryptTest all passed')

Check 'framework LocalSocket: filesystem streams, EOF, ownership and unsupported errors' {
  & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcpFramework" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -Xint '-Xusejit:false' -cp (NoDrive "$Dir/framework-tests.dex") gesher.FrameworkLocalSocketTest
} @('FrameworkLocalSocketTest all passed')

Check 'framework CharsetUtils: UTF bytes, capacity and buffer ownership' {
  & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcpFramework" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -Xint '-Xusejit:false' -cp (NoDrive "$Dir/framework-tests.dex") gesher.FrameworkCharsetTest
} @('FrameworkCharsetTest all passed')

# gesher-app drives lifecycle.apk's Activity to onResume (app/README.md): the
# app's manifest, its resources and framework-res.apk's theme are read, and
# the Application and the Activity go through their callbacks.
Copy-Item "$Dir/framework-res.apk" (Join-Path $root 'system/framework')
Copy-Item "$Dir/build.prop" (Join-Path $root 'system')
Check 'framework SQLiteRawStatement: 64-bit pointers, bindings, UTF16 text and bounds' {
  & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcpFramework" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -Xint '-Xusejit:false' -cp (NoDrive "$Dir/framework-tests.dex") gesher.FrameworkSQLiteRawStatementTest
} @('FrameworkSQLiteRawStatementTest all passed')
$bcpApp = (('core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app') | ForEach-Object { NoDrive "$Dir/$_.jar" }) -join ':'
$out = & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcpApp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
  -Xint '-Xusejit:false' com.gesher.app.Main (NoDrive "$Dir/lifecycle.apk") 2>&1 | Out-String
$code = $LASTEXITCODE
$expect = @(
  'LifecycleApplication onCreate, package=com.gesher.lifecycle',
  'gesher-app: com.gesher.lifecycle.LifecycleActivity onResume',
  'label=Lifecycle Activity, greeting=Hello from a resource, theme attr=from-theme, windowActionBar=false',
  'gesher-app: done')
$missing = $expect | Where-Object { -not $out.Contains($_) }
if ($code -eq 0 -and -not $missing) {
  Write-Host 'PASS  gesher-app: lifecycle.apk to onResume'
} else {
  Write-Host ('FAIL  gesher-app: lifecycle.apk to onResume (exit 0x{0:X8}; missing: {1})' -f $code, ($missing -join ' | '))
  ($out -split "`n" | Select-String -Pattern 'gesher-app|Lifecycle|Exception|Error|at ' | Select-Object -First 60) | Out-Host
  $failed++
}

# Load original helper definitions without executing another shard's tests.
if ($trackPlan) {
  . "$PSScriptRoot/helpers/CloseProcessReaders.ps1"
  . "$PSScriptRoot/helpers/GtestProcess.ps1"
  foreach ($definition in $trackPlan.Helpers) {
    . ([scriptblock]::Create($definition))
  }
}

# Each line of work keeps its checks in a file of its own (graphics, native
# libraries, services, ...), run here in this script's scope: Check, RunDex,
# NoDrive, $root, $bcp and $failed are theirs to use.
$testTracks = if ($trackPlan) {
  $trackPlan.Tracks
} elseif ($FrameworkContractsOnly) {
  # Keep the existing graphics/font prerequisites: services use the installed
  # system fonts, and 32-fonts uses GraphicsDex from 30-graphics.
  foreach ($name in '30-graphics.ps1', '32-fonts.ps1', '50-services.ps1', '94-framework-fixes.ps1', '95-compatibility-followup.ps1', '96-deep-compatibility.ps1') {
    $requiredTrack = Join-Path (Join-Path $PSScriptRoot 'tracks') $name
    if (-not (Test-Path -LiteralPath $requiredTrack -PathType Leaf)) {
      throw "Required framework contract track is missing: $requiredTrack"
    }
    Get-Item -LiteralPath $requiredTrack -ErrorAction Stop
  }
  Get-Item -LiteralPath (Join-Path $PSScriptRoot 'tracks/97-lifecycle-contracts.ps1') -ErrorAction Stop
} else {
  Get-ChildItem (Join-Path $PSScriptRoot 'tracks') -Filter *.ps1 -ErrorAction SilentlyContinue | Sort-Object Name
}
if ($FrameworkContractsOnly) {
  $systemContractTrack = Join-Path $PSScriptRoot 'tracks/98-system-contracts.ps1'
  $testTracks += Get-Item -LiteralPath $systemContractTrack -ErrorAction Stop
  $testTracks += Get-Item -LiteralPath (Join-Path $PSScriptRoot 'tracks/99-android-windows-contracts.ps1') -ErrorAction Stop
}
foreach ($shardTrack in $testTracks) {
  try {
    $trackClock = [Diagnostics.Stopwatch]::StartNew()
    Write-Host "TRACK_START shard=$Shard track=$($shardTrack.Name)"
    if ($Web3CohostNativeNetwork -and $shardTrack.Name -ceq '54-web3.ps1') {
      $savedCohostNativeNetwork = $env:GESHER_COHOST_NATIVE_NETWORK
      try {
        # Explicit CI/operator configuration, scoped to this isolated Web3 track.
        # The first Launcher install starts its device; set the flag beforehand.
        $env:GESHER_COHOST_NATIVE_NETWORK = '1'
        Write-Host 'INFO web3: explicit operator native Windows networking enabled for this track only'
        . $shardTrack.FullName
      } finally {
        if ($null -eq $savedCohostNativeNetwork) { Remove-Item Env:GESHER_COHOST_NATIVE_NETWORK -ErrorAction SilentlyContinue }
        else { $env:GESHER_COHOST_NATIVE_NETWORK = $savedCohostNativeNetwork }
      }
    } else { . $shardTrack.FullName }
    Write-Host "TRACK_END shard=$Shard track=$($shardTrack.Name) elapsedMs=$($trackClock.ElapsedMilliseconds)"
  } catch {
    Write-Host "FAIL  test script $($shardTrack.Name): $_"
    Write-Host $_.InvocationInfo.PositionMessage
    Write-Host $_.ScriptStackTrace
    throw
  }
}

if ($script:retriedChecks.Count) {
  Write-Host "`n$($script:retriedChecks.Count) check(s) passed only on retry (intermittent; see RETRY above):"
  foreach ($retried in $script:retriedChecks) { Write-Host "  $retried" }
}
Write-Host "`n$failed test(s) failed"
exit $failed
