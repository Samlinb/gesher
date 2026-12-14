# Binder across processes and the framework's system services
# (docs/services.md, docs/decisions/0015-services-binder-ipc.md). Dot-sourced
# by run-tests.ps1, whose Check, NoDrive, $Dir, $root, $bcp and $failed these
# use.

# These synthetic device checks parse English launcher diagnostics. Bilingual UI
# behavior is covered independently; always restore the invoking test's locale.
$servicesSavedUiLocale = $env:GESHER_LOCALES
try {
$env:GESHER_LOCALES = 'en-US'

# Runs a program with a time limit (binder calls that go wrong tend to wait
# forever), attempting process-tree termination when the time is up. Returns
# its output; $LASTEXITCODE is its exit code (-1 on a time-out).
. "$PSScriptRoot/../helpers/CloseProcessReaders.ps1"

function RunTimed([string] $Exe, [string[]] $Arguments = @(), [int] $Seconds = 120) {
  $psi = [Diagnostics.ProcessStartInfo]::new($Exe)
  foreach ($a in $Arguments) { $psi.ArgumentList.Add($a) }
  $psi.UseShellExecute = $false
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  $p = $null
  $nativeHandle = $null
  $cancellation = $null
  $pipes = @()
  $stdoutRaw = [IntPtr]::Zero
  $stderrRaw = [IntPtr]::Zero
  $out = ''
  $incomplete = $true
  $nativeExit = $null
  try {
    $cancellation = [Threading.CancellationTokenSource]::new()
    $pipes = @(@{ Name = 'stdout'; Reader = $null; Handle = $null; Raw = [IntPtr]::Zero; Task = $null; Copied = $false },
               @{ Name = 'stderr'; Reader = $null; Handle = $null; Raw = [IntPtr]::Zero; Task = $null; Copied = $false })
    $p = [Diagnostics.Process]::Start($psi)
    $nativeHandle = $p.SafeHandle
    foreach ($pipe in $pipes) {
      $pipe.Reader = if ($pipe.Name -eq 'stdout') { $p.StandardOutput } else { $p.StandardError }
      $pipe.Handle = $pipe.Reader.BaseStream.SafeFileHandle
      $pipe.Raw = $pipe.Handle.DangerousGetHandle()
      if ($pipe.Name -eq 'stdout') { $stdoutRaw = $pipe.Raw } else { $stderrRaw = $pipe.Raw }
      $pipe.Task = $pipe.Reader.ReadToEndAsync($cancellation.Token)
    }
    $incomplete = -not $p.WaitForExit($Seconds * 1000)
    $out = ''
    if ($incomplete) {
      $out += "`n(timed out after $Seconds s)"
      try { $p.Kill($true) } catch { $out += "`n(process kill failed: $_)" }
      if (-not $p.WaitForExit(5000)) { $out += "`n(process still alive five seconds after kill)" }
    }
    # An exited parent can leave descendants holding redirected output open.
    foreach ($pipe in $pipes) {
      try {
        if ($pipe.Task.Wait(5000)) { $out += $pipe.Task.Result; $pipe.Copied = $true }
        else { $incomplete = $true; $out += "`n($($pipe.Name) did not complete within five seconds)" }
      } catch { $incomplete = $true; $out += "`n($($pipe.Name) read failed: $_)" }
    }
    if ($p.HasExited) { $nativeExit = $p.ExitCode }
  } finally {
    $cleanup = @{ LateText = ''; TasksComplete = $false; PipesClosed = $false; Problem = 'reader cleanup did not complete' }
    try { $cleanup = Close-ProcessReaders $cancellation $pipes }
    catch { $incomplete = $true; $out += "`n(reader cleanup failed: $_)" }
    $out += $cleanup.LateText
    if (-not $cleanup.TasksComplete -or -not $cleanup.PipesClosed -or $cleanup.Problem) {
      $incomplete = $true
      $out += "`n(reader cleanup incomplete: $($cleanup.Problem))"
    }
    if ($null -ne $p) {
      try {
        if (-not $p.HasExited) {
          $p.Kill($true)
          if (-not $p.WaitForExit(5000)) { $incomplete = $true; $out += "`n(final owned process cleanup exceeded five seconds)" }
        }
      } catch { $incomplete = $true; $out += "`n(final owned process cleanup failed: $_)" }
      try { $p.Dispose() } catch { $incomplete = $true; $out += "`n(process disposal failed: $_)" }
      if ($null -ne $nativeHandle -and -not $nativeHandle.IsClosed) { $incomplete = $true; $out += "`n(native process handle did not close)" }
    }
    if ($env:GESHER_CI_PROCESS_TRACE -eq '1') {
      $out += "`nINFO READER_CLEANUP helper=RunTimed tasksdone=$($cleanup.TasksComplete) pipesclosed=$($cleanup.PipesClosed) processclosed=$($null -ne $nativeHandle -and $nativeHandle.IsClosed) pipe-output=$stdoutRaw pipe-error=$stderrRaw"
    }
  }
  $global:LASTEXITCODE = if ($incomplete) { -1 } else { $nativeExit }
  return $out
}

function CheckTimed([string] $Name, [string] $Exe, [string[]] $Arguments, [string[]] $Expect, [int] $Seconds = 120, [switch] $Publish) {
  $out = RunTimed $Exe $Arguments $Seconds
  $code = $LASTEXITCODE
  if ($Publish) { Write-Host $out }
  $missing = $Expect | Where-Object { -not $out.Contains($_) }
  if ($code -eq 0 -and -not $missing) {
    Write-Host "PASS  $Name"
  } else {
    Write-Host "FAIL  $Name (exit $code; missing: $($missing -join ', '))"
    Write-Host $out
    $script:failed++
  }
}

# Starting a process does not make its Binder endpoint ready. Use the same
# protocol handshake as the packaged launcher before servicemanager opens it,
# then wait for that manager to own the context before any framework client.
function Start-ReadyServiceManager([Diagnostics.Process] $Broker, [string] $Device,
    [string] $ManagerLogBase, [string] $BrokerLog) {
  $manager = $null
  try {
    if ($Broker.HasExited) { throw "binderd for $Device exited before readiness: $($Broker.ExitCode)" }
    $readyVm = @("-Xbootclasspath:$bcpApp", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
      '-Xint', '-Xusejit:false')
    $readyOut = RunTimed "$Dir/dalvikvm.exe" ($readyVm + 'com.gesher.server.RuntimeCommands',
      'wait-binder', $Device, [string]$Broker.Id, '15000') 15
    $readyCode = $LASTEXITCODE
    if ($readyCode -ne 0 -or -not $readyOut.Contains("binder endpoint accepted a protocol connection: $Device")) {
      throw "binderd for $Device did not become ready (exit $readyCode): $readyOut"
    }
    if ($Broker.HasExited) { throw "binderd for $Device exited after readiness: $($Broker.ExitCode)" }
    $manager = Start-Process "$Dir/servicemanager.exe" -PassThru -NoNewWindow -ErrorAction Stop `
      -RedirectStandardOutput "$ManagerLogBase.out" -RedirectStandardError "$ManagerLogBase.log"
    $timer = [Diagnostics.Stopwatch]::StartNew()
    while ($timer.ElapsedMilliseconds -lt 15000) {
      if ($Broker.HasExited) { throw "binderd for $Device exited while waiting for servicemanager: $($Broker.ExitCode)" }
      if ($manager.HasExited) { throw "servicemanager for $Device exited before readiness: $($manager.ExitCode)" }
      $managerLog = if (Test-Path -LiteralPath "$ManagerLogBase.log") {
        (Get-Content -LiteralPath "$ManagerLogBase.log" -Raw -ErrorAction Stop) + ''
      } else { '' }
      if ($managerLog.Contains('servicemanager: ready on /dev/binder') -and
          $timer.ElapsedMilliseconds -lt 15000 -and -not $Broker.HasExited -and -not $manager.HasExited) {
        return $manager
      }
      Start-Sleep -Milliseconds 100
    }
    throw "servicemanager for $Device did not become ready within 15 s"
  } catch {
    $startupFailure = $_
    foreach ($owned in $manager, $Broker) {
      if ($null -eq $owned) { continue }
      try {
        if (-not $owned.HasExited) { $owned.Kill($true) }
        if (-not $owned.WaitForExit(5000)) { Write-Host "Owned startup process $($owned.Id) did not stop within five seconds" }
      } catch { Write-Host "Owned startup process cleanup failed: $_" }
      finally { $owned.Dispose() }
    }
    foreach ($log in $BrokerLog, "$ManagerLogBase.log") {
      Write-Host "--- $log"
      Get-Content -LiteralPath $log -ErrorAction SilentlyContinue | Select-Object -Last 80 | Out-Host
    }
    if ($env:GESHER_BINDER -eq $Device) { Remove-Item Env:GESHER_BINDER -ErrorAction SilentlyContinue }
    throw $startupFailure
  }
}

# The driver's ABI across processes: binderd, a context manager and a client
# with nested calls, objects passed both ways, and a death notification.
CheckTimed 'binder: native process/thread lifetime and pipe churn' "$Dir/binder_lifetime_test.exe" @() @(
  'retained allocations=0 bytes=0')

CheckTimed 'binder: /dev/binder across processes (binderd, raw ioctls)' "$Dir/binder_probe.exe" @() @(
  'binder probe: all passed')

# libbinder over it, with frameworks/native's servicemanager.
CheckTimed 'binder: servicemanager and libbinder across processes' "$Dir/libbinder_probe.exe" @() @(
  'libbinder probe: all passed')

# The framework's Binder between two dalvikvm processes: binderd and
# servicemanager for a device of this run's own, a service process that
# registers itself with ServiceManager, and a client (tests/dex-services).
# BinderTest reads $ANDROID_ROOT/build.prop, as gesher-app does.
Copy-Item "$Dir/build.prop" (Join-Path $root 'system') -Force
$device = "tests-$PID"
$logs = Join-Path $root 'services-logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$env:GESHER_BINDER = $device
$env:GESHER_BINDER_TRACE = '1'
$binderd = Start-Process "$Dir/binderd.exe" -ArgumentList $device -PassThru -NoNewWindow `
  -RedirectStandardOutput "$logs/binderd.out" -RedirectStandardError "$logs/binderd.log"
Remove-Item Env:GESHER_BINDER_TRACE
$servicemanager = Start-ReadyServiceManager $binderd $device "$logs/servicemanager" "$logs/binderd.log"
$bcpServices = (('core-oj', 'core-libart', 'core-icu4j', 'framework') | ForEach-Object { NoDrive "$Dir/$_.jar" }) -join ':'
$dvm = @("-Xbootclasspath:$bcpServices", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
  '-Xint', '-Xusejit:false', '-cp', (NoDrive "$Dir/services-tests.dex"))
CheckTimed 'binder: CursorWindow inline/shared-memory Parcel data and lifetime' "$Dir/dalvikvm.exe" `
  ($dvm + 'gesher.services.CursorWindowParcelTest') @('CursorWindowParcelTest all passed')
# The XML sniffer and native apps rely on true cursor-independent reads/writes.
CheckTimed 'runtime: positioned file I/O preserves cursors, rights and open-file identity' "$Dir/dalvikvm.exe" `
  ($dvm + 'gesher.services.PositionedIoTest') @('PASS PositionedIoTest') 90 -Publish
$service = Start-Process "$Dir/dalvikvm.exe" -ArgumentList ($dvm + 'gesher.services.BinderTest', 'service') `
  -PassThru -NoNewWindow -RedirectStandardOutput "$logs/service.out" -RedirectStandardError "$logs/service.err"
$failedBefore = $failed
CheckTimed 'binder: two dalvikvm processes, ServiceManager, a Binder passed back, death' "$Dir/dalvikvm.exe" `
  ($dvm + 'gesher.services.BinderTest', 'client') @('BinderTest all passed',
    'BinderTest PASS remote SYSPROPS reports, live values, local-only explicit report, ordinary-set silence and callback removal') 240 -Publish
$cursorName = "gesher.cursor.tests.$PID"
$cursorService = Start-Process "$Dir/dalvikvm.exe" `
  -ArgumentList ($dvm + 'gesher.services.CursorWindowParcelTest', 'service', $cursorName) `
  -PassThru -WindowStyle Hidden -RedirectStandardOutput "$logs/cursor-service.out" -RedirectStandardError "$logs/cursor-service.err"
CheckTimed 'binder: CursorWindow types/data and descriptor lifetime across two processes' "$Dir/dalvikvm.exe" `
  ($dvm + 'gesher.services.CursorWindowParcelTest', 'client', $cursorName) @(
    'CursorWindowParcelTest: two-process Binder inline/shared-memory cursor transfer preserves types/data and descriptor lifetime',
    'CursorWindowParcelTest all passed')
# android.view.Surface in Parcels (compat/framework/surface_parcel.cc, docs/graphics.md):
# read back in its consumer's process, the consumer's own surface; across processes a
# producer whose frames reach the consumer through a memfd (a browser's GPU process
# drawing into its SurfaceView), the consumer's size and its release coming back.
CheckTimed 'graphics: a Surface in a Parcel read back in its consumer''s process is the consumer''s own' "$Dir/dalvikvm.exe" `
  ($dvm + 'gesher.services.SurfaceParcelTest') @(
    'SurfaceParcelTest: a SurfaceTexture''s Surface read back in its own process is the same native surface',
    'SurfaceParcelTest: a released Surface travels as no surface',
    'SurfaceParcelTest all passed')
$surfaceName = "gesher.surface.tests.$PID"
$surfaceService = Start-Process "$Dir/dalvikvm.exe" `
  -ArgumentList ($dvm + 'gesher.services.SurfaceParcelTest', 'service', $surfaceName) `
  -PassThru -WindowStyle Hidden -RedirectStandardOutput "$logs/surface-service.out" -RedirectStandardError "$logs/surface-service.err"
CheckTimed 'graphics: a Surface parceled to another process: its frames, sizes, release and memfds' "$Dir/dalvikvm.exe" `
  ($dvm + 'gesher.services.SurfaceParcelTest', 'client', $surfaceName) @(
    'SurfaceParcelTest: an ImageReader''s Surface drawn by process',
    '64x32, 0 pixels differ, the producer''s time stamp',
    'SurfaceParcelTest: six frames through one memfd the producer reuses; the consumer keeps no descriptor',
    'SurfaceParcelTest: acquired RGBA snapshots survive remote producer reuse and independent release',
    'SurfaceParcelTest: parceled again it stays the same producer; parceled back, the consumer''s own Surface',
    'SurfaceParcelTest: a SurfaceTexture''s Surface read into the producer''s releases the earlier one',
    'SurfaceParcelTest: SurfaceTexture.setDefaultBufferSize(48, 24) reaches the producer with its next frame',
    'SurfaceParcelTest: the SurfaceTexture released, the producer''s lockCanvas or post throws IllegalArgumentException and its memfd is closed',
    'SurfaceParcelTest: a producer''s Surface released takes its memfd with it',
    'SurfaceParcelTest all passed') 180
foreach ($p in $surfaceService, $cursorService, $service, $servicemanager, $binderd) {
  if ($p -and -not $p.HasExited) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }
}
if ($failed -ne $failedBefore) {
  foreach ($f in 'service.out', 'service.err', 'cursor-service.out', 'cursor-service.err', 'surface-service.out',
      'surface-service.err', 'servicemanager.log', 'binderd.log') {
    Write-Host "--- $f"
    Get-Content "$logs/$f" -ErrorAction SilentlyContinue | Select-Object -Last 80 | Out-Host
  }
}
Remove-Item Env:GESHER_BINDER

# gesher-app parses the APK with the framework's own parser (PackageParser2,
# com.gesher.server.ApkPackage) in its single-process mode, the installer's.
CheckTimed 'services: gesher-app parses lifecycle.apk with PackageParser2 (single process)' "$Dir/dalvikvm.exe" @(
  "-Xbootclasspath:$bcpApp", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
  '-Xint', '-Xusejit:false', 'com.gesher.app.Main', (NoDrive "$Dir/lifecycle.apk")) @(
  'gesher-app: com.gesher.lifecycle parsed by PackageParser2: 1 activities',
    'gesher-app: stand-in services in this process: account, activity, activity_task, alarm, appops, appwidget, audio, auth, batteryproperties, batterystats, blob_store, clipboard, connectivity, content, country_detector, credential, crossprofileapps, device_identifiers, device_policy, deviceidle, display, domain_verification, dropbox, gesher.alert_window, gesher.bluetooth, gesher.camera_source, gesher.wifi, grammatical_inflection, input, input_method, iphonesubinfo, isub, jobscheduler, locale, location, media_router, media_session, mount, notification, package, permission_checker, permissionmgr, phone, power, print, restrictions, rollback, search, sensitive_content_protection_service, shortcut, speech_recognition, statusbar, storagestats, telephony.registry, textservices, thermalservice, trust, uimode, uri_grants, usagestats, usb, user, vibrator_manager, webviewupdate, window',
  'gesher-app: com.gesher.lifecycle.LifecycleActivity onResume',
  'gesher-app: done') 300

# Passes when every line of $Expect is in $Out, in that order.
function CheckOrdered([string] $Name, [string] $Out, [string[]] $Expect, [int] $Code = 0) {
  $at = 0
  $missing = @()
  foreach ($e in $Expect) {
    $i = $Out.IndexOf($e, $at)
    if ($i -lt 0) { $missing += $e } else { $at = $i + $e.Length }
  }
  if ($Code -eq 0 -and -not $missing) {
    Write-Host "PASS  $Name"
    return $true
  }
  Write-Host "FAIL  $Name (exit $Code; missing or out of order: $($missing -join ' | '))"
  $script:failed++
  return $false
}

# system_server-lite: com.gesher.server.SystemServer parses lifecycle.apk and
# registers the system services with servicemanager over binderd. gesher-app
# --system-server, in another process, is an app process the framework's way
# (android.app.GesherAppProcess): ActivityThread.attach → attachApplication;
# its launcher thread asks for the launch (startActivityAndWait). The server
# binds the process (bindApplication, with the ApplicationSharedMemory region
# passed as a file descriptor over binder) and drives the activity with
# client transactions (LaunchActivityItem + ResumeActivityItem); once it is
# idle the launcher removes the task, and the server pauses, stops and
# destroys the activity (PauseActivityItem, StopActivityItem,
# DestroyActivityItem) and ends the process (scheduleExit). A second run asks
# the activity to finish() itself.
# Keep the exact handles from each successful Start-Process. Every later throw
# (including fixture prerequisites) must retire the manual device before returning.
$manualServicesOwned = [Collections.Generic.List[object]]::new()
$manualServicesFailure = $null
$manualServicesBinder = $env:GESHER_BINDER
function Own-ManualService([Diagnostics.Process] $Process, [string] $Role) {
  # Retain the object even if reading its identity fails; the finally must still
  # try to retire this successful start, and must report any unproved cleanup.
  $record = [pscustomobject]@{ Process=$Process; Handle=$null; Role=$Role; Pid=$null; Created=$null }
  $manualServicesOwned.Add($record)
  $record.Handle = $Process.SafeHandle
  $record.Pid = $Process.Id
  $record.Created = $Process.StartTime.ToUniversalTime().ToFileTimeUtc()
  Write-Host "SERVICE_FIXTURE_OWN role=$Role pid=$($record.Pid) created=$($record.Created)"
}
try {
$device = "apps-$PID"
$env:GESHER_BINDER = $device
$binderd = Start-Process "$Dir/binderd.exe" -ArgumentList $device -PassThru -NoNewWindow `
  -RedirectStandardOutput "$logs/apps-binderd.out" -RedirectStandardError "$logs/apps-binderd.log"
Own-ManualService $binderd binderd
$servicemanager = Start-ReadyServiceManager $binderd $device "$logs/apps-servicemanager" "$logs/apps-binderd.log"
Own-ManualService $servicemanager servicemanager
$dvmApp = @("-Xbootclasspath:$bcpApp", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
  '-Xint', '-Xusejit:false')
function SettingsFixtureSetup([string[]] $Arguments) {
  $savedUid = $env:GESHER_UID; $savedBinderUid = $env:GESHER_BINDER_UID
  try {
    # Local setup owns stand-in services. Remote setup is a genuine shell
    # operator admitted through the protected broker's actual kernel peer.
    $uid = if ($Arguments.Count -gt 0 -and $Arguments[0] -eq '--remote') { '2000' } else { '1000' }
    $env:GESHER_UID = $uid; $env:GESHER_BINDER_UID = $uid
    RunTimed "$Dir/dalvikvm.exe" ($dvmApp + '-cp', (NoDrive "$Dir/services-tests.dex"),
      'gesher.services.FixtureSettingsSetup' + $Arguments) 90
  } finally {
    $env:GESHER_UID = $savedUid; $env:GESHER_BINDER_UID = $savedBinderUid
  }
}
# A declared special permission is not a runtime/signature grant. Commit the
# actual fixture's WRITE_SETTINGS AppOp before the server loads its policy snapshot.
$settingsSetup = SettingsFixtureSetup @((NoDrive "$Dir/components.apk"))
if ($LASTEXITCODE -ne 0 -or $settingsSetup -notmatch 'FixtureSettingsSetup persisted special access UID ([0-9]+) package com\.gesher\.components') {
  throw "Components special-access setup failed: $settingsSetup"
}
$componentsUid = [int]$Matches[1]
if ($componentsUid -lt 10000 -or $componentsUid -gt 19999) { throw 'Components fixture requires an ordinary admitted UID' }
Write-Host $settingsSetup
$server = Start-Process "$Dir/dalvikvm.exe" -PassThru -NoNewWindow `
  -ArgumentList ($dvmApp + 'com.gesher.server.SystemServer', (NoDrive "$Dir/lifecycle.apk"), (NoDrive "$Dir/components.apk")) `
  -RedirectStandardOutput "$logs/system_server.out" -RedirectStandardError "$logs/system_server.err"
Own-ManualService $server system_server
$failedBefore = $failed
$appOut = RunTimed "$Dir/dalvikvm.exe" ($dvmApp + 'com.gesher.app.Main', '--system-server',
  (NoDrive "$Dir/lifecycle.apk")) 400
$appCode = $LASTEXITCODE
$ok = CheckOrdered 'services: gesher-app --system-server, lifecycle.apk to onResume with the services in system_server' $appOut @(
  'gesher-app: system services from servicemanager: ',
  ' (in another process)',
  'gesher-app: package com.gesher.lifecycle from the system server''s package manager',
  'LifecycleApplication onCreate, package=com.gesher.lifecycle',
  'LifecycleActivity onCreate',
  'LifecycleActivity onStart',
  'label=Lifecycle Activity, greeting=Hello from a resource, theme attr=from-theme, windowActionBar=false') $appCode
$ok = (CheckOrdered 'services: the launcher removes the task: onPause, onStop, onDestroy, then the server ends the process' $appOut @(
  'gesher-app: startActivityAndWait: result 0, com.gesher.lifecycle/.LifecycleActivity',
  'gesher-app: removing task ',
  'LifecycleActivity onPause',
  'LifecycleActivity onStop',
  'LifecycleActivity onDestroy',
  'gesher-app: the system server ended the process (scheduleExit)',
  'gesher-app: done') $appCode) -and $ok
if (-not $ok) { Write-Host $appOut }
Start-Sleep -Milliseconds 500
$serverOut = (Get-Content "$logs/system_server.out" -Raw -ErrorAction SilentlyContinue) + ''
$null = CheckOrdered 'services: system_server attaches the app process and drives it with client transactions' $serverOut @(
  'system_server: attachApplication: process ',
  'system_server: bindApplication: process ',
  'system_server: finishAttachApplication: process ',
  'system_server: scheduleTransaction LaunchActivityItem, ResumeActivityItem to com.gesher.lifecycle/com.gesher.lifecycle.LifecycleActivity',
  'system_server: activityResumed: com.gesher.lifecycle/com.gesher.lifecycle.LifecycleActivity',
  'system_server: activityIdle: com.gesher.lifecycle/com.gesher.lifecycle.LifecycleActivity',
  'system_server: removing task ',
  'system_server: scheduleTransaction PauseActivityItem',
  'system_server: activityPaused: ',
  'system_server: scheduleTransaction StopActivityItem',
  'system_server: activityStopped: ',
  'system_server: scheduleTransaction DestroyActivityItem',
  'system_server: activityDestroyed: ',
  'system_server: scheduleExit: process ')

# The activity finishes itself (lifecycle.apk with the extra
# com.gesher.lifecycle.FINISH): finishActivity → the same three steps.
$appOut = RunTimed "$Dir/dalvikvm.exe" ($dvmApp + 'com.gesher.app.Main', '--system-server',
  '--ez', 'com.gesher.lifecycle.FINISH', 'true', (NoDrive "$Dir/lifecycle.apk")) 400
$appCode = $LASTEXITCODE
if (-not (CheckOrdered 'services: LifecycleActivity finish(): the system server pauses, stops and destroys it' $appOut @(
  'LifecycleActivity onResume',
  'LifecycleActivity finish()',
  'LifecycleActivity onPause',
  'LifecycleActivity onStop',
  'LifecycleActivity onDestroy',
  'gesher-app: the system server ended the process (scheduleExit)',
  'gesher-app: done') $appCode)) { Write-Host $appOut }

# A runtime permission request (lifecycle.apk with com.gesher.lifecycle.REQUEST_PERMISSIONS):
# The test operator grants the actual requested permission through the normal host
# shell API. The application still requests it and must receive its real callback.
$grantOut = RunTimed "$Dir/dalvikvm.exe" ($dvmApp + 'com.gesher.server.RuntimeCommands',
  'pm', 'grant', 'com.gesher.lifecycle', 'android.permission.CAMERA') 45
if ($LASTEXITCODE -ne 0 -or -not $grantOut.Contains('Permission grant completed for com.gesher.lifecycle')) {
  throw "Lifecycle CAMERA prerequisite grant failed: $grantOut"
}
try {
$appOut = RunTimed "$Dir/dalvikvm.exe" ($dvmApp + 'com.gesher.app.Main', '--system-server', '--keep-task',
  '--ez', 'com.gesher.lifecycle.REQUEST_PERMISSIONS', 'true', (NoDrive "$Dir/lifecycle.apk")) 400
$appCode = $LASTEXITCODE
if (-not (CheckOrdered 'services: requestPermissions: permissionmgr grants it, onRequestPermissionsResult' $appOut @(
  'LifecycleActivity onResume',
  'LifecycleActivity onRequestPermissionsResult 7: android.permission.CAMERA=0',
  'LifecycleActivity onDestroy',
  'gesher-app: done') $appCode)) { Write-Host $appOut }
} finally {
  $revokeOut = RunTimed "$Dir/dalvikvm.exe" ($dvmApp + 'com.gesher.server.RuntimeCommands',
    'pm', 'revoke', 'com.gesher.lifecycle', 'android.permission.CAMERA') 45
  if ($LASTEXITCODE -ne 0 -or -not $revokeOut.Contains('Permission revoke completed for com.gesher.lifecycle')) {
    throw "Lifecycle CAMERA prerequisite cleanup failed: $revokeOut"
  }
}

# The rest of the app model in the system server (tests/apps/components):
# MainActivity runs each step after the previous one ended, then finishes;
# gesher-app --keep-task leaves the task alone, so the run ends with the app.
# Activities: startActivityForResult, a standard activity started on top of
# itself (a new instance), an implicit start through an intent filter, a
# singleTop activity started again (onNewIntent), the back stack unwinding
# (onRestart, the result, onResume). Services: started (stopService,
# stopSelf), bound (the onBind Binder back in the same process), foreground
# (a notification channel and notification to the stand-in notification
# manager). Broadcasts: a registered receiver, a manifest receiver
# (explicit). Providers: the app's own, installed at bindApplication, and
# the settings stand-in.
function CheckSequences([string] $Name, [string] $Out, [object[]] $Sequences, [int] $Code = 0) {
  $missing = @()
  foreach ($seq in $Sequences) {
    $at = 0
    foreach ($e in $seq) {
      $i = $Out.IndexOf($e, $at)
      if ($i -lt 0) { $missing += $e } else { $at = $i + $e.Length }
    }
  }
  if ($Code -eq 0 -and -not $missing) {
    Write-Host "PASS  $Name"
    return $true
  }
  Write-Host "FAIL  $Name (exit $Code; missing or out of order: $($missing -join ' | '))"
  $script:failed++
  return $false
}
$appOut = RunTimed "$Dir/dalvikvm.exe" ($dvmApp + 'com.gesher.app.Main', '--system-server', '--keep-task',
  (NoDrive "$Dir/components.apk")) 400
$appCode = $LASTEXITCODE
$c = 'components: '
$ok = CheckSequences 'services: activities start activities: startActivityForResult, standard, implicit, singleTop (onNewIntent), the back stack and the result' $appOut @(
  @("${c}MainActivity onResume #1", "${c}MainActivity onPause", "${c}SecondActivity#1 onCreate",
    "${c}SecondActivity#1 started by .MainActivity, in MainActivity's task: true", "${c}SecondActivity#1 onResume #1",
    "${c}SecondActivity#1 onPause", "${c}SecondActivity#2 onCreate",
    "${c}SecondActivity#2 started by startActivity (no result), in MainActivity's task: true", "${c}SecondActivity#2 onResume #1",
    "${c}SecondActivity#2 starts com.gesher.components.SINGLE_TOP (implicit)", "${c}SecondActivity#2 onPause",
    "${c}SingleTopActivity#1 onCreate", "${c}SingleTopActivity#1 intent n=1", "${c}SingleTopActivity#1 onResume #1",
    "${c}SingleTopActivity#1 onPause", "${c}SingleTopActivity#1 onNewIntent n=2", "${c}SingleTopActivity#1 onResume #2",
    "${c}SingleTopActivity#1 finish()", "${c}SingleTopActivity#1 onPause",
    "${c}SecondActivity#2 onResume #2", "${c}SecondActivity#2 finish()",
    "${c}SecondActivity#1 onResume #2", "${c}SecondActivity#1 setResult(RESULT_OK, answer=42), finish()",
    "${c}MainActivity onRestart", "${c}MainActivity onStart",
    "${c}MainActivity onActivityResult: request 1, result RESULT_OK, answer 42", "${c}MainActivity onResume #2"),
  @("${c}MainActivity onPause", "${c}MainActivity onStop", "${c}MainActivity onRestart"),
  @("${c}SingleTopActivity#1 finish()", "${c}SingleTopActivity#1 onStop", "${c}SingleTopActivity#1 onDestroy"),
  @("${c}SecondActivity#2 finish()", "${c}SecondActivity#2 onStop", "${c}SecondActivity#2 onDestroy"),
  @("${c}SecondActivity#1 setResult(RESULT_OK, answer=42), finish()", "${c}SecondActivity#1 onStop", "${c}SecondActivity#1 onDestroy")
) $appCode
if ($appOut.Contains('SingleTopActivity#2')) {
  Write-Host 'FAIL  services: singleTop made a second instance'
  $failed++
  $ok = $false
}
$ok = (CheckSequences 'services: startService, stopService and stopSelf: onCreate, onStartCommand, onDestroy' $appOut @(
  ,@("${c}step: started service, stopService", "${c}stopService: true", "${c}CounterService onCreate",
    "${c}CounterService onStartCommand start id 1, n=1", "${c}CounterService onStartCommand start id 2, n=2",
    "${c}CounterService onDestroy", "${c}step: started service, stopSelf", "${c}CounterService onCreate",
    "${c}CounterService onStartCommand start id 1, n=0", "${c}CounterService stopSelf(1)", "${c}CounterService onDestroy")
) $appCode) -and $ok
$ok = (CheckSequences 'services: bindService and unbindService, the Binder from onBind back in the same process' $appOut @(
  ,@("${c}step: bound service", "${c}bindService: true", "${c}LocalService onCreate", "${c}LocalService onBind",
    "${c}onServiceConnected .LocalService: LocalBinder, the service's own Binder: true, add(2, 3) = 5",
    "${c}unbindService", "${c}LocalService onUnbind", "${c}LocalService onDestroy")
) $appCode) -and $ok
$ok = (CheckSequences 'services: a foreground service: startForegroundService, its notification to the stand-in notification manager' $appOut @(
  ,@("${c}step: foreground service", "${c}ForegroundService onCreate", "${c}ForegroundService notification channel verified",
    "${c}ForegroundService startForeground(7), channel gesher",
    "${c}ForegroundService stopForeground, stopSelf", "${c}ForegroundService onDestroy")
) $appCode) -and $ok
$ok = (CheckSequences 'services: broadcasts: registerReceiver and sendBroadcast, a manifest receiver for an explicit broadcast' $appOut @(
  ,@("${c}step: broadcasts", "${c}registered receiver onReceive com.gesher.components.PING, n=7",
    "${c}sendBroadcast to ManifestReceiver (explicit)",
    "${c}ManifestReceiver onReceive com.gesher.components.HELLO (ReceiverRestrictedContext)")
) $appCode) -and $ok
$ok = (CheckSequences 'services: content providers: the app''s own (installed at bindApplication), insert and query; Settings from the settings stand-in' $appOut @(
  @("${c}ItemsProvider onCreate", "${c}ComponentsApplication onCreate, providers installed: true"),
  @("${c}step: content providers", "${c}insert apple: content://com.gesher.components.items/items/1",
    "${c}insert banana: content://com.gesher.components.items/items/2",
    "${c}query content://com.gesher.components.items/items: 2 rows: apple, banana",
    "${c}Settings.System font_scale=1.0, Settings.Secure android_id=6765736865720000, Settings.Global auto_time=1",
    "${c}Settings.System gesher_test after putInt: 7", "${c}searchable metadata and provider suggestions verified",
    "${c}all steps ran", "${c}MainActivity onDestroy",
    'gesher-app: the system server ended the process (scheduleExit)', 'gesher-app: done')
) $appCode) -and $ok
if (-not $ok) { Write-Host $appOut }
Start-Sleep -Milliseconds 500
$serverOut = (Get-Content "$logs/system_server.out" -Raw -ErrorAction SilentlyContinue) + ''
$s = 'system_server: '
$null = CheckSequences 'services: system_server drives components.apk: NewIntentItem, ActivityResultItem, services, receivers, providers, notifications' $serverOut @(
  ,@("${s}com.gesher.components parsed by PackageParser2: 9 activities, 4 services, 1 receivers, 1 providers",
    "${s}publishContentProviders: com.gesher.components.items (com.gesher.components.ItemsProvider)",
    "${s}scheduleTransaction NewIntentItem to com.gesher.components/com.gesher.components.SingleTopActivity",
    "${s}scheduleTransaction ActivityResultItem, ResumeActivityItem to com.gesher.components/com.gesher.components.MainActivity",
    "${s}scheduleCreateService com.gesher.components/.CounterService", "${s}scheduleServiceArgs com.gesher.components/.CounterService",
    "${s}scheduleStopService com.gesher.components/.CounterService", "${s}stopSelf com.gesher.components/.CounterService (start id 1)",
    "${s}scheduleBindService com.gesher.components/.LocalService", "${s}publishService com.gesher.components/.LocalService",
    "${s}scheduleUnbindService com.gesher.components/.LocalService",
    "${s}notification 7 posted for com.gesher.components: channel gesher (importance 2, a toast of Gesher.App.com.gesher.components)",
    "${s}notification 7 of com.gesher.components cancelled, its toast removed",
    "${s}registerReceiver from com.gesher.components: com.gesher.components.PING",
    "${s}scheduleReceiver com.gesher.components/com.gesher.components.ManifestReceiver",
    "${s}settings: updated system key gesher_test", "${s}scheduleExit: process ")
)
# A real SpellCheckerService runs in the fixture's :checker process. Only the
# host may select it, then real AOSP client APIs exercise both remote sessions.
$checkerRun = $dvmApp + 'com.gesher.app.Main', '--system-server', '--keep-task',
  '--activity', '.SpellCheckerActivity'
$checkerApk = NoDrive "$Dir/components.apk"
$checkerUnselected = RunTimed "$Dir/dalvikvm.exe" ($checkerRun + '--ez',
  'spell-checker-unselected', 'true', $checkerApk) 90
$checkerCode = $LASTEXITCODE
$null = CheckOrdered 'text services: installed unselected APK is discoverable but inactive' `
  $checkerUnselected @('spell checker contract: unselected APK remains inactive') $checkerCode
$checkerCommand = $dvmApp + 'com.gesher.server.RuntimeCommands', 'spell-checker'
foreach ($checkerOptions in @(
  @{ Args = @('use', 'com.gesher.components/.TestSpellChecker') },
  @{ Args = @('language', '1002') },
  @{ Args = @('enable') }
)) {
  $checkerAdminOut = RunTimed "$Dir/dalvikvm.exe" ($checkerCommand + $checkerOptions.Args) 45
  $checkerAdminCode = $LASTEXITCODE
  $null = CheckOrdered "text services: trusted host $($checkerOptions.Args[0])" `
    $checkerAdminOut @('Spell-checker setting updated') $checkerAdminCode
}
try {
  $checkerOut = RunTimed "$Dir/dalvikvm.exe" ($checkerRun + $checkerApk) 90
  $checkerCode = $LASTEXITCODE
  $null = CheckOrdered 'text services: real word, sentence, language and cancellation Binder contracts' `
    $checkerOut @('spell checker contract: distinct process, words, sentence, locale, cancel and close passed') $checkerCode
  $checkerServerOut = (Get-Content "$logs/system_server.out" -Raw -ErrorAction SilentlyContinue) + ''
  $null = CheckOrdered 'text services: provider binding is released after both sessions close' `
    $checkerServerOut @('scheduleBindService com.gesher.components/.TestSpellChecker',
    'publishService com.gesher.components/.TestSpellChecker', 'scheduleUnbindService com.gesher.components/.TestSpellChecker')
} finally {
  $checkerResetOut = RunTimed "$Dir/dalvikvm.exe" ($checkerCommand + 'automatic') 45
  $checkerResetCode = $LASTEXITCODE
  $null = CheckOrdered 'text services: restore automatic checker selection' `
    $checkerResetOut @('Spell-checker setting updated') $checkerResetCode
}
} catch {
  $manualServicesFailure = $_
  throw
} finally {
  $manualServicesExitCode = $global:LASTEXITCODE
  $manualServicesCleanup = @()
  for ($index = $manualServicesOwned.Count - 1; $index -ge 0; $index--) {
    $record = $manualServicesOwned[$index]
    $retired = $false; $problem = ''
    try {
      if ($null -eq $record.Handle -or $record.Handle.IsClosed) {
        throw 'Owned process handle was already closed by startup failure cleanup'
      }
      if (-not $record.Process.HasExited) { $record.Process.Kill($true) }
      $retired = $record.Process.WaitForExit(5000)
      if (-not $retired) { throw 'Owned manual service did not retire within five seconds' }
    } catch { $problem = [string]$_ }
    finally {
      try { $record.Process.Dispose() }
      catch { $problem += " Dispose failed: $_" }
    }
    Write-Host "SERVICE_FIXTURE_RETIRE role=$($record.Role) pid=$($record.Pid) created=$($record.Created) exited=$retired closed=$($record.Handle.IsClosed) problem=$problem"
    if ($problem -or -not $retired -or -not $record.Handle.IsClosed) {
      $manualServicesCleanup += "$($record.Role): $problem (exited=$retired, closed=$($record.Handle.IsClosed))"
    }
  }
  $env:GESHER_BINDER = $manualServicesBinder
  $global:LASTEXITCODE = $manualServicesExitCode
  if ($manualServicesCleanup.Count) {
    $script:failed++
    $cleanupMessage = 'Owned manual-device cleanup failed: ' + ($manualServicesCleanup -join '; ')
    if ($null -ne $manualServicesFailure) {
      # Report cleanup too, without replacing the original exception/exit status.
      Write-Error -ErrorAction Continue $cleanupMessage
    } else { throw $cleanupMessage }
  }
}
Start-Sleep -Milliseconds 500
$serverOut = (Get-Content "$logs/system_server.out" -Raw -ErrorAction SilentlyContinue) + ''
$missing = @(
  'system_server: com.gesher.lifecycle parsed by PackageParser2: 1 activities',
  'system_server: registered uri_grants, package, activity, activity_task, gesher.alert_window, window, display, user, restrictions, blob_store, rollback, input, audio, media_session, media_router, content, input_method, textservices, notification, uimode, mount',
  'system_server: finishing com.gesher.lifecycle/com.gesher.lifecycle.LifecycleActivity (app-request)'
) | Where-Object { -not $serverOut.Contains($_) }
if (-not $missing) {
  Write-Host 'PASS  services: system_server parses lifecycle.apk and registers package, activity, activity_task, window, display, user, input_method, notification, uimode'
} else {
  Write-Host "FAIL  services: system_server parses lifecycle.apk and registers its services (missing: $($missing -join ', '))"
  $failed++
}
$standIns = ([regex]::Matches($serverOut + (Get-Content "$logs/system_server.err" -Raw -ErrorAction SilentlyContinue), 'stand-in \S+ not implemented') | ForEach-Object Value) -join '; '
Write-Host "services: system_server stand-in methods called but not implemented: $(if ($standIns) { $standIns } else { 'none' })"
if ($failed -ne $failedBefore) {
  foreach ($f in 'system_server.out', 'system_server.err', 'apps-servicemanager.log', 'apps-binderd.log') {
    Write-Host "--- $f"
    Get-Content "$logs/$f" -ErrorAction SilentlyContinue | Select-Object -Last 80 | Out-Host
  }
}
# The manual-device finally restored the prior Binder environment.

# The Gesher device (docs/services.md, ADR 0026): binderd, servicemanager and a
# persistent system server that every launch shares, started detached by the
# first launcher (com.gesher.app.Launcher, what gesher-app runs) and found by
# the next ones through data/system/gesher-device under a named mutex;
# installed packages (data/app/<package>-<n>/base.apk, data/system/packages.list);
# app processes the system server starts on demand (android.app.GesherAppProcess,
# paired by their start sequence number) and ends when nothing keeps them.
$launcher = $dvmApp + 'com.gesher.app.Launcher'
# These apps run headless (no Win32 windows; the launcher removes the task once
# the activity is idle): windows on the device are 30-graphics.ps1's checks.
$env:GESHER_APP_WINDOW = 'headless'
$deviceLogs = Join-Path $root 'logs'
$stateFile = Join-Path $root 'data/system/gesher-device'

# The device's state file (Java properties).
function DeviceState {
  if (-not (Test-Path $stateFile)) { return $null }
  $state = @{}
  foreach ($line in Get-Content $stateFile) {
    if ($line -match '^\s*[#!]' -or $line -notmatch '=') { continue }
    $k, $v = $line -split '=', 2
    $state[$k.Trim()] = ($v -replace '\\(.)', '$1')
  }
  return $state
}

# The device's processes that still run, as "name pid" strings.
function DeviceAlive($state) {
  $alive = @()
  foreach ($n in 'system_server', 'servicemanager', 'binderd') {
    $id = [int]$state[$n]
    if ($id -gt 0 -and (Get-Process -Id $id -ErrorAction SilentlyContinue)) { $alive += "$n $id" }
  }
  return $alive
}

function DeviceLogs {
  foreach ($f in Get-ChildItem $deviceLogs -Filter *.log -ErrorAction SilentlyContinue) {
    Write-Host "--- $($f.Name)"
    Get-Content $f.FullName -ErrorAction SilentlyContinue | Select-Object -Last 60 | Out-Host
  }
}

# Starts a program like RunTimed, without waiting; WaitTimed collects it.
function StartTimed([string] $Exe, [string[]] $Arguments) {
  $psi = [Diagnostics.ProcessStartInfo]::new($Exe)
  foreach ($a in $Arguments) { $psi.ArgumentList.Add($a) }
  $psi.UseShellExecute = $false
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  $p = [Diagnostics.Process]::Start($psi)
  return @{ Process = $p; Out = $p.StandardOutput.ReadToEndAsync(); Err = $p.StandardError.ReadToEndAsync() }
}

function WaitTimed($t, [int] $Seconds) {
  try {
  $timedOut = -not $t.Process.WaitForExit($Seconds * 1000)
  $out = ''
  if ($timedOut) {
    $out += "`n(timed out after $Seconds s)"
    try { $t.Process.Kill($true) } catch { $out += "`n(process kill failed: $_)" }
    if (-not $t.Process.WaitForExit(5000)) { $out += "`n(process still alive five seconds after kill)" }
  }
  foreach ($pipe in @(@{ Task = $t.Out; Name = 'stdout' }, @{ Task = $t.Err; Name = 'stderr' })) {
    try {
      if ($pipe.Task.Wait(10000)) { $out += $pipe.Task.Result }
      else { $timedOut = $true; $out += "`n($($pipe.Name) did not complete within ten seconds)" }
    } catch { $timedOut = $true; $out += "`n($($pipe.Name) read failed: $_)" }
  }
  $global:LASTEXITCODE = if ($timedOut) { -1 } else { $t.Process.ExitCode }
  return $out
  } finally { $t.Process.Dispose() }
}

