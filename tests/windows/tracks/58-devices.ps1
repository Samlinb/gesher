# Devices (docs/devices.md, ADR 0043): location over Windows' location service,
# sensors and cameras. Dot-sourced by run-tests.ps1, whose Check, NoDrive, $Dir,
# $root, $bcp and $failed these use; devices.apk (tests/apps/devices) runs in
# the single-process mode and on the Gesher device.

# Runs a program with a time limit, killing it and what it started on time-out.
function DevRun([string] $Exe, [string[]] $Arguments = @(), [int] $Seconds = 300, [string] $WorkingDirectory = '', [hashtable] $Environment = @{}) {
  $psi = [Diagnostics.ProcessStartInfo]::new($Exe)
  foreach ($a in $Arguments) { $psi.ArgumentList.Add($a) }
  if ($WorkingDirectory) { $psi.WorkingDirectory = $WorkingDirectory }
  $psi.UseShellExecute = $false
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  # The 2022 shutdown crash can exit inside ART's fatal handler. Keep its
  # bounded pre-handler context in the failing process's actual diagnostic.
  $psi.Environment['GESHER_TRACE_INVALID_SENTINEL'] = '1'
  foreach ($entry in $Environment.GetEnumerator()) { $psi.Environment[$entry.Key] = [string]$entry.Value }
  $p = [Diagnostics.Process]::Start($psi)
  $stdout = $p.StandardOutput.ReadToEndAsync()
  $stderr = $p.StandardError.ReadToEndAsync()
  $timedOut = -not $p.WaitForExit($Seconds * 1000)
  if ($timedOut) {
    $p.Kill($true)
    $p.WaitForExit()
  }
  $null = $stdout.Wait(10000), $stderr.Wait(10000)
  $out = $stdout.Result + $stderr.Result
  if ($timedOut) { $out += "`n(timed out after $Seconds s)" }
  if ($out.Contains('invalid sentinel before signal handler')) {
    $symbolizer = Join-Path $PSScriptRoot '../../../tools/symbolize.py'
    if ((Test-Path "$Dir/dalvikvm.map") -and (Test-Path -LiteralPath $symbolizer)) {
      $resolved = @($out | python $symbolizer "$Dir/dalvikvm.map")
      if ($LASTEXITCODE -eq 0) { $out = $resolved -join "`n" }
    }
    # Preserve the bounded context before DevCheck's category/200-line filter.
    # That filter otherwise hides the native fault's RIP and registers.
    ($out -split "`n" | Where-Object { $_ -match '^gesher-signal:' } |
      Select-Object -First 96) | ForEach-Object { Write-Host $_ }
  }
  $global:LASTEXITCODE = if ($timedOut) { -1 } else { $p.ExitCode }
  return $out
}

# Passes when each sequence's lines are in $Out in that order; prints $Out once on failure.
$script:devPrinted = @{}
function DevCheck([string] $Name, [string] $Out, [object[]] $Sequences, [int] $Code = 0, [string] $Tag = '') {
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
    return
  }
  Write-Host "FAIL  $Name (exit $Code; missing or out of order: $($missing -join ' | '))"
  $script:failed++
  if ($Tag -and -not $script:devPrinted[$Tag]) {
    $script:devPrinted[$Tag] = $true
    ($Out -split "`n" | Where-Object { $_ -match 'devices|location|camera|sensors|gesher-app|system_server|Exception|Error|FATAL| at ' } |
      Select-Object -First 200) | Out-Host
  }
}

Copy-Item "$Dir/framework-res.apk" (Join-Path $root 'system/framework') -Force
Copy-Item "$Dir/build.prop" (Join-Path $root 'system') -Force
$bcpDev = (('core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app') | ForEach-Object { NoDrive "$Dir/$_.jar" }) -join ':'
$dvmDev = @("-Xbootclasspath:$bcpDev", "-Ximage:$(NoDrive "$root/system")/framework/boot.art", '-Xint', '-Xusejit:false')
Check 'devices: camera request selection is atomic against cancel and flush' {
  DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
    'gesher.services.CameraRequestRaceTest') 90
} @('CameraRequestRaceTest: 1000 contended cancel/flush selections, ordered frame numbers, queued priority and disconnected stop passed')
Check 'devices: camera admission checks live grants and process attribution' {
  DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
    'gesher.services.CameraPermissionContractTest') 90
} @('CameraPermissionContractTest: both admission paths, live grants and UID attribution passed')
Check 'devices: camera callback/request admission bounds real native metadata and blocked consumers' {
  DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
    'gesher.services.CameraCallbackAdmissionTest') 90
} @('CameraCallbackAdmissionTest: real native metadata, bounded requests/callbacks, ordered flush and nonjoining close passed')
Check 'devices: camera autofocus is reported only where the driver focuses, with Android AF states' {
  DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
    'gesher.services.CameraAutofocusContractTest') 90
} @('CameraAutofocusContractTest: device flags, rear-only autofocus feature, AF modes, legacy focus modes and Android AF state transitions passed')
Check 'devices: camera session capabilities come from the device''s own rates and sizes, and admission matches them (C01)' {
  DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
    'gesher.services.CameraSessionCapabilityContractTest') 120
} @('CameraSessionCapabilityContractTest: device rates, advertised sizes, frame durations and FPS ranges, ', ' mandatory combinations admitted, unadvertised outputs refused passed')
$d = 'devices: location: '

