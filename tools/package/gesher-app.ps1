# Runs Android apps on the user's Gesher device: binderd, servicemanager and a
# system server that every launch shares, installed packages, and app
# processes the system server starts (docs/services.md, ADR 0026).
#
#   gesher-app my.apk                  install or update my.apk, start its
#                                      launcher activity in a window (the app's
#                                      process draws it) and show the app's
#                                      output until its process ends (closing
#                                      the window finishes the activity)
#   gesher-app my.apk --hidden-window  ... with the window never shown
#   gesher-app my.apk --headless       ... with no window: once the activity is
#                                      idle the launcher closes its task
#                                      ($GESHER_APP_WINDOW=headless: the default)
#   gesher-app my.apk --headless --keep-task  ... and let it run until it finishes
#   gesher-app my.apk --detach         ... and return once the activity has started:
#                                      the app keeps running ($GESHER_LAUNCH_DETACH=1,
#                                      what gesher-launch sets for a Start menu shortcut
#                                      or a double-clicked .apk; --wait: the default)
#   gesher-app my.apk --activity .Other [--ez KEY true|false]...
#   gesher-app install my.apk          install or update the package (and its
#                                      Start menu shortcut, Gesher Apps\<label>)
#   gesher-app install my.apk --desktop-shortcut  ... and a shortcut on the user's
#                                      desktop too (gesher-launch's install confirmation;
#                                      not in portable Gesher or with GESHER_SHORTCUTS=0)
#   gesher-app launch com.example      start an installed package (its shortcut's
#                                      command; `launch my.apk` = `gesher-app my.apk`)
#   gesher-app uninstall com.example   uninstall a package (and its shortcut and
#                                      URL protocols)
#   gesher-app view com.example URL    (an app's URL protocol runs it) ACTION_VIEW of
#                                      URL in the package: an OAuth redirect comes back
#   gesher-app my.apk --proxy 127.0.0.1:8080  ... through that HTTP proxy (this launch)
#   gesher-app proxy [PACKAGE] 127.0.0.1:8080  Gesher's own proxy for every app (or one
#                                      package), over Windows' settings; `direct`: none,
#                                      `windows`: Windows' settings again (docs/network.md)
#   gesher-app windows com.example separate  each task of the app in a window of its own
#                                      (`shared`: one window for the app, the default;
#                                      from its next start; ADR 0088)
#   gesher-app special-access com.example  (the Control Center runs it) the app's special
#                                      access switches; `special-access com.example OP
#                                      allow|deny`: the user's choice for one
#   gesher-app settings-closed TOKEN...  (the Control Center runs it) the app details it
#                                      showed for these Settings requests closed
#   gesher-app accounts [list | remove TYPE NAME]  list saved accounts or remove one
#   gesher-app list                    the installed packages
#   gesher-app status                  the device's processes
#   gesher-app cameras                 list Windows cameras and their frame sizes
#   gesher-app cameras rear CAMERA_ID  record a physically rear-mounted Windows camera
#   gesher-app cameras both CAMERA_ID  use one real camera for front and rear requests
#   gesher-app cameras reset           clear the mounting choice (front cameras)
#   gesher-app shutdown                stop the device
#   gesher-app shutdown-standalone     retire an idle standalone policy owner before an update
#   gesher-app toast-activated         (COM runs it: Gesher's toast activator) a click
#                                      on an app's toast, given to the device (ADR 0051)
#   gesher-app apk-icon my.apk         (the .apk icon handler runs it) draw my.apk's app
#                                      icon for Explorer, without installing it
#   gesher-app apk-info my.apk OUT [SNAPSHOT_DIR]  (run before installing
#                                      an APK opened from Explorer) my.apk's package,
#                                      version, label and icon, and the installed
#                                      version, as key=value lines in the file OUT;
#                                      no device, nothing installed; SNAPSHOT_DIR captures
#                                      the inputs and includes their digest in OUT
#   gesher-app my.apk --single-process the app alone in this process, with
#                                      stand-in services (no device)
#   gesher-app my.apk --system-server  a device of this run only, the app in
#                                      this process attached to it
#
# The first launch starts the device detached (no console window: it outlives
# this console); later launches use it. It stops with `gesher-app shutdown`,
# or after GESHER_IDLE_TIMEOUT seconds (default 600) without an app in use (an
# activity or a foreground service; closed apps' cached processes do not count).
# Installed packages are in %LOCALAPPDATA%\Gesher\data\app, the logs in
# %LOCALAPPDATA%\Gesher\logs (<package>.log has an app's output).
#
# gesher-app.cmd runs this script. Like gesher.ps1, APKs must be on the same
# drive as Gesher (ART's class paths are ':'-separated, so paths go without the
# drive letter) and the runtime's directories are in %LOCALAPPDATA%\Gesher.
param(
  [Parameter(ValueFromRemainingArguments)] [string[]] $Arguments = @()
)
$ErrorActionPreference = 'Stop'
# Ordinary installed operations use the service-owned private realm. The
# desktop-only and explicit standalone supervisor paths remain AppContainer
# isolated and cannot attach to that realm's private files.
$env:GESHER_SANDBOX = 'appcontainer-trusted'
$trustedAppContainer = $true
$scriptRoot = if ($PSScriptRoot) { $PSScriptRoot } elseif ($MyInvocation.MyCommand.Path) { Split-Path -Parent $MyInvocation.MyCommand.Path } else { (Get-Location).Path }
if ($Arguments.Count -gt 0 -and $Arguments -notcontains '--single-process' -and $Arguments -notcontains '--system-server') {
  $privateCommands = @('start','status','list','shutdown','install','uninstall','clear-data','backup','launch',
    'proxy','windows','special-access','device-admin','accounts','settings-closed','settings-shown',
    'spell-checker','mobile-data','app-isolation','view','toast-activated','network-access','sync-shortcuts')
  if ($privateCommands -contains $Arguments[0] -or $Arguments[0] -match '\.(apk|apks|apkm|xapk)$') {
    $native = Join-Path $scriptRoot 'gesher-app.exe'
    if (-not (Test-Path -LiteralPath $native -PathType Leaf)) { throw 'The installed private Gesher launcher is required.' }
    & $native @Arguments
    exit $LASTEXITCODE
  }
}
$script:GesherUiResolver = $null
function Get-GesherText([string] $Key, [object[]] $Values = @()) {
  if ($null -eq $script:GesherUiResolver) {
    . (Join-Path $scriptRoot 'gesher-ui.ps1')
    $script:GesherUiResolver = (Get-Command Get-GesherText -CommandType Function).ScriptBlock
  }
  return (& $script:GesherUiResolver $Key $Values)
}
. (Join-Path $scriptRoot 'gesher-runtime-files.ps1')
$here = $scriptRoot