function ServerPid([string] $out) {
  if ($out -match 'system server pid (\d+)') { return [int]$Matches[1] }
  return 0
}

$failedBefore = $failed
Remove-Item $stateFile -ErrorAction SilentlyContinue

# Two launchers at once, with no device running: one starts it, the other waits
# on the mutex and connects to it.
$a = StartTimed "$Dir/dalvikvm.exe" ($launcher + 'start')
$b = StartTimed "$Dir/dalvikvm.exe" ($launcher + 'start')
$outA = WaitTimed $a 400
$codeA = $LASTEXITCODE
$outB = WaitTimed $b 400
$codeB = $LASTEXITCODE
$both = $outA + "`n" + $outB
$started = ([regex]::Matches($both, 'gesher-app: started the Gesher device ')).Count
$connected = ([regex]::Matches($both, 'gesher-app: connected to the running Gesher device ')).Count
$serverPid = ServerPid $outA
if ($codeA -eq 0 -and $codeB -eq 0 -and $started -eq 1 -and $connected -eq 1 -and $serverPid -gt 0 -and
    (ServerPid $outB) -eq $serverPid -and (Get-Process -Id $serverPid -ErrorAction SilentlyContinue)) {
  Write-Host 'PASS  services: two launchers at once: one starts the Gesher device (binderd, servicemanager, system server, detached), the other waits for it and connects'
} else {
  Write-Host "FAIL  services: two launchers at once start one Gesher device (exit $codeA, $codeB; started $started, connected $connected)"
  Write-Host $both
  $failed++
}