# The location checks of devices.apk's LocationSteps (both modes).
function LocationChecks([string] $Mode, [string] $Out, [int] $Code, [bool] $PendingIntentReceived) {
  DevCheck "devices: location ($Mode): LocationManager from framework-location, the gps/network/fused/passive providers, no geocoder" $Out @(
    ,@("${d}providers [passive, network, fused, gps]", 'Geocoder.isPresent false',
      "${d}test gps added, enabled false", "${d}test gps enabled true")) $Code $Mode
  $pi = if ($PendingIntentReceived) {
    "${d}update to the PendingIntent pending intent gps 31.7767,35.2345 acc 5 mock true"
  } else {
    # Single process: the PendingIntent's broadcast is sent (no registered receiver
    # there: the process is not attached to a system server).
    'broadcastIntent act=com.gesher.devices.LOCATION'
  }
  DevCheck "devices: location ($Mode): a test provider in gps' place: requestLocationUpdates to a listener and a PendingIntent, getLastKnownLocation, getCurrentLocation, removeUpdates" $Out @(
    @("${d}update to the listener listener gps 31.7767,35.2345 acc 5 mock true",
      "${d}getLastKnownLocation gps gps 31.7767,35.2345 acc 5 mock true, passive gps 31.7767,35.2345 acc 5 mock true",
      "${d}getCurrentLocation current gps 31.7767,35.2345 acc 5 mock true",
      "${d}after removeUpdates(PendingIntent) listener gps 32.0853,34.7818 acc 5 mock true",
      "${d}and nothing else (nothing within 1000 ms)"),
    @('location: registerLocationPendingIntent gps for com.gesher.devices'), @($pi)) $Code $Mode
  DevCheck "devices: location ($Mode): provider disabled and enabled reach the listener; nothing after removeUpdates(listener)" $Out @(
    ,@("${d}test gps disabled: listener onProviderDisabled gps, enabled false",
      "${d}test gps enabled again: listener onProviderEnabled gps",
      "${d}after removeUpdates(listener) (nothing within 1000 ms)")) $Code $Mode
  DevCheck "devices: location ($Mode): fused as apps without Play services ask (LocationRequest, an Executor), test providers removed, Geocoder throws IOException" $Out @(
    ,@("${d}fused via LocationRequest and an Executor fused fused 29.5581,34.9482 acc 5 mock true",
      "${d}best provider fused", "${d}test providers removed",
      "${d}Geocoder throws IOException (no geocoder)", "${d}Windows network provider: ", "${d}done",
      'devices: all steps ran')) $Code $Mode
  # Windows' own location service: whatever this machine allows, the calls end cleanly.
  if ($Out -match 'location: Windows location: ([^\r\n]*)') { $win = $Matches[1] } else { $win = $null }
  if ($Out -match 'devices: location: Windows network provider: ([^\r\n]*)') { $net = $Matches[1] } else { $net = $null }
  if ($Code -eq 0 -and $win -and $net) {
    Write-Host "PASS  devices: location ($Mode): Windows.Devices.Geolocation answers: access $win; network provider: $net"
  } else {
    Write-Host "FAIL  devices: location ($Mode): Windows.Devices.Geolocation (access: $win; network provider: $net; exit $Code)"
    $script:failed++
  }
}

$sn = 'devices: sensors: '
# Sensors without hardware: the runners have none (Windows.Devices.Sensors' GetDefault
# answers null for each kind). By default Gesher's stationary accelerometer stands in for
# the missing motion sensors (gravity on Z, CONTRIBUTING.md): the production path.
function SensorsStationaryCheck([string] $Mode, [string] $Out, [int] $Code) {
  if ($Out -match 'sensors: (accelerometer: [^\r\n]*)') { $win = $Matches[1] } else { $win = '(not logged)' }
  DevCheck "devices: sensors ($Mode): no Windows motion sensor here ($win); Gesher's stationary accelerometer by default: the list, gravity-only events on a Handler, flush, unregisterListener" $Out @(
    ,@("${sn}1 sensors: Gesher Stationary Accelerometer (android.sensor.accelerometer)",
      "${sn}accelerometer Gesher Stationary Accelerometer, range 78.4532, min delay 10000 us",
      "${sn}registerListener(accelerometer) true, first event Gesher Stationary Accelerometer 0.00,0.00,9.81 accuracy 3",
      "${sn}accelerometer events keep coming: 4 more", "${sn}flush: flush Gesher Stationary Accelerometer",
      "${sn}after unregisterListener (nothing within 500 ms)", "${sn}no light sensor",
      "${sn}done")) $Code $Mode
}
# With GESHER_SENSOR_FALLBACK=0 the list is empty and registering fails cleanly.
function SensorsEmptyCheck([string] $Mode, [string] $Out, [int] $Code) {
  if ($Out -match 'sensors: (accelerometer: [^\r\n]*)') { $win = $Matches[1] } else { $win = '(not logged)' }
  DevCheck "devices: sensors ($Mode): SystemSensorManager over Windows.Devices.Sensors; no sensors here, an empty list, registerListener false ($win)" $Out @(
    ,@("${sn}0 sensors", "${sn}no accelerometer; registerListener answers false", "${sn}no light sensor",
      "${sn}done")) $Code $Mode
}
# GESHER_SENSOR_TEST's sensors, below the framework's natives: the whole path.
function SensorsTestCheck([string] $Mode, [string] $Out, [int] $Code) {
  DevCheck "devices: sensors ($Mode): GESHER_SENSOR_TEST's accelerometer and light sensor through SystemSensorManager: the list, events on a Handler, flush, unregisterListener" $Out @(
    ,@("${sn}2 sensors: Gesher Test Accelerometer (android.sensor.accelerometer), Gesher Test Light Sensor (android.sensor.light)",
      "${sn}accelerometer Gesher Test Accelerometer, range 78.4532, min delay 10000 us",
      "${sn}registerListener(accelerometer) true, first event Gesher Test Accelerometer 0.00,0.00,9.81 accuracy 3",
      "${sn}accelerometer events keep coming: 4 more", "${sn}flush: flush Gesher Test Accelerometer",
      "${sn}after unregisterListener (nothing within 500 ms)",
      "${sn}light event Gesher Test Light Sensor 250.00,0.00,0.00 accuracy 3",
      "${sn}flush backlog: 128 accepted pairs, overflow rejected, 256 completions", "${sn}done")) $Code $Mode
}