# When started interactively from Explorer (.apk double-click or Start menu shortcut),
# hide the black console window so only the app UI is shown.
# (gesher-launch, which sets GESHER_LAUNCH_DETACH, starts it with no console window:
# not looked up then, a launch is not delayed by it.)
try {
  if ($env:GESHER_LAUNCH_DETACH -ne '1' -and -not [Console]::IsOutputRedirected -and -not [Console]::IsErrorRedirected) {
    $parentPid = (Get-CimInstance Win32_Process -Filter "ProcessId = $PID").ParentProcessId
    $p = Get-Process -Id $parentPid -ErrorAction SilentlyContinue
    $fromExplorer = ($p -and $p.ProcessName -ieq 'explorer')
    if (-not $fromExplorer -and $p -and $p.ProcessName -ieq 'cmd') {
      $gp = Get-Process -Id (Get-CimInstance Win32_Process -Filter "ProcessId = $($p.Id)").ParentProcessId -ErrorAction SilentlyContinue
      if ($gp -and $gp.ProcessName -ieq 'explorer') { $fromExplorer = $true }
    }
    if ($fromExplorer) {
      Add-Type -Name Win32Console -Namespace Native -MemberDefinition '
        [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
        [DllImport("kernel32.dll")] public static extern IntPtr GetConsoleWindow();
      ' -ErrorAction SilentlyContinue
      $hwnd = [Native.Win32Console]::GetConsoleWindow()
      if ($hwnd -ne [IntPtr]::Zero) { [Native.Win32Console]::ShowWindow($hwnd, 0) }
    }
  }
} catch { }

$root = Set-GesherProfileEnvironment $here
# The optional addon installer records an explicit per-profile choice. An explicit
# environment value (including 0) takes precedence for a single invocation.
$enableMicrogForProfile = -not $env:GESHER_MICROG_SPOOF -and (Test-Path (Join-Path $root 'microg.enabled'))
$commands = 'install', 'uninstall', 'view', 'list', 'status', 'start', 'shutdown', 'shutdown-standalone', 'launch', 'protected-launch', 'toast-activated', 'apk-icon', 'apk-info', 'proxy', 'windows', 'app-isolation', 'special-access', 'accounts', 'device-admin', 'settings-closed', 'settings-shown', 'sync-shortcuts', 'cameras', 'spell-checker', 'mobile-data'
if ($Arguments.Count -eq 0) {
  Write-Host ((Get-GesherText 'usage') + 'gesher-app APK [--window | --hidden-window | --headless [--keep-task]] [--activity CLASS] [--ez KEY true|false]... [--proxy host:port|direct|windows] [--detach | --wait | --single-process | --system-server]')
  Write-Host '       gesher-app launch PACKAGE|APK [options] | install APK [--desktop-shortcut] | uninstall PACKAGE | view PACKAGE URL | accounts [list | remove TYPE NAME] | list | status | start | shutdown | proxy [[PACKAGE] host:port|direct|windows] | windows PACKAGE separate|shared'
  Write-Host '       gesher-app spell-checker list|use COMPONENT|automatic|enable|disable|language ID'
  Write-Host '       gesher-app cameras [rear CAMERA_ID | both CAMERA_ID | reset]'
  Write-Host '       gesher-app protected-launch APK'
  Write-Host '       gesher-app app-isolation PACKAGE [isolated|unisolated]'
  Write-Host '       gesher-app mobile-data [on|off] | mobile-data roaming [on|off]'
  exit 2
}
$command = $Arguments[0]
$rest = @($Arguments | Select-Object -Skip 1)
if ($command -eq 'protected-launch' -and $rest.Count -ne 1) {
  Write-Host ((Get-GesherText 'usage') + 'gesher-app protected-launch APK')
  exit 2
}
if ($command -eq 'shutdown-standalone') {
  if ($rest.Count -ne 0) {
    Write-Host ((Get-GesherText 'usage') + 'gesher-app shutdown-standalone')
    exit 2
  }
  # This maintenance command never creates an owner or starts a VM when the
  # selected desktop profile has no standalone state. Existing records must
  # reach the protected Java operator, including malformed or stale records.
  if (-not (Test-Path -LiteralPath (Join-Path $root 'data/system/gesher-cohost-owner')) -and
      -not (Test-Path -LiteralPath (Join-Path $root 'data/system/gesher-device'))) {
    Write-Host 'gesher-app: no standalone policy owner'
    exit 0
  }
}

if ($command -in 'control-panel', 'settings', 'dashboard', 'gui') {
  & (Join-Path $here 'gesher-control-panel.ps1') @rest
  exit $LASTEXITCODE
}

# Reads the device's state file (Java properties: key=value, '\' escapes).
function DeviceState {
  $file = Join-Path $root 'data\system\gesher-device'
  if (-not (Test-Path $file)) { return $null }
  $state = @{}
  foreach ($line in Get-Content $file) {
    if ($line -match '^\s*[#!]' -or $line -notmatch '=') { continue }
    $k, $v = $line -split '=', 2
    $state[$k.Trim()] = ($v -replace '\\(.)', '$1')
  }
  return $state
}

# Whether the device's process `name` still runs (the same process: pid and start time).
function DeviceProcess($state, [string] $name) {
  $id = [int]$state[$name]
  if ($id -le 0) { return $null }
  $p = Get-Process -Id $id -ErrorAction SilentlyContinue
  if (-not $p) { return $null }
  try {
    if ($state["$name.start"] -and $p.StartTime.ToFileTimeUtc() -ne [long]$state["$name.start"]) { return $null }
  } catch { }
  return $p
}

# `gesher-app shutdown`, without starting a runtime: the system server's
# shutdown event, then whatever is left is ended.
if ($command -eq 'shutdown' -or $command -eq 'app-isolation') {
  $state = DeviceState
  if ($state -and $state['protected_binder'] -eq 'true') {
    $env:GESHER_SANDBOX = 'appcontainer-trusted'
  }
}
if ($command -eq 'shutdown' -and (-not $state -or $state['protected_binder'] -ne 'true')) {
  if (-not $state) { Write-Host ('gesher-app: ' + (Get-GesherText 'no_device')); exit 0 }
  $server = DeviceProcess $state 'system_server'
  if ($server) {
    try {
      $event = [Threading.EventWaitHandle]::OpenExisting($state['shutdown_event'])
      $null = $event.Set()
      $event.Dispose()
    } catch { }
    $null = $server.WaitForExit(30000)
  }
  foreach ($name in 'system_server', 'servicemanager', 'binderd') {
    $p = DeviceProcess $state $name
    if ($p) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }
  }
  Remove-Item (Join-Path $root 'data\system\gesher-device'), (Join-Path $root 'data\system\gesher-device.ready') -ErrorAction SilentlyContinue
  Write-Host ('gesher-app: ' + (Get-GesherText 'device_stopped' @($state['device'])))
  exit 0
}