# Bundled packages depend on this PC's real capabilities (for example, installed
# speech engines). Record their inventory before adding our fixtures, then require
# exactly two additional packages throughout the install/uninstall checks.
$initialList = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'list') 300
$initialListCode = $LASTEXITCODE
$initialPackageCount = ([regex]::Matches($initialList, '(?m)^package:')).Count
$initialPackageNoun = if ($initialPackageCount -eq 1) { 'package' } else { 'packages' }
if ($initialListCode -ne 0 -or $initialList -notmatch "(?m)^gesher-app: $initialPackageCount installed $initialPackageNoun\r?$" -or
    $initialList -match '(?m)^package:com\.gesher\.(lifecycle|peer|components) ') {
  Write-Host "FAIL  services: initial package inventory is consistent and contains no install fixtures (exit $initialListCode)"
  Write-Host $initialList
  $failed++
}
$expectedInstalledPackageCount = $initialPackageCount + 2

# Installed packages: install (copied into data/app/<package>-1/base.apk,
# listed in packages.list), the same APK again (unchanged), list
# (IPackageManager.getInstalledPackages and getPackageInfo across processes).
$out = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'install', (NoDrive "$Dir/lifecycle.apk")) 300
$code = $LASTEXITCODE
$out += RunTimed "$Dir/dalvikvm.exe" ($launcher + 'install', (NoDrive "$Dir/peer.apk")) 300
$code = [Math]::Max($code, $LASTEXITCODE)
$out += RunTimed "$Dir/dalvikvm.exe" ($launcher + 'install', (NoDrive "$Dir/lifecycle.apk")) 300
$code = [Math]::Max($code, $LASTEXITCODE)
$list = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'list') 300
$code = [Math]::Max($code, $LASTEXITCODE)
$registry = Get-Content (Join-Path $root 'data/system/packages.list') -Raw -ErrorAction SilentlyContinue
$ok = CheckOrdered 'services: gesher-app install and list: base.apk in data/app/<package>-<n>, packages.list, getInstalledPackages and getPackageInfo from the system server' ($out + $list) @(
  'gesher-app: connected to the running Gesher device ',
  'gesher-app: installed com.gesher.lifecycle (version 1) in ',
  '/app/com.gesher.lifecycle-1',
  'gesher-app: installed com.gesher.peer (version 1) in ',
  'gesher-app: com.gesher.lifecycle is installed and unchanged',
  "gesher-app: $expectedInstalledPackageCount installed packages",
  'package:com.gesher.lifecycle version 1.0 (1) ',
  '/app/com.gesher.lifecycle-1/base.apk, 1 activities, 0 services, 0 providers',
  'package:com.gesher.peer version 1.0 (1) ',
  '/app/com.gesher.peer-1/base.apk, 3 activities, 0 services, 2 providers') $code