$cm = 'devices: camera: '
# Cameras without hardware: Media Foundation finds no capture device on the runners.
function CameraEmptyCheck([string] $Mode, [string] $Out, [int] $Code) {
  if ($Out -match 'camera: ((no )?Media Foundation[^;\r\n]*)') { $mf = $Matches[1] } else { $mf = '(not logged)' }
  DevCheck "devices: camera ($Mode): CameraManager over Media Foundation; no camera here ($mf): an empty id list, openCamera throws, legacy Camera none, no ACTION_IMAGE_CAPTURE activity" $Out @(
    ,@("${cm}0 cameras", "${cm}legacy android.hardware.Camera.getNumberOfCameras() 0",
      "${cm}legacy Camera.open() answers null", "${cm}ACTION_IMAGE_CAPTURE resolves to null",
      "${cm}camcorderProfile empty hasHigh=false, getAll=null",
      "${cm}no cameras; openCamera(`"0`") throws IllegalArgumentException", "${cm}done")) $Code $Mode
}
# GESHER_CAMERA_TEST's camera, below the camera service: Camera2 end to end.
function CameraTestCheck([string] $Mode, [string] $Out, [int] $Code) {
  $before = $script:failed
  DevCheck "devices: camera ($Mode): GESHER_CAMERA_TEST's camera through Camera2: characteristics (its media types' rate), openCamera, the support query over every mandatory combination, a session, repeating preview into a YUV ImageReader, a JPEG still capture, close" $Out @(
    ,@("${cm}1 cameras: 0",
      "${cm}camcorderProfile 0 hasHigh=true, hasLow=true, hasVga=true, has1080p=false, hasMissing=false, high=640x480, low=320x240, get1080p=RuntimeException, getAll=640x480 codec=2, getAll1080p=null",
      "${cm}0 facing 1, level 4, YUV_420_888 [640x480, 320x240], JPEG [640x480, 320x240]",
      "${cm}0 min frame durations 640x480 33333334, 320x240 33333334, AE target FPS ranges [[15, 30], [30, 30]], physical camera ids []",
      "${cm}openCamera opened 0", "${cm}mandatory stream combinations all supported: true (",
      "four YUV outputs supported: false", "${cm}createCaptureSession configured",
      "${cm}repeating preview: first frame preview 640x480 format 35, 3 planes, Y(10,100)=110, timestamp>0 true",
      "${cm}preview frames keep coming: true, results true",
      "${cm}still capture: capture completed, sensor timestamp>0 true, JPEG quality 90; still JPEG 320x240, starts FFD8 true, decodes to 320x240",
      "${cm}close closed 0", "${cm}done")) $Code "camera $Mode"
  if ($script:failed -gt $before) {
    ($Out -split "`n" | Where-Object { $_ -match 'camera|Camera|Image|still' } | Select-Object -Last 80) | Out-Host
  }
  # The frames came through Media Foundation: its source reader over the test camera's
  # IMFMediaSource (YUY2, converted to NV12 by the reader's video processing).
  $opens = [regex]::Matches($Out, 'camera: opened gesher-test at (\d+x\d+) through ([^\r\n]*)')
  $viaMf = @($opens | Where-Object { $_.Groups[2].Value -like 'Media Foundation (IMFSourceReader over the test media source*' })
  if ($Out -match '(test camera \(GESHER_CAMERA_TEST\)[^;\r\n]*)') { $tc = $Matches[1] } else { $tc = '(not logged)' }
  if ($Code -eq 0 -and $viaMf.Count -gt 0 -and $viaMf.Count -eq $opens.Count) {
    Write-Host "PASS  devices: camera ($Mode): the test camera's frames through Media Foundation: $tc; opened at $(($opens | ForEach-Object { $_.Groups[1].Value }) -join ', ') through $($viaMf[0].Groups[2].Value)"
  } elseif ($Mode -ne 'single process' -and $opens.Count -eq 0) {
    # The Gesher device's app process logs to its own log, not always here.
    Write-Host "SKIP  devices: camera ($Mode): the app process' open log is not in this output"
  } else {
    Write-Host "FAIL  devices: camera ($Mode): the test camera's frames through Media Foundation ($tc; $($opens.Count) opens, $($viaMf.Count) through Media Foundation; exit $Code)"
    $script:failed++
    ($Out -split "`n" | Where-Object { $_ -match 'camera' } | Select-Object -First 60) | Out-Host
  }
}

# The legacy android.hardware.Camera over the same test camera (hwsvc2, ADR 0051).
function LegacyCameraCheck([string] $Mode, [string] $Out, [int] $Code) {
  DevCheck "devices: camera ($Mode): the legacy android.hardware.Camera over GESHER_CAMERA_TEST's camera: info, parameters, a 320x240 NV21 preview into callback buffers, autoFocus, takePicture (shutter, raw, JPEG), release" $Out @(
    ,@("${cm}legacy android.hardware.Camera.getNumberOfCameras() 1", "${cm}legacy Camera.open() answers a camera",
      "${cm}legacy 1 cameras, 0 facing 0, orientation 0", "${cm}legacy open(0) opened",
      "${cm}legacy parameters: preview sizes [640x480, 320x240], preview format 17, picture sizes [640x480, 320x240], focus fixed, zoom false, flash null",
      "${cm}legacy preview at 320x240: first frame 115200 bytes, Y(10,100)=", 'previewEnabled true',
      "${cm}legacy preview frames keep coming: true", "${cm}legacy autoFocus true",
      "${cm}legacy takePicture: shutter, raw null, JPEG starts FFD8 true, decodes to 320x240; previewEnabled after false",
      "${cm}legacy released")) $Code "legacy $Mode"
}

# Geocoder: Windows.Services.Maps (MapLocationFinder) without a map service key. The app's
# Geocoder stays absent (isPresent false, IOException) while this is what Windows answers.
$sourceRoot = (& git rev-parse --show-toplevel).Trim()
if ($LASTEXITCODE -ne 0) { throw 'Cannot identify source root for geocoder source check' }
$sourceOverrides = Join-Path $sourceRoot 'overrides.json'
$overridesBefore = (& git hash-object -- $sourceOverrides).Trim()
if ($LASTEXITCODE -ne 0) { throw 'Cannot hash source overrides before geocoder' }
$overridesHead = (& git rev-parse 'HEAD:overrides.json').Trim()
if ($LASTEXITCODE -ne 0) { throw 'Cannot identify committed source overrides' }
$overridesRawBefore = (Get-FileHash -LiteralPath $sourceOverrides -Algorithm SHA256).Hash
if ($overridesBefore -cne $overridesHead) { throw 'Source overrides already changed before geocoder' }
. (Join-Path $PSScriptRoot '../helpers/geocoder-compile.ps1')
$geoWork = Join-Path $env:RUNNER_TEMP ('geocoder-work-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $geoWork -ErrorAction Stop | Out-Null
try {
New-GeocoderProbeAssembly
$geoScript = Join-Path $PSScriptRoot '../helpers/geocoder-provider-probe.ps1'
# Bound activation/COM startup as well as the asynchronous wait. Reading Result
# after a false Wait used to block until the entire test job timed out.
$geo = (DevRun 'powershell.exe' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $geoScript, (Join-Path $PSScriptRoot 'geocoder-operation.ps1')) 45 $geoWork).Trim()
if ($LASTEXITCODE -eq 0 -and $geo -match 'status: ([A-Za-z]+)') {
  Write-Host "PASS  devices: geocoder: Windows.Services.Maps without a map service key answers $($Matches[1]) (Geocoder stays absent: isPresent false, IOException)"
} else {
  Write-Host "FAIL  devices: geocoder: Windows.Services.Maps did not answer: $geo"
  $script:failed++
}

} finally {
  try { Remove-GeocoderProbeAssembly } finally {
    $resolvedGeoWork = [IO.Path]::GetFullPath($geoWork)
    $tempPrefix = [IO.Path]::GetFullPath($env:RUNNER_TEMP).TrimEnd('\') + '\'
    if (-not $resolvedGeoWork.StartsWith($tempPrefix, [StringComparison]::OrdinalIgnoreCase) -or
        [IO.Path]::GetFileName($resolvedGeoWork) -notmatch '^geocoder-work-[0-9a-f]{32}$') { throw 'Invalid geocoder work directory' }
    if (((Get-Item -LiteralPath $resolvedGeoWork -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { throw 'Geocoder work directory became a reparse point; preserved' }
    $entries = @(Get-ChildItem -LiteralPath $resolvedGeoWork -Force)
    foreach ($entry in $entries) {
      if ($entry.PSIsContainer -or ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) -or $entry.Name -cne 'overrides.json') { throw 'Unexpected geocoder work entry; preserved' }
      Remove-Item -LiteralPath $entry.FullName -Force
    }
    Remove-Item -LiteralPath $resolvedGeoWork
  }
}

# Admit the actual fixture APK and persist explicit operator grants before exercising
# location/camera APIs. No application is granted permissions merely for requesting them.
$permissionSetup = DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
  'gesher.services.FixturePermissionSetup', (NoDrive "$Dir/devices.apk"),
  'android.permission.ACCESS_COARSE_LOCATION', 'android.permission.ACCESS_FINE_LOCATION',
  'android.permission.CAMERA') 90 '' @{ GESHER_UID = '1000'; GESHER_BINDER_UID = '1000' }
if ($LASTEXITCODE -ne 0 -or -not $permissionSetup.Contains('FixturePermissionSetup persisted grants verified') -or
    $permissionSetup -notmatch 'FixturePermissionSetup UID ([0-9]+) package com\.gesher\.devices') {
  throw "Devices permission prerequisites failed: $permissionSetup"
}
$devicesUid = [int]$Matches[1]
if ($devicesUid -lt 10000 -or $devicesUid -gt 19999) { throw 'Devices fixture did not receive an ordinary application UID' }
Write-Host $permissionSetup
$devicesIdentity = @{ GESHER_UID = [string]$devicesUid; GESHER_BINDER_UID = [string]$devicesUid }

# The shipped capture app is an ordinary CAMERA-permission client too. This is
# an explicit test-operator decision for this isolated profile, not a production auto-grant.
$cameraPermissionSetup = DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
  'gesher.services.FixturePermissionSetup', (NoDrive "$Dir/gesher-camera.apk"),
  'android.permission.CAMERA') 90 '' @{ GESHER_UID = '1000'; GESHER_BINDER_UID = '1000' }
if ($LASTEXITCODE -ne 0 -or -not $cameraPermissionSetup.Contains('FixturePermissionSetup persisted grants verified') -or
    $cameraPermissionSetup -notmatch 'FixturePermissionSetup UID ([0-9]+) package com\.gesher\.camera') {
  throw "Camera app permission prerequisite failed: $cameraPermissionSetup"
}
$cameraUid = [int]$Matches[1]
if ($cameraUid -lt 10000 -or $cameraUid -gt 19999) { throw 'Camera app did not receive an ordinary application UID' }
Write-Host $cameraPermissionSetup

# Single process: the services in the app's own process (gesher-app --single-process).
$out = DevRun "$Dir/dalvikvm.exe" ($dvmDev + 'com.gesher.app.Main', (NoDrive "$Dir/devices.apk")) 400 '' $devicesIdentity
$code = $LASTEXITCODE
LocationChecks 'single process' $out $code $false
SensorsStationaryCheck 'single process' $out $code
CameraEmptyCheck 'single process' $out $code
$env:GESHER_SENSOR_FALLBACK = '0'
$env:GESHER_DEVICES_STEPS = 'sensors'
$out = DevRun "$Dir/dalvikvm.exe" ($dvmDev + 'com.gesher.app.Main', (NoDrive "$Dir/devices.apk")) 400 '' $devicesIdentity
SensorsEmptyCheck 'single process, GESHER_SENSOR_FALLBACK=0' $out $LASTEXITCODE
Remove-Item Env:GESHER_SENSOR_FALLBACK
Remove-Item Env:GESHER_DEVICES_STEPS
$env:GESHER_SENSOR_TEST = '1'
$env:GESHER_CAMERA_TEST = '1'
$env:GESHER_DEVICES_STEPS = 'sensors,camera'
$out = DevRun "$Dir/dalvikvm.exe" ($dvmDev + 'com.gesher.app.Main', (NoDrive "$Dir/devices.apk")) 400 '' $devicesIdentity
$code = $LASTEXITCODE
SensorsTestCheck 'single process' $out $code
CameraTestCheck 'single process' $out $code
LegacyCameraCheck 'single process' $out $code
Remove-Item Env:GESHER_DEVICES_STEPS
# An app that asks for neither permission (tests/apps/nodevices): refused, as on Android.
$out = DevRun "$Dir/dalvikvm.exe" ($dvmDev + 'com.gesher.app.Main', (NoDrive "$Dir/nodevices.apk")) 400
$nd = 'nodevices: '
DevCheck 'devices: permissions (single process): without ACCESS_*_LOCATION LocationManager throws SecurityException; without CAMERA openCamera throws SecurityException' $out @(
  ,@("${nd}location: getLastKnownLocation throws SecurityException",
    "${nd}location: requestLocationUpdates throws SecurityException", "${nd}camera: 1 cameras",
    "${nd}camera: openCamera throws SecurityException", "${nd}done")) $LASTEXITCODE 'nodevices'

# The Gesher device: the location service in the system server, the app in a process
# of its own, across binder (listeners, the PendingIntent's broadcast, parcelled Locations).
# A device of its own, started with GESHER_SENSOR_TEST and GESHER_CAMERA_TEST (its app
# processes inherit them).
$launcherDev = $dvmDev + 'com.gesher.app.Launcher'
$null = DevRun "$Dir/dalvikvm.exe" ($launcherDev + 'shutdown') 120
# Admission to the installed registry is distinct from the earlier standalone
# PM. Grant after the real install, through the running server's Binder policy.
$installDevices = DevRun "$Dir/dalvikvm.exe" ($launcherDev + 'install', (NoDrive "$Dir/devices.apk")) 180
if ($LASTEXITCODE -ne 0) { throw "Devices remote installation prerequisite failed: $installDevices" }
$remotePermissions = DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
  'gesher.services.FixturePermissionSetup', '--remote', [string]$devicesUid, 'com.gesher.devices',
  'android.permission.ACCESS_COARSE_LOCATION', 'android.permission.ACCESS_FINE_LOCATION',
  'android.permission.CAMERA') 90 '' @{ GESHER_UID = '2000'; GESHER_BINDER_UID = '2000' }
if ($LASTEXITCODE -ne 0 -or -not $remotePermissions.Contains('FixturePermissionSetup live installed grants verified') -or
    -not $remotePermissions.Contains("FixturePermissionSetup remote UID $devicesUid package com.gesher.devices source ")) {
  throw "Devices remote permission prerequisites failed: $remotePermissions"
}
Write-Host $remotePermissions
$out = DevRun "$Dir/dalvikvm.exe" ($launcherDev + 'launch', (NoDrive "$Dir/devices.apk"), '--keep-task') 500
$code = $LASTEXITCODE
$serverLog = Join-Path $root 'logs/system_server.log'
$out += "`n" + (Get-Content $serverLog -Raw -ErrorAction SilentlyContinue)
$out += "`n" + (Get-Content (Join-Path $root 'logs/com.gesher.devices.log') -Raw -ErrorAction SilentlyContinue)
LocationChecks 'Gesher device' $out $code $true
SensorsTestCheck 'Gesher device' $out $code
CameraTestCheck 'Gesher device' $out $code
LegacyCameraCheck 'Gesher device' $out $code
# ACTION_IMAGE_CAPTURE: the device installed Gesher Camera (the PC has a camera: the test
# one); devices.apk's CaptureTestActivity asks it for a thumbnail and for a photo written
# to its provider's EXTRA_OUTPUT (Gesher Camera's auto-capture extra takes them).
$remoteCameraPermission = DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
  'gesher.services.FixturePermissionSetup', '--remote', [string]$cameraUid, 'com.gesher.camera',
  'android.permission.CAMERA') 90 '' @{ GESHER_UID = '2000'; GESHER_BINDER_UID = '2000' }