if ($root.Substring(0, 2) -ne $here.Substring(0, 2)) {
  throw (Get-GesherText 'same_drive' @($root, $here.Substring(0, 2)))
}
$apkFull = $null
if ($commands -notcontains $command) {
  $apkFull = (Resolve-Path $command).Path
} elseif ($rest.Count -gt 0 -and ($command -eq 'install' -or $command -eq 'apk-icon' -or
    $command -eq 'apk-info' -or $command -eq 'protected-launch' -or
    ($command -eq 'launch' -and (Test-Path -LiteralPath $rest[0] -PathType Leaf)))) {
  $apkFull = (Resolve-Path -LiteralPath $rest[0]).Path
  $rest = @($rest | Select-Object -Skip 1)
}
# apk-info's output file (it need not exist yet): a full Windows path, converted below
# as the APK's is.
$apkInfoOut = $null
$apkSnapshot = $null
if ($command -eq 'apk-info') {
  if (-not $apkFull -or $rest.Count -lt 1 -or $rest.Count -gt 2) {
    Write-Host ((Get-GesherText 'usage') + 'gesher-app apk-info APK OUT [SNAPSHOT_DIR]')
    exit 2
  }
  $apkInfoOut = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($rest[0])
  if ($rest.Count -eq 2) { $apkSnapshot = (Resolve-Path -LiteralPath $rest[1]).Path }
  $rest = @()
}
Set-Location -LiteralPath $here
# A Windows path as gesher-base's path model reads it (docs/posix.md): no drive
# on the current drive, /mnt/<drive>/... on another, so ':'-separated lists
# hold no drive colons.
function NoDrive([string] $p) {
  return ConvertTo-GesherAndroidPath -Path $p
}
# The user's own APK path keeps its long form: only Gesher's roots take
# 8.3 short paths, so file names and extensions stay as given (docs/installer.md).
function UserPath([string] $p) {
  return ConvertTo-GesherAndroidPath -Path $p -KeepLongPath
}