if ($ok -and -not ((Test-Path (Join-Path $root 'data/app/com.gesher.peer-1/base.apk')) -and $registry -match "com\.gesher\.lifecycle`t" -and $registry -match "com\.gesher\.peer`t")) {
  Write-Host "FAIL  services: installed files (data/app, packages.list): $registry"
  $failed++
  $ok = $false
}
if (-not $ok) { Write-Host ($out + $list) }

# Real Launcher diagnostics cross wide argv into Android file I/O. The path has
# spaces and characters outside common Windows code pages; the missing-package
# reason also contains Unicode. Direct VM calls have captured output, so no modal
# shell dialog can block this check. Reuse the device already running above.
$launcherErrorDirectory = Join-Path ([IO.Path]::GetTempPath()) ('gesher-launch-error-' + [Guid]::NewGuid().ToString('N'))
$launcherErrorUnicode = [string][char]0x05D0 + [char]0x4E2D
$launcherErrorFile = Join-Path $launcherErrorDirectory ('reason ' + $launcherErrorUnicode + '.txt')
$launcherWrongErrorFile = Join-Path $launcherErrorDirectory 'caller-owned.txt'
$launcherSavedErrorCarrier = $env:GESHER_LAUNCH_ERROR_FILE
try {
  New-Item -ItemType Directory -Force $launcherErrorDirectory | Out-Null
  [IO.File]::WriteAllText($launcherWrongErrorFile, 'parent-only')
  $env:GESHER_LAUNCH_ERROR_FILE = $launcherWrongErrorFile
  $launcherErrorUrl = 'gesher-launch-error://missing/' + $launcherErrorUnicode
  foreach ($failureCase in @(
      @{ Package = 'com.gesher.launcherror.absent'; Expected = @('is not installed', $launcherErrorUrl); Name = 'missing package' },
      @{ Package = 'com.gesher.lifecycle'; Expected = @('android.intent.action.VIEW', 'startActivityAndWait: result -'); Name = 'unhandled view' })) {
    [IO.File]::WriteAllText($launcherErrorFile, '')
    $failureOut = RunTimed "$Dir/dalvikvm.exe" ($launcher + @('--launch-error-file', $launcherErrorFile,
      'view', $failureCase.Package, $launcherErrorUrl)) 60
    $failureCode = $LASTEXITCODE
    $failureReason = [IO.File]::ReadAllText($launcherErrorFile, [Text.UTF8Encoding]::new($false, $true))
    $failureMissing = @($failureCase.Expected | Where-Object { -not $failureReason.Contains($_) })
    if ($failureCode -eq 1 -and -not $failureMissing -and
        [IO.File]::ReadAllText($launcherWrongErrorFile) -eq 'parent-only') {
      Write-Host "PASS  services: Launcher $($failureCase.Name) writes UTF-8 diagnostics through a Unicode Windows path"
    } else {
      Write-Host "FAIL  services: Launcher $($failureCase.Name) diagnostic (exit $failureCode; missing: $($failureMissing -join ', '))"
      Write-Host $failureReason
      Write-Host $failureOut
      $failed++
    }
  }
} finally {
  if ($null -eq $launcherSavedErrorCarrier) { Remove-Item Env:GESHER_LAUNCH_ERROR_FILE -ErrorAction SilentlyContinue }
  else { $env:GESHER_LAUNCH_ERROR_FILE = $launcherSavedErrorCarrier }
  Remove-Item -LiteralPath $launcherErrorDirectory -Recurse -Force -ErrorAction SilentlyContinue
}