if ($LASTEXITCODE -ne 0 -or -not $remoteCameraPermission.Contains('FixturePermissionSetup live installed grants verified') -or
    -not $remoteCameraPermission.Contains("FixturePermissionSetup remote UID $cameraUid package com.gesher.camera source ")) {
  throw "Installed camera app permission prerequisite failed: $remoteCameraPermission"
}
Write-Host $remoteCameraPermission
$capOut = DevRun "$Dir/dalvikvm.exe" ($launcherDev + 'launch', (NoDrive "$Dir/devices.apk"), '--activity', '.CaptureTestActivity', '--keep-task') 400
$capCode = $LASTEXITCODE
$capOut += "`n" + (Get-Content $serverLog -Raw -ErrorAction SilentlyContinue)
$capOut += "`n" + (Get-Content (Join-Path $root 'logs/com.gesher.devices.log') -Raw -ErrorAction SilentlyContinue)
$capOut += "`n" + (Get-Content (Join-Path $root 'logs/com.gesher.camera.log') -Raw -ErrorAction SilentlyContinue)
# (Its thumbnail Bitmap reaches the caller across processes: Bitmaps parcel since the
# surfaces track, ADR 0056; 160 pixels wide, as Gesher Camera scales it.)
$thumb = if ($capOut -match 'devices: capture: thumbnail result OK, data (\S+)') { $Matches[1] } else { '?' }
DevCheck "devices: camera (Gesher device): ACTION_IMAGE_CAPTURE resolves to Gesher Camera (installed by the device as the PC has a camera); without EXTRA_OUTPUT it answers RESULT_OK (thumbnail: $thumb), with it it writes a 640x480 JPEG to the caller's provider's content URI" $capOut @(
  @('camera app: com.gesher.camera '),
  @('devices: capture: ACTION_IMAGE_CAPTURE resolves to com.gesher.camera/.CaptureActivity',
    'devices: capture: thumbnail result OK, data 160x120',
    'devices: capture: EXTRA_OUTPUT result OK, the file: ', 'starts FFD8 true, decodes to 640x480',
    'devices: capture: done')) $capCode 'capture'