# Explorer inspects the snapshot on the desktop before the native launcher
# queries installed versions from the private device. Its ART and property
# bootstrap cannot write to the profile's sealed data directory after migration.
$dataDirectory = 'data'
if ($command -eq 'apk-info') {
  $dataDirectory = 'public-shell/desktop/apk-info-data'
  $env:GESHER_PROPERTY_ROOT = $null
  $env:GESHER_PROPERTY_ROOT_SESSION = $null
}

# ICU's data, the framework's resources and the system properties, where Android
# keeps them; refreshed when a new version of Gesher brings different ones.
foreach ($d in 'system/framework', 'art', $dataDirectory, 'i18n/etc/icu', 'tzdata') {
  $dirPath = Join-Path $root $d
  if (-not [IO.Directory]::Exists($dirPath)) { [void][IO.Directory]::CreateDirectory($dirPath) }
}
$runtimeSync = New-GesherRuntimeSync -InstallDirectory $here -ProfileDirectory $root -Component app
$canFastVerify = ($null -ne $runtimeSync.Generation -and -not $runtimeSync.ForceRefresh)
function Install([string] $from, [string] $to, [switch] $readOnly) {
  if ($canFastVerify) {
    $srcInfo = [IO.FileInfo]::new($from)
    $dstInfo = [IO.FileInfo]::new($to)
    # Published code must also be read-only: a writable copy goes through the sync below.
    if ($srcInfo.Exists -and $dstInfo.Exists -and $srcInfo.Length -eq $dstInfo.Length -and $srcInfo.LastWriteTimeUtc -eq $dstInfo.LastWriteTimeUtc -and (-not $readOnly -or $dstInfo.IsReadOnly)) {
      return
    }
  }
  $parentDir = [IO.Path]::GetDirectoryName($to)
  if ($parentDir -and -not [IO.Directory]::Exists($parentDir)) { [void][IO.Directory]::CreateDirectory($parentDir) }
  Sync-GesherRuntimeFile -Source $from -Destination $to -State $runtimeSync -ReadOnly:$readOnly
}
$icuFiles = [IO.Directory]::GetFiles($here, 'icudt*l.dat')
if ($icuFiles.Count -ne 1) { $data = Get-Item (Join-Path $here 'icudt*l.dat'); $icuSrc = $data.FullName; $icuName = $data.Name }
else { $icuSrc = $icuFiles[0]; $icuName = [IO.Path]::GetFileName($icuSrc) }
Install $icuSrc (Join-Path $root "i18n/etc/icu/$icuName")
Install (Join-Path $here 'framework-res.apk') (Join-Path $root 'system/framework/framework-res.apk')
Install (Join-Path $here 'build.prop') (Join-Path $root 'system/build.prop')
# The shared libraries apps name in <uses-library> (org.apache.http.legacy), and
# their declarations, as /system/framework and /system/etc/permissions.
if ([IO.File]::Exists((Join-Path $here 'org.apache.http.legacy.jar'))) {
  Install (Join-Path $here 'org.apache.http.legacy.jar') (Join-Path $root 'system/framework/org.apache.http.legacy.jar') -ReadOnly
  Install (Join-Path $here 'etc/permissions/org.apache.http.legacy.xml') (Join-Path $root 'system/etc/permissions/org.apache.http.legacy.xml')
}
if ([IO.File]::Exists((Join-Path $here 'com.android.location.provider.jar'))) {
  Install (Join-Path $here 'com.android.location.provider.jar') (Join-Path $root 'system/framework/com.android.location.provider.jar') -ReadOnly
  Install (Join-Path $here 'etc/permissions/com.android.location.provider.xml') (Join-Path $root 'system/etc/permissions/com.android.location.provider.xml')
}
foreach ($library in 'android.test.base', 'android.test.mock', 'android.test.runner') {
  if ([IO.File]::Exists((Join-Path $here "$library.jar"))) {
    Install (Join-Path $here "$library.jar") (Join-Path $root "system/framework/$library.jar") -ReadOnly
    Install (Join-Path $here "etc/permissions/$library.xml") (Join-Path $root "system/etc/permissions/$library.xml")
  }
}
if ([IO.File]::Exists((Join-Path $here 'etc/permissions/privapp-permissions-microg.xml'))) {
  Install (Join-Path $here 'etc/permissions/privapp-permissions-microg.xml') (Join-Path $root 'system/etc/permissions/privapp-permissions-microg.xml')
}
# The system fonts and fonts.xml (docs/fonts.md), as /system/fonts and /system/etc.
if ([IO.File]::Exists((Join-Path $here 'fonts/fonts.xml'))) {
  Install (Join-Path $here 'fonts/fonts.xml') (Join-Path $root 'system/etc/fonts.xml')
  # Windows' own fonts as fallback families, used in place (ADR 0044).
  if ([IO.File]::Exists((Join-Path $here 'fonts/windows-fonts.xml'))) {
    Install (Join-Path $here 'fonts/windows-fonts.xml') (Join-Path $root 'system/etc/windows-fonts.xml')
  }
  foreach ($fontPath in [IO.Directory]::EnumerateFiles((Join-Path $here 'fonts'), '*.ttf')) {
    Install $fontPath (Join-Path $root ("system/fonts/" + [IO.Path]::GetFileName($fontPath)))
  }
}