# The same file again is "unchanged" from install-sources.list (its size and last
# write time) without reading it; a new last write time (same bytes) is read and
# compared, and is still "unchanged".
$copy = Join-Path $root 'lifecycle-copy.apk'
Copy-Item "$Dir/lifecycle.apk" $copy -Force
$again = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'install', (NoDrive $copy)) 300
$code = $LASTEXITCODE
$again += RunTimed "$Dir/dalvikvm.exe" ($launcher + 'install', (NoDrive $copy)) 300
$code = [Math]::Max($code, $LASTEXITCODE)
(Get-Item $copy).LastWriteTime = (Get-Date).AddMinutes(5)
$again += RunTimed "$Dir/dalvikvm.exe" ($launcher + 'install', (NoDrive $copy)) 300
$code = [Math]::Max($code, $LASTEXITCODE)
$sources = Get-Content (Join-Path $root 'data/system/install-sources.list') -Raw -ErrorAction SilentlyContinue
$unchanged = ([regex]::Matches($again, 'com\.gesher\.lifecycle is installed and unchanged')).Count
if ($code -eq 0 -and $unchanged -eq 3 -and "$sources" -match "lifecycle-copy\.apk`t\d+`t\d+`t-1`t-1`tcom\.gesher\.lifecycle`t") {
  Write-Host 'PASS  services: installing the same file again is unchanged from install-sources.list (size and time), and after a new time by its bytes'
} else {
  Write-Host "FAIL  services: install-sources.list (exit $code, $unchanged of 3 unchanged): $sources"
  Write-Host $again
  $failed++
}
Remove-Item $copy -ErrorAction SilentlyContinue