if (-not $capOut.Contains('devices: capture: done')) {
  Write-Host '--- com.gesher.camera.log'
  Get-Content (Join-Path $root 'logs/com.gesher.camera.log') -ErrorAction SilentlyContinue | Select-Object -Last 80 | Out-Host
}
# The same test camera for an application that really runs in an AppContainer: the
# production protected route (GESHER_SANDBOX=appcontainer-trusted, as 54-web3 and 39-rtl
# start it) on a device of its own (separate ANDROID_DATA and GESHER_LOGS). devices.apk's
# camera reaches the camera through the protected camera broker and must see the rates it
# sees in process (gesher-runtime/gesher#785): CameraTestCheck's "min frame durations" and
# "AE target FPS ranges" lines, and the configured frame duration of the open.
# GESHER_CAMERA_TEST is an explicit test switch: the device's own binderd serves the camera
# in this dev-tree route and reads it from the environment it inherits from this launcher
# (the installed protected runtime's gesher-media-host gets a closed environment and never
# sees it, so this fixture camera cannot be reached there).
if (-not ('GesherDevicesAppContainer' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class GesherDevicesAppContainer {
  [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenProcess(uint a, bool i, uint p);
  [DllImport("kernel32.dll")] static extern uint WaitForSingleObject(IntPtr h, uint ms);
  [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
  [DllImport("kernel32.dll", SetLastError = true)]
  static extern bool GetProcessTimes(IntPtr p, out long created, out long exited, out long kernel, out long user);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool OpenProcessToken(IntPtr p, uint a, out IntPtr t);
  [DllImport("advapi32.dll", SetLastError = true)]
  static extern bool GetTokenInformation(IntPtr t, int c, out uint value, int size, out int written);
  // The live process' actual token: TokenIsAppContainer (class 29). Throws when the
  // process cannot be inspected or is not alive before and after the inspection.
  public static string Inspect(uint pid) {
    IntPtr process = OpenProcess(0x101000, false, pid), token = IntPtr.Zero;
    try {
      if (process == IntPtr.Zero || WaitForSingleObject(process, 0) != 258 || !OpenProcessToken(process, 8, out token))
        throw new InvalidOperationException("Cannot inspect the live process token of pid " + pid);
      long birth, exited, kernel, user;
      if (!GetProcessTimes(process, out birth, out exited, out kernel, out user))
        throw new InvalidOperationException("Cannot pin the birth of pid " + pid);
      uint contained; int written;
      if (!GetTokenInformation(token, 29, out contained, 4, out written) || written != 4)
        throw new InvalidOperationException("Cannot read the AppContainer state of pid " + pid);
      if (WaitForSingleObject(process, 0) != 258)
        throw new InvalidOperationException("pid " + pid + " ended during its token inspection");
      return "pid=" + pid + " birth=" + birth + " appcontainer=" + (contained != 0 ? "1" : "0");
    } finally {
      if (token != IntPtr.Zero) CloseHandle(token);
      if (process != IntPtr.Zero) CloseHandle(process);
    }
  }
}
'@
}

# Starts dalvikvm with $Arguments (the launcher), reads its log until the app's process is reported, inspects that
# live process' token, and waits for the launcher to end. Returns the launcher's output,
# its exit code and the token inspection (or the reason it failed).
function DevProtectedLaunch([string[]] $Arguments, [string] $Package, [int] $Seconds) {
  $exe = (Resolve-Path -LiteralPath "$Dir/dalvikvm.exe" -ErrorAction Stop).Path
  $log = Join-Path $env:RUNNER_TEMP "devices-protected-$([guid]::NewGuid().ToString('N')).log"
  $quoted = ($Arguments | ForEach-Object { if ($_ -match '[\s"]') { '"' + $_ + '"' } else { $_ } }) -join ' '
  $psi = [Diagnostics.ProcessStartInfo]::new('cmd.exe', "/d /s /c `"`"$exe`" $quoted > `"$log`" 2>&1`"")
  $psi.UseShellExecute = $false
  $p = [Diagnostics.Process]::Start($psi)
  $inspection = "the app process of $Package was never reported"
  $inspected = $false
  $deadline = (Get-Date).AddSeconds($Seconds)
  while ((Get-Date) -lt $deadline -and -not $p.HasExited) {
    if (-not $inspected) {
      $text = "$(Get-Content -LiteralPath $log -Raw -ErrorAction SilentlyContinue)"
      $m = [regex]::Match($text, '(?m)^gesher-app: app process for ' + [regex]::Escape($Package) + ': pid (\d+)')
      if ($m.Success) {
        $inspected = $true
        try { $inspection = [GesherDevicesAppContainer]::Inspect([uint32]$m.Groups[1].Value) }
        catch { $inspection = "$_" }
      }
    }
    Start-Sleep -Milliseconds 100
  }
  $timedOut = -not $p.HasExited
  if ($timedOut) { $p.Kill($true); $p.WaitForExit() }
  $code = if ($timedOut) { -1 } else { $p.ExitCode }
  $text = "$(Get-Content -LiteralPath $log -Raw -ErrorAction SilentlyContinue)"
  if ($timedOut) { $text += "`n(timed out after $Seconds s)" }
  return @{ Output = $text; Code = $code; Inspection = $inspection }
}

if ($env:GESHER_CAMERA_TEST -cne '1') { throw 'The protected camera run needs GESHER_CAMERA_TEST=1' }
$null = DevRun "$Dir/dalvikvm.exe" ($launcherDev + 'shutdown') 120
$protectedSaved = @{}
foreach ($name in 'ANDROID_DATA', 'GESHER_LOGS', 'GESHER_SANDBOX', 'GESHER_SHORTCUTS', 'GESHER_DEVICES_STEPS') {
  $protectedSaved[$name] = [Environment]::GetEnvironmentVariable($name)
}
$protectedData = Join-Path $root 'data-devices-protected'
$protectedLogs = Join-Path $root 'logs-devices-protected'
try {
  New-Item -ItemType Directory -Force $protectedData | Out-Null
  $env:GESHER_SANDBOX = 'appcontainer-trusted'
  $env:ANDROID_DATA = NoDrive $protectedData
  $env:GESHER_LOGS = NoDrive $protectedLogs
  $env:GESHER_SHORTCUTS = '0'
  $env:GESHER_DEVICES_STEPS = 'camera'
  # The application's identity in this device's data, as the unprotected device's setup
  # derives it (a standalone package manager before the device starts).
  $protectedSetup = DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
    'gesher.services.FixturePermissionSetup', (NoDrive "$Dir/devices.apk"),
    'android.permission.CAMERA') 90 '' @{ GESHER_UID = '1000'; GESHER_BINDER_UID = '1000'; GESHER_SANDBOX = '' }
  if ($LASTEXITCODE -ne 0 -or -not $protectedSetup.Contains('FixturePermissionSetup persisted grants verified') -or
      $protectedSetup -notmatch 'FixturePermissionSetup UID ([0-9]+) package com\.gesher\.devices') {
    throw "Protected devices identity prerequisite failed: $protectedSetup"
  }
  $protectedUid = [int]$Matches[1]
  if ($protectedUid -lt 10000 -or $protectedUid -gt 19999) { throw 'Protected devices fixture did not receive an ordinary application UID' }
  $installProtected = DevRun "$Dir/dalvikvm.exe" ($launcherDev + 'install', (NoDrive "$Dir/devices.apk")) 300
  if ($LASTEXITCODE -ne 0) { throw "Protected devices installation prerequisite failed: $installProtected" }
  $deviceState = Get-Content -LiteralPath (Join-Path $protectedData 'system/gesher-device') -Raw -ErrorAction SilentlyContinue
  if (-not "$deviceState".Contains('protected_binder=true')) {
    throw "The devices run did not start a protected device: $deviceState"
  }
  # An explicit test-operator decision after the real installation, through the running
  # protected server (the fixture is admitted as the protected operator).
  $protectedPermission = DevRun "$Dir/dalvikvm.exe" ($dvmDev + '-cp', (NoDrive "$Dir/services-tests.dex"),
    'gesher.services.FixturePermissionSetup', '--remote', [string]$protectedUid, 'com.gesher.devices',
    'android.permission.CAMERA') 90 '' @{ GESHER_UID = '2000'; GESHER_BINDER_UID = '2000' }
  if ($LASTEXITCODE -ne 0 -or -not $protectedPermission.Contains('FixturePermissionSetup live installed grants verified') -or
      -not $protectedPermission.Contains("FixturePermissionSetup remote UID $protectedUid package com.gesher.devices source ")) {
    throw "Protected devices permission prerequisite failed: $protectedPermission"
  }
  Write-Host $protectedPermission
  $run = DevProtectedLaunch ($dvmDev + 'com.gesher.app.Launcher' + 'launch' + (NoDrive "$Dir/devices.apk") + '--window') 'com.gesher.devices' 500
  $protectedCode = $run.Code
  $protectedOut = $run.Output
  foreach ($file in 'binderd.log', 'system_server.log', 'com.gesher.devices.log') {
    $protectedOut += "`n" + (Get-Content (Join-Path $protectedLogs $file) -Raw -ErrorAction SilentlyContinue)
  }
  if ($run.Inspection -match 'appcontainer=1') {
    Write-Host "PASS  devices: camera (protected Gesher device): the app process of com.gesher.devices holds an actual AppContainer token ($($run.Inspection))"
  } else {
    Write-Host "FAIL  devices: camera (protected Gesher device): the app process of com.gesher.devices is not shown to hold an AppContainer token ($($run.Inspection))"
    $script:failed++
  }
  CameraTestCheck 'protected Gesher device' $protectedOut $protectedCode
  # The check above skips the backend line when the app's own log is not in the output;
  # here the open's line is required, with the duration the host's capture ran at.
  $durationName = 'devices: camera (protected Gesher device): the broker reports the configured frame duration at open'
  if ($protectedCode -eq 0 -and $protectedOut -match 'camera: opened gesher-test at 640x480 through [^\r\n]*; frame duration 33333334 ns') {
    Write-Host "PASS  $durationName"
  } else {
    Write-Host "FAIL  $durationName (exit $protectedCode; missing the configured duration on the 640x480 open line)"
    $script:failed++
  }
} finally {
  $null = DevRun "$Dir/dalvikvm.exe" ($launcherDev + 'shutdown') 120
  foreach ($entry in $protectedSaved.GetEnumerator()) {
    [Environment]::SetEnvironmentVariable($entry.Key, $entry.Value)
  }
}
Remove-Item Env:GESHER_SENSOR_TEST
Remove-Item Env:GESHER_CAMERA_TEST
$null = DevRun "$Dir/dalvikvm.exe" ($launcherDev + 'shutdown') 120
$overridesAfter = (& git hash-object -- $sourceOverrides).Trim()
if ($LASTEXITCODE -ne 0) { throw 'Cannot hash source overrides after devices track' }
$overridesRawAfter = (Get-FileHash -LiteralPath $sourceOverrides -Algorithm SHA256).Hash
if ($overridesAfter -cne $overridesBefore -or $overridesRawAfter -cne $overridesRawBefore) {
  Write-Host "FAIL  devices: source overrides changed during geocoder/devices canonical=$overridesBefore/$overridesAfter raw=$overridesRawBefore/$overridesRawAfter"
  $script:failed++
} else {
  Write-Host "PASS  devices: source overrides unchanged canonical=$overridesAfter raw=$overridesRawAfter"
}