# Gesher's default sounds (docs/media.md), as /system/media/audio.
$audioRoot = Join-Path $here 'media/audio'
if ([IO.Directory]::Exists($audioRoot)) {
  $mediaPrefixLen = (Join-Path $here 'media').Length + 1
  foreach ($audioPath in [IO.Directory]::EnumerateFiles($audioRoot, '*', [IO.SearchOption]::AllDirectories)) {
    $rel = $audioPath.Substring($mediaPrefixLen)
    Install $audioPath (Join-Path $root "system/media/$rel")
  }
}
Complete-GesherRuntimeSync -State $runtimeSync

$env:ANDROID_ROOT = NoDrive "$root/system"
$env:ANDROID_ART_ROOT = NoDrive "$root/art"
$env:ANDROID_DATA = NoDrive "$root/$dataDirectory"
$env:ANDROID_I18N_ROOT = NoDrive "$root/i18n"
$env:ANDROID_TZDATA_ROOT = NoDrive "$here/tzdata"  # in place (docs/posix.md)

# gesher-app.jar comes after framework.jar: its placeholders for classes
# framework.jar lacks must not shadow real ones.
$jars = 'core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app'
$bcp = ($jars | ForEach-Object { NoDrive "$here/$_.jar" }) -join ':'
# The boot image (docs/boot-image.md) is installed next to the jars, in framework\x86_64.
# The device's own processes (this launcher, the system server it starts) run nterp and
# the boot image's AOT code without the JIT; app processes add the JIT (ADR 0081, 0054).
$dvm = @("-Xbootclasspath:$bcp", "-Ximage:$(NoDrive "$here/framework/boot.art")", '-Xusejit:false')
$dalvikvm = Join-Path $here 'dalvikvm.exe'
# Runs the VM; its exit code ($LASTEXITCODE) is the result. ART writes ordinary
# diagnostics to stderr (always "setting boot class path" at INFO). When that
# stream is redirected - the control panel, a caller's 2>, a host without a
# visible console - Windows PowerShell turns each line into an ErrorRecord,
# which this script's ErrorActionPreference=Stop would make terminating: a
# successful start or install would be reported with ART's first log line.
# A VM that could not be started at all (missing or damaged dalvikvm.exe) sets
# no exit code under Continue, so that case still fails here.
# Pass '-X...:value' options inside an array (@dvm): a literal colon argument
# written directly to this function is split in two by PowerShell's binder.
function Invoke-Dalvikvm {
  $ErrorActionPreference = 'Continue'
  $global:LASTEXITCODE = $null
  & $dalvikvm @args
  if ($null -eq $global:LASTEXITCODE) { throw "gesher-app: could not start $dalvikvm" }
}