# A launch through the device: lifecycle.apk (installed, unchanged), its
# process started by the system server, the activity to onResume, the task
# removed once idle, the process ended; the app's output comes from its log.
$out = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'launch', (NoDrive "$Dir/lifecycle.apk")) 400
$code = $LASTEXITCODE
$pidLifecycle = ServerPid $out
# The launcher's lines and the app's (copied from its log) interleave: each in order.
if (-not (CheckSequences 'services: gesher-app launch lifecycle.apk: the system server starts its process (GesherAppProcess, start seq), onResume, the task removed, the process ended' $out @(
  @('gesher-app: connected to the running Gesher device ',
    'gesher-app: com.gesher.lifecycle is installed and unchanged',
    'gesher-app: startActivityAndWait: result 0, com.gesher.lifecycle/.LifecycleActivity',
    'gesher-app: removing task ',
    'gesher-app: the process of com.gesher.lifecycle ended (exit code 0)',
    'gesher-app: done'),
  @('gesher-app: app process for com.gesher.lifecycle: pid ',
    'gesher-app: attached to the system server',
    'LifecycleApplication onCreate, package=com.gesher.lifecycle',
    'label=Lifecycle Activity, greeting=Hello from a resource, theme attr=from-theme, windowActionBar=false',
    'LifecycleActivity onDestroy',
    'gesher-app: the system server ended the process (scheduleExit)',
    'gesher-app: the process of com.gesher.lifecycle ended (exit code 0)')
) $code)) { Write-Host $out }

# A second app on the same device, installed and explicitly authorized before launch:
# components.apk runs its activities, services, broadcasts and providers to the
# end (--keep-task).
$componentsInstall = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'install', (NoDrive "$Dir/components.apk")) 180
if ($LASTEXITCODE -ne 0 -or -not $componentsInstall.Contains('gesher-app: installed com.gesher.components (version 1) in ')) {
  throw "Components actual installation failed: $componentsInstall"
}
foreach ($settingsMode in @(3, 1, 2, 0)) {
  $settingsAllowed = if ($settingsMode -eq 0) { 'true' } else { 'false' }
  $modeSetup = SettingsFixtureSetup @('--remote', [string]$componentsUid, 'com.gesher.components', [string]$settingsMode)
  if ($LASTEXITCODE -ne 0 -or -not $modeSetup.Contains("FixtureSettingsSetup live special access UID $componentsUid package com.gesher.components source ") -or
      -not $modeSetup.Contains(" mode $settingsMode")) { throw "Real settings mode setup failed: $modeSetup" }
  $modeOut = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'launch', 'com.gesher.components', '--activity', '.SettingsAccessActivity',
    '--keep-task', '--headless', '--ez', 'allowed', $settingsAllowed) 180
  $modeCode = $LASTEXITCODE
  Write-Host $modeSetup
  $null = CheckOrdered "services: Settings.System.canWrite and actual provider write, AppOp mode $settingsMode" $modeOut @(
    "components: settings special access canWrite $settingsAllowed uid $componentsUid pid ",
    '; secure/global and foreign package denied', 'gesher-app: done') $modeCode
  if ($modeCode -ne 0 -or -not $modeOut.Contains("components: settings special access canWrite $settingsAllowed uid $componentsUid pid ")) { Write-Host $modeOut }
}
$settingsSetup = SettingsFixtureSetup @('--remote', [string]$componentsUid, 'com.gesher.components')
if ($LASTEXITCODE -ne 0 -or -not $settingsSetup.Contains("FixtureSettingsSetup live special access UID $componentsUid package com.gesher.components source ")) {
  throw "Components installed special-access setup failed: $settingsSetup"
}
Write-Host $settingsSetup
$out = $componentsInstall + "`n" + (RunTimed "$Dir/dalvikvm.exe" ($launcher + 'launch', (NoDrive "$Dir/components.apk"), '--keep-task') 500)
$code = $LASTEXITCODE
$ok = CheckOrdered 'services: gesher-app launch components.apk --keep-task: installed and authorized before launch, its own process, every step' $out @(
  'gesher-app: connected to the running Gesher device ',
  'gesher-app: installed com.gesher.components (version 1) in ',
  'gesher-app: app process for com.gesher.components: pid ',
  "${c}MainActivity onResume #1", "${c}MainActivity onActivityResult: request 1, result RESULT_OK, answer 42",
  "${c}LocalService onDestroy", "${c}ManifestReceiver onReceive com.gesher.components.HELLO",
  "${c}query content://com.gesher.components.items/items: 2 rows: apple, banana",
  "${c}searchable metadata and provider suggestions verified", "${c}all steps ran",
  'gesher-app: the process of com.gesher.components ended (exit code 0)', 'gesher-app: done') $code
if (-not $ok) { Write-Host $out }
if ($ok -and $serverPid -gt 0 -and $pidLifecycle -eq $serverPid -and (ServerPid $out) -eq $serverPid) {
  Write-Host "PASS  services: launches share one system server (pid $serverPid): lifecycle.apk and components.apk, each in a process it started"
} elseif ($ok) {
  Write-Host "FAIL  services: launches share one system server (pids $serverPid, $pidLifecycle, $(ServerPid $out))"
  $failed++
}

# App Widgets (docs/app-widgets.md): widgethost.apk hosts widgetapp.apk's widgets on the
# device. The test operator records the bind consent the user would give in Gesher
# Widgets; everything else is the apps, the system server and Binder: providers parsed
# from the APK, the provider's process started by its broadcasts, its RemoteViews applied
# in the host's process, the size reported back, a click PendingIntent, collection items
# with fill-in intents, a partial update, a data change, the configuration activity and
# DELETED/DISABLED on removal.
if ((Test-Path "$Dir/widgetapp.apk") -and (Test-Path "$Dir/widgethost.apk")) {
  $widgetLog = Join-Path $deviceLogs 'com.gesher.widgetapp.log'
  $widgetBefore = if (Test-Path $widgetLog) { (Get-Item $widgetLog).Length } else { 0 }
  $widgetInstall = (RunTimed "$Dir/dalvikvm.exe" ($launcher + 'install', (NoDrive "$Dir/widgetapp.apk")) 180) +
    (RunTimed "$Dir/dalvikvm.exe" ($launcher + 'install', (NoDrive "$Dir/widgethost.apk")) 180)
  # The helper pins this live device and attaches through its native owner-shell
  # admission. Ambient UID overrides cannot authorize widget bind consent.
  $widgetGrant = RunTimed "$Dir/dalvikvm.exe" ($dvmApp + '-cp', (NoDrive "$Dir/services-tests.dex"),
    'gesher.services.WidgetBindGrantSetup', 'com.gesher.widgethost') 90
  $widgetOut = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'launch', 'com.gesher.widgethost', '--keep-task') 400
  $widgetCode = $LASTEXITCODE
  $widgetProvider = ''
  for ($i = 0; $i -lt 30; $i++) {
    $widgetProvider = if (Test-Path $widgetLog) { (Get-Content $widgetLog -Raw).Substring($widgetBefore) } else { '' }
    if ($widgetProvider.Contains('widgetapp: disabled')) { break }
    Start-Sleep 1
  }
  $widgetAll = $widgetInstall + "`n" + $widgetGrant + "`n" + $widgetOut
  $ok = CheckOrdered 'services: App Widgets on the device: discovery, bind, RemoteViews, size, click, collection, partial update, data change, configuration, removal' $widgetAll @(
    'WidgetBindGrantSetup live bind grant package com.gesher.widgethost uid ',
    'widgethost: public APK supplied ApplicationInfo label Widget fixture before provider discovery',
    'widgethost: providers [.ConfiguredProvider, .CounterProvider, .SimpleProvider]',
    'widgethost: counter info Counter min ', 'widgethost: bound ', 'widgethost: applied [count 0 size ',
    'widgethost: size reported ', 'widgethost: clicked [count 1 size ', 'widgethost: items [alpha0, beta0, gamma0]',
    'widgethost: partially updated [item 0]', 'widgethost: data changed [alpha1, beta1, gamma1] text [item 0]',
    'widgethost: bound configured ', 'widgethost: configured ', 'widgethost: removed, host has 0 widgets',
    'widgethost: all steps ran', 'gesher-app: done') $widgetCode
  if (-not $ok) { Write-Host $widgetAll; Write-Host $widgetProvider }
  $configuredUpdates = ([regex]::Matches($widgetProvider, 'widgetapp: configured update ')).Count
  Check 'services: App Widgets provider side: ENABLED, UPDATE, OPTIONS_CHANGED, clicks, items, configuration completion, DELETED, DISABLED' {
    $global:LASTEXITCODE = 0
    $widgetProvider
  } @('widgetapp: enabled', 'widgetapp: update [', 'widgetapp: options ', 'widgetapp: click ', 'widgetapp: item ',
      'widgetapp: configure ', 'widgetapp: deleted [', 'widgetapp: disabled')
  if ($configuredUpdates -ge 2) {
    Write-Host 'PASS  services: App Widgets: the configuration activity ending sends the configured widget its UPDATE'
  } else {
    Write-Host "FAIL  services: App Widgets: configured widget updates $configuredUpdates (expected bind and configuration completion)"
    Write-Host $widgetProvider
    $failed++
  }
  Check 'services: App Widgets: Gesher Widgets installed by the device and pin requests supported' {
    $global:LASTEXITCODE = 0
    $widgetOut + (Get-Content (Join-Path $deviceLogs 'system_server.log') -Raw -ErrorAction SilentlyContinue)
  } @('widgethost: pin supported true', 'widget host: com.gesher.widgets ')
  # The package inventory checks below count the fixtures installed before this block.
  $widgetUninstall = (RunTimed "$Dir/dalvikvm.exe" ($launcher + 'uninstall', 'com.gesher.widgethost') 300) +
    (RunTimed "$Dir/dalvikvm.exe" ($launcher + 'uninstall', 'com.gesher.widgetapp') 300)
  Check 'services: App Widgets fixtures uninstalled' {
    $global:LASTEXITCODE = 0
    $widgetUninstall
  } @('gesher-app: uninstalled com.gesher.widgethost', 'gesher-app: uninstalled com.gesher.widgetapp')
}

# Cross-package (tests/apps/peer): components' CrossActivity starts
# com.gesher.peer.SHOW, an implicit intent another package handles, for a
# result: the system server starts peer's process for the activity; then its
# ContentResolver uses peer's provider (insert, getType, call), and the server
# starts peer's process again for it, as peer's first process ended with its
# activity.
$peerLog = Join-Path $deviceLogs 'com.gesher.peer.log'
$peerBefore = if (Test-Path $peerLog) { (Get-Item $peerLog).Length } else { 0 }
$out = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'launch', (NoDrive "$Dir/components.apk"), '--activity', '.CrossActivity', '--keep-task') 500
$code = $LASTEXITCODE
# peer's second process ends after components' (its provider's last client).
$peerOut = ''
for ($i = 0; $i -lt 60; $i++) {
  $peerOut = if (Test-Path $peerLog) { (Get-Content $peerLog -Raw).Substring($peerBefore) } else { '' }
  if (([regex]::Matches($peerOut, 'the system server ended the process')).Count -ge 2) { break }
  Start-Sleep 1
}
$serverOut = (Get-Content (Join-Path $deviceLogs 'system_server.log') -Raw -ErrorAction SilentlyContinue) + ''
$ok = CheckOrdered 'services: cross-package: an implicit intent from components starts peer''s activity in a process of peer''s, and the result comes back' $out @(
  "${c}CrossActivity (pid ", ' starts com.gesher.peer.SHOW (implicit, another package) for a result',
  "${c}CrossActivity onPause",
  "${c}CrossActivity onActivityResult: request 2, result RESULT_OK, the peer's pid ",
  ', another process: true', "${c}CrossActivity onResume #2", "${c}the peer's process ended") $code
$ok = (CheckOrdered 'services: cross-package: components'' ContentResolver reaches peer''s provider (insert, getType, call), the system server starting peer''s process for it' $out @(
  "${c}peer provider insert: content://com.gesher.peer.notes/notes/1",
  "${c}peer provider getType: vnd.android.cursor.dir/vnd.gesher.note",
  "${c}peer provider call describe: notes [hello from components], in another process: true",
  "${c}cross-package steps ran", 'gesher-app: done') $code) -and $ok
$ok = (CheckSequences 'services: processes on demand: peer started for its activity, ended with it, started again for its provider, ended with its last client' ($peerOut + "`n" + $serverOut) @(
  @('gesher-app: app process for com.gesher.peer: pid ',
    'peer: PeerActivity onCreate in process com.gesher.peer (pid ', 'started by com.gesher.components/.CrossActivity',
    'peer: manifest-visible foreign searchable metadata verified',
    'peer: PeerActivity onDestroy', 'gesher-app: the system server ended the process (scheduleExit)',
    'gesher-app: app process for com.gesher.peer: pid ', 'peer: NotesProvider onCreate in process com.gesher.peer',
    'peer: NotesProvider insert hello from components', 'peer: NotesProvider call describe',
    'gesher-app: the system server ended the process (scheduleExit)'),
  @("${s}starting a process for com.gesher.peer (activity com.gesher.peer/com.gesher.peer.PeerActivity): pid ",
    "${s}attachApplication: process ", "${s}bindApplication: process ",
    "${s}scheduleExit: process ", ' (com.gesher.peer) has no activities, services or provider clients left',
    "${s}getContentProvider com.gesher.peer.notes from com.gesher.components: declared by com.gesher.peer, waiting for its process",
    "${s}starting a process for com.gesher.peer (provider com.gesher.peer.notes): pid ",
    "${s}publishContentProviders: com.gesher.peer.notes (com.gesher.peer.NotesProvider) in process ",
    ' (com.gesher.peer) has a client, process ',
    "${s}scheduleExit: process ", ' (com.gesher.peer) has no activities, services or provider clients left')
)) -and $ok
if (-not $ok) { Write-Host $out; Write-Host "--- com.gesher.peer.log"; Write-Host $peerOut }

# Uninstall: the package's code, data and entry go; list no longer has it.
$out = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'uninstall', 'com.gesher.peer') 300
$code = $LASTEXITCODE
$out += RunTimed "$Dir/dalvikvm.exe" ($launcher + 'list') 300
$code = [Math]::Max($code, $LASTEXITCODE)
$ok = CheckOrdered 'services: gesher-app uninstall: the package''s code, data and entry removed' $out @(
  # The components fixture installed above replaces the removed peer fixture.
  'gesher-app: uninstalled com.gesher.peer', "gesher-app: $expectedInstalledPackageCount installed packages",
  'package:com.gesher.lifecycle ', 'package:com.gesher.components ') $code
if ($ok -and ($out.Contains('package:com.gesher.peer') -or (Test-Path (Join-Path $root 'data/app/com.gesher.peer-1')) -or
    (Get-Content (Join-Path $root 'data/system/packages.list') -Raw) -match 'com\.gesher\.peer')) {
  Write-Host 'FAIL  services: uninstall left com.gesher.peer behind'
  $failed++
  $ok = $false
}
if (-not $ok) { Write-Host $out }