# Keep the profile choice local to child processes, so disabling the marker in
# this PowerShell session cannot inherit a previous launcher's automatic opt-in.
$previousMicrogSpoof = $env:GESHER_MICROG_SPOOF
$previousRearCamera = $env:GESHER_CAMERA_REAR_ID
$rearCameraFile = if ($root) { Join-Path $root 'camera-rear' } else { $null }
# The user's NFC reader markings (docs/decisions/0099-nfc-reader-mode-over-pcsc.md):
# "+NAME" / "-NAME" lines, passed as one value with '|' between entries.
$previousNfcReaders = $env:GESHER_NFC_READERS
$nfcReadersFile = if ($root) { Join-Path $root 'nfc-readers' } else { $null }
# The Windows environment is Unicode, but the VM's narrow CRT environment is not.
# Pass the caller-owned diagnostic path through wide argv instead, after the main
# class so it is not inherited with the device's VM options.
$previousLaunchError = $env:GESHER_LAUNCH_ERROR_FILE
$launchErrorArguments = @()
if ($previousLaunchError) { $launchErrorArguments = @('--launch-error-file', $previousLaunchError) }
try {
  Remove-Item Env:GESHER_LAUNCH_ERROR_FILE -ErrorAction SilentlyContinue
  if ($enableMicrogForProfile) { $env:GESHER_MICROG_SPOOF = '1' }
  if (-not $previousRearCamera -and $rearCameraFile) {
    try { $env:GESHER_CAMERA_REAR_ID = ([IO.File]::ReadAllText($rearCameraFile)).Trim() }
    catch [IO.FileNotFoundException], [IO.DirectoryNotFoundException] { }
  }
  if (-not $previousNfcReaders -and $nfcReadersFile) {
    try {
      $markings = ([IO.File]::ReadAllText($nfcReadersFile)) -replace "`r", '' -replace "`n", '|'
      if ($markings.Length -le 4096 -and $markings.Trim('|', ' ')) { $env:GESHER_NFC_READERS = $markings }
    }
    catch [IO.FileNotFoundException], [IO.DirectoryNotFoundException] { }
  }
  if ($command -eq 'cameras') {
    Invoke-Dalvikvm @dvm com.gesher.server.CameraSelection (NoDrive $rearCameraFile) @rest
    $code = $LASTEXITCODE
    if ($code -eq 0 -and $rest.Count -gt 0) {
      $state = DeviceState
      if ($state -and (DeviceProcess $state 'system_server')) {
        Write-Host (Get-GesherText 'camera_selection_restart')
      }
    }
    exit $code
  }
  # The device's commands, and launching through it (com.gesher.app.Launcher).
  if ($commands -contains $command) {
    $launcherArgs = @($command)
    if ($apkFull) { $launcherArgs += UserPath $apkFull }
    if ($apkInfoOut) { $launcherArgs += UserPath $apkInfoOut }
    if ($apkSnapshot) { $launcherArgs += UserPath $apkSnapshot }
    Invoke-Dalvikvm @dvm com.gesher.app.Launcher @launchErrorArguments @launcherArgs @rest
    exit $LASTEXITCODE
  }
  if ($rest -notcontains '--single-process' -and $rest -notcontains '--system-server') {
    Invoke-Dalvikvm @dvm com.gesher.app.Launcher @launchErrorArguments launch (UserPath $apkFull) @rest
    exit $LASTEXITCODE
  }

  $DriverArgs = @($rest | Where-Object { $_ -ne '--single-process' })
  if ($trustedAppContainer) {
    if ($DriverArgs -contains '--system-server') {
      $ScopedArgs = @($DriverArgs | Where-Object { $_ -ne '--system-server' })
      Invoke-Dalvikvm @dvm com.gesher.app.Launcher @launchErrorArguments launch-scoped @ScopedArgs (UserPath $apkFull)
    } else {
      Invoke-Dalvikvm @dvm com.gesher.app.Launcher @launchErrorArguments launch-cohost (UserPath $apkFull) @DriverArgs
    }
    exit $LASTEXITCODE
  }
  # Single process: the app alone, with stand-in services in its own process.
  if ($DriverArgs -notcontains '--system-server') {
    Invoke-Dalvikvm @dvm com.gesher.app.Main @DriverArgs (UserPath $apkFull)
    exit $LASTEXITCODE
  }

  # A device of this run only: binderd, servicemanager and the system server with
  # the APK, then the app in this console's process; the three are stopped when it exits.
  $logs = Join-Path $root 'logs'
  New-Item -ItemType Directory -Force $logs | Out-Null
  # Unique per run, not only per PID: a reused PID must not name an earlier run's device
  # (its binder pipe, property session and /proc/sys/kernel/random/boot_id).
  $env:GESHER_BINDER = "gesher-app-$PID-" + [Convert]::ToString([DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds(), 16)
  $started = @()
  try {
    $started += Start-Process (Join-Path $here 'binderd.exe') -ArgumentList $env:GESHER_BINDER -PassThru -NoNewWindow `
      -RedirectStandardOutput "$logs/run-binderd.out" -RedirectStandardError "$logs/run-binderd.log"
    # A successful protocol connection to this broker must precede ProcessState.
    Invoke-Dalvikvm @dvm com.gesher.server.RuntimeCommands wait-binder $env:GESHER_BINDER $started[0].Id 15000
    if ($LASTEXITCODE -ne 0) { throw ('gesher-app: ' + (Get-GesherText 'binder_failed')) }
    $started += Start-Process (Join-Path $here 'servicemanager.exe') -PassThru -NoNewWindow `
      -RedirectStandardOutput "$logs/run-servicemanager.out" -RedirectStandardError "$logs/run-servicemanager.log"
    $started += Start-Process $dalvikvm -PassThru -NoNewWindow `
      -ArgumentList ($dvm + 'com.gesher.server.SystemServer', (UserPath $apkFull)) `
      -RedirectStandardOutput "$logs/run-system_server.out" -RedirectStandardError "$logs/run-system_server.log"
    # The app process gets no service manager if it starts before servicemanager is the
    # context manager: wait until the system server has registered its services (90 s).
    $server = $started[-1]
    for ($i = 0; $i -lt 900 -and -not $server.HasExited; $i++) {
      $text = "$(Get-Content -Raw "$logs/run-system_server.log" -ErrorAction SilentlyContinue)$(Get-Content -Raw "$logs/run-system_server.out" -ErrorAction SilentlyContinue)"
      if ($text.Contains('with servicemanager')) { break }
      Start-Sleep -Milliseconds 100
    }
    Invoke-Dalvikvm @dvm com.gesher.app.Main @DriverArgs (UserPath $apkFull)
    $code = $LASTEXITCODE
    if ($code -ne 0) { Write-Host ('gesher-app: ' + (Get-GesherText 'server_logs' @($logs))) }
  } finally {
    foreach ($p in $started) {
      if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }
    }
    Remove-Item Env:GESHER_BINDER
  }
  exit $code
} finally {
  $env:GESHER_MICROG_SPOOF = $previousMicrogSpoof
  if ($null -eq $previousRearCamera) { Remove-Item Env:GESHER_CAMERA_REAR_ID -ErrorAction SilentlyContinue }
  else { $env:GESHER_CAMERA_REAR_ID = $previousRearCamera }
  if ($null -eq $previousNfcReaders) { Remove-Item Env:GESHER_NFC_READERS -ErrorAction SilentlyContinue }
  else { $env:GESHER_NFC_READERS = $previousNfcReaders }
  if ($null -eq $previousLaunchError) { Remove-Item Env:GESHER_LAUNCH_ERROR_FILE -ErrorAction SilentlyContinue }
  else { $env:GESHER_LAUNCH_ERROR_FILE = $previousLaunchError }
}