# Shutdown: the system server ends its app processes and itself; binderd and
# servicemanager, in its job, go with it; the state file is removed.
$state = DeviceState
$out = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'shutdown') 120
$code = $LASTEXITCODE
Start-Sleep 1
$left = if ($state) { DeviceAlive $state } else { @('no state file') }
if ($code -eq 0 -and $out.Contains('gesher-app: the Gesher device ') -and $out.Contains(' stopped') -and -not $left -and -not (Test-Path $stateFile) -and
    (Get-Content (Join-Path $deviceLogs 'system_server.log') -Raw).Contains('system_server: the Gesher device stopped')) {
  Write-Host 'PASS  services: gesher-app shutdown: the system server ends its app processes, then itself, binderd and servicemanager (one job)'
} else {
  Write-Host "FAIL  services: gesher-app shutdown (exit $code; still running: $($left -join ', '))"
  Write-Host $out
  $failed++
}

# Idle: a device whose GESHER_IDLE_TIMEOUT passes with no app process stops by itself.
$env:GESHER_IDLE_TIMEOUT = '20'
$out = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'start') 400
Remove-Item Env:GESHER_IDLE_TIMEOUT
$state = DeviceState
$left = @('no state file')
for ($i = 0; $i -lt 90 -and $state; $i++) {
  $left = DeviceAlive $state
  if (-not $left) { break }
  Start-Sleep 1
}
if ($state -and -not $left -and -not (Test-Path $stateFile) -and
    (Get-Content (Join-Path $deviceLogs 'system_server.log') -Raw).Contains('shutting down: idle: no app in use for 20 s')) {
  Write-Host 'PASS  services: an idle device stops by itself (GESHER_IDLE_TIMEOUT)'
} else {
  Write-Host "FAIL  services: an idle device stops by itself (still running: $($left -join ', '))"
  Write-Host $out
  $failed++
}

# Crash safety: a killed system server takes binderd and servicemanager with
# it (its job); the next launcher finds the state stale and cleans it up.
$out = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'start') 400
$state = DeviceState
if ($state) { Stop-Process -Id ([int]$state['system_server']) -Force -ErrorAction SilentlyContinue }
$left = @('no state file')
for ($i = 0; $i -lt 30 -and $state; $i++) {
  $left = DeviceAlive $state
  if (-not $left) { break }
  Start-Sleep 1
}
$status = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'status') 300
if ($state -and -not $left -and $status.Contains('gesher-app: cleaning up the Gesher device ') -and
    $status.Contains('gesher-app: no Gesher device is running') -and -not (Test-Path $stateFile)) {
  Write-Host 'PASS  services: a killed system server takes binderd and servicemanager with it; the next launcher cleans up the stale state'
} else {
  Write-Host "FAIL  services: crash safety (still running: $($left -join ', '))"
  Write-Host ($out + $status)
  $failed++
}
if ($state) { foreach ($n in DeviceAlive $state) { Stop-Process -Id ([int]($n -split ' ')[1]) -Force -ErrorAction SilentlyContinue } }
if ($failed -ne $failedBefore) { DeviceLogs }
Remove-Item Env:GESHER_APP_WINDOW -ErrorAction SilentlyContinue

# Manager construction and software-service completion contracts need no running
# device, installed app, UI, or hardware. Keep their state separate from the
# lifecycle fixtures above and never inherit a Binder device name.
$serviceContractsData = Join-Path $root 'service-contract-data'
New-Item -ItemType Directory -Force $serviceContractsData | Out-Null
$savedContractsData = $env:ANDROID_DATA
$savedContractsBinder = $env:GESHER_BINDER
try {
  $env:ANDROID_DATA = NoDrive $serviceContractsData
  Remove-Item Env:GESHER_BINDER -ErrorAction SilentlyContinue
  $dvmContracts = @("-Xbootclasspath:$bcpApp", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
    '-Xint', '-Xusejit:false', '-cp', (NoDrive "$Dir/services-tests.dex"))
  CheckTimed 'services: deviceidle real managers, all 22 methods, administrative denial' "$Dir/dalvikvm.exe" `
    ($dvmContracts + 'gesher.services.DeviceIdleContractTest') @('DeviceIdleContractTest all passed') 30
  CheckTimed 'services: idle shutdown: cached processes and self-rescheduling jobs do not hold the device, activities and foreground services do' "$Dir/dalvikvm.exe" `
    ($dvmContracts + 'gesher.services.ServiceFixtureRunner' + 'DeviceIdleShutdownTest') @('DeviceIdleShutdownTest all passed: 10') 30
  CheckTimed 'services: real ContextImpl manager construction and immediate policy rejection' "$Dir/dalvikvm.exe" `
    ($dvmContracts + 'gesher.services.ManagerConstructionBatchTest') @('ManagerConstructionBatchTest all passed (18 managers)') 30
  CheckTimed 'services: thermal usage shortcuts and unmanaged device policy contracts' "$Dir/dalvikvm.exe" `
    ($dvmContracts + 'gesher.services.ServiceFixtureRunner' + 'SoftwareServiceContractTest' +
      (NoDrive (Join-Path $PSScriptRoot '../../dex-services/fixtures/unsigned.apk'))) @('SoftwareServiceContractTest all passed') 30
  CheckTimed 'services: statusbar without a SystemUI bar: tile listening and add-tile answers' "$Dir/dalvikvm.exe" `
    ($dvmContracts + 'gesher.services.StatusBarContractTest') @('StatusBarContractTest all passed') 30
  CheckTimed 'services: existing and future registration callbacks, cancellation and death cleanup' "$Dir/dalvikvm.exe" `
    ($dvmContracts + 'gesher.services.ServiceRegistrationCallbackTest') @('ServiceRegistrationCallbackTest all passed') 30
  CheckTimed 'services: actual storage volumes, capacity, credential state and file allocation' "$Dir/dalvikvm.exe" `
    ($dvmContracts + 'gesher.services.StorageQueryContractTest') @('StorageQueryContractTest all passed:') 45
  CheckTimed 'services: DNS-SD state, cache expiry and cancellation ownership' "$Dir/dalvikvm.exe" `
    ($dvmContracts + 'gesher.services.NsdBrowseTransportTest') @('NsdBrowseTransportTest all passed: 189') 30
  . (Join-Path $PSScriptRoot '../run-nsd-browse-contract.ps1')
  CheckTimed 'services: DNS-SD mDNS codec, byte-exact TXT, resolver cache, loss and registration completions' "$Dir/dalvikvm.exe" `
    ($dvmContracts + 'gesher.services.NsdResolveTransportTest') @('NsdResolveTransportTest all passed:') 420
  CheckTimed 'services: DNS-SD resolution, service-info callbacks and registration through NsdManager' "$Dir/dalvikvm.exe" `
    ($dvmContracts + 'gesher.services.NsdResolveContractTest') @('NsdResolveContractTest all passed:') 60
  . (Join-Path $PSScriptRoot '../run-nsd-resolve-register-contract.ps1')
  $canonicalChecks = @(
    @{ Class = 'UserManagerProfilesTest'; Count = 49; Name = 'single-user profile, serial, identity and restriction contracts' },
    @{ Class = 'ApplicationRestrictionsTest'; Count = 16; Name = 'unmanaged restrictions queries and explicit unsupported approval' },
    @{ Class = 'BlobStoreContractTest'; Count = 87; Name = 'blob sessions, digest publication, quota admission, leases, and restart' },
    @{ Class = 'NsdContractTest'; Count = 66; Name = 'DNS-SD request overloads, callback executors and discovery lifecycle' },
    @{ Class = 'WifiUnsupportedTest'; Count = 51; Name = 'observed Wi-Fi state and unsupported controller mutations'; SystemContext = $true },
    @{ Class = 'WifiScannerUnsupportedTest'; Count = 8; Name = 'optional Wi-Fi scanner type resolves without hardware service'; SystemContext = $true },
    @{ Class = 'RoleManagerUnsupportedTest'; Count = 168; Name = 'RoleManager absence, permission, callback and mutation contracts' }
  )
  foreach ($contract in $canonicalChecks) {
    $savedContractUid = $env:GESHER_UID
    $savedContractBinderUid = $env:GESHER_BINDER_UID
    try {
      # These two fixtures create a system Context without admitting an APK.
      # Run that declared identity; an unadmitted application must stay denied.
      if ($contract.ContainsKey('SystemContext') -and $contract.SystemContext) {
        $env:GESHER_UID = '1000'; $env:GESHER_BINDER_UID = '1000'
      }
      CheckTimed "services: $($contract.Name)" "$Dir/dalvikvm.exe" `
        ($dvmContracts + "gesher.services.$($contract.Class)") @("$($contract.Class) all passed: $($contract.Count)") 30
    } finally {
      $env:GESHER_UID = $savedContractUid
      $env:GESHER_BINDER_UID = $savedContractBinderUid
    }
  }
  # Test-only classes call package-private WLAN parsers from gesher-app.jar.
  # On ART, the defining class loader is part of Java's runtime package identity.
  # Use the same boot class loader for the fixture without changing production APIs.
  $wifiBoot = "${bcpApp}:$(NoDrive "$Dir/services-tests.dex")"
  $wifiArgs = @("-Xbootclasspath:$wifiBoot", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
    '-Xint', '-Xusejit:false', 'gesher.services.WindowsWifiTest')
  CheckTimed 'services: native WLAN data and nonblocking live reads' "$Dir/dalvikvm.exe" `
    $wifiArgs @('WindowsWifiTest all passed: live nonblocking Windows API boundary') 30
  # The host-install fixture also exercises package-private production methods;
  # native Binder/Parcel run on ART, with only package publication recorded by the fixture.
  $hostInstallArgs = @("-Xbootclasspath:$wifiBoot", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
    '-Xint', '-Xusejit:false', 'com.gesher.server.HostInstallIntentTest')
  CheckTimed 'services: explicit host install intent, legacy compatibility and malformed Parcel refusal' "$Dir/dalvikvm.exe" `
    $hostInstallArgs @('HostInstallIntentTest', 'checks passed') 30
} finally {
  $env:ANDROID_DATA = $savedContractsData
  $env:GESHER_BINDER = $savedContractsBinder
}
} finally {
  if ($null -eq $servicesSavedUiLocale) { Remove-Item Env:GESHER_LOCALES -ErrorAction SilentlyContinue }
  else { $env:GESHER_LOCALES = $servicesSavedUiLocale }
}
