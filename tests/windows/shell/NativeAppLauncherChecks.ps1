# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The shipped native entrypoint and protected desktop supervisor against an
# explicitly isolated VM stand-in. This observes public APK inspection, runtime
# synchronization, explicit standalone delegation, argv/environment and failure
# propagation. Device commands use authenticated private IPC instead of this VM;
# private_device_launcher_test covers that boundary with an explicit IPC stand-in,
# and the signed/portable/E2E jobs exercise the real installed private service.
# The final APK inspection and helper cases use the installed ART runtime,
# dist/components.apk, public metadata and a denied legacy data directory.
param(
    [Parameter(Mandatory = $true)][string] $AppPath,
    [string] $LauncherPath = '',
    [string] $ScriptPath = ''
)

$ErrorActionPreference = 'Stop'
# Windows PowerShell 5.1 started with -File leaves $PSScriptRoot empty in parameter defaults.
if (-not $ScriptPath) {
    $here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
    $ScriptPath = Join-Path $here '../../../tools/package/gesher-app.ps1'
}
if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) { throw 'gesher-app.exe checks require Windows.' }
$AppPath = (Get-Item -LiteralPath $AppPath).FullName
$script:checks = 0
function Assert-NativeApp([bool] $Condition, [string] $Message) {
    if (-not $Condition) { throw "FAIL: $Message" }
    $script:checks++
}

$work = Join-Path ([IO.Path]::GetTempPath()) ('gesher-native-app-' + [Guid]::NewGuid().ToString('N'))
$install = Join-Path $work 'install'
$profileDir = Join-Path $work 'profile'
New-Item -ItemType Directory -Force $install, $profileDir | Out-Null

# The stand-in VM: one line per argument, then the environment it got.
$standInSource = @'
using System;
using System.IO;
using System.Text;
public static class StandInVm {
    public static int Main(string[] args) {
        var retirementRelease = Environment.GetEnvironmentVariable("GESHER_TEST_RETIREMENT_RELEASE");
        if (!string.IsNullOrEmpty(retirementRelease)) {
            while (!File.Exists(retirementRelease)) System.Threading.Thread.Sleep(25);
            // The accepted command deletes its record before this owned worker
            // exits. Only a retained process handle can prove completion.
            System.Threading.Thread.Sleep(1200);
            return 0;
        }
        var probe = Environment.GetEnvironmentVariable("GESHER_TEST_PROBE");
        var sb = new StringBuilder();
        foreach (var a in args) sb.Append("arg=").Append(a).Append('\n');
        foreach (var name in new[] { "ANDROID_ROOT", "ANDROID_ART_ROOT", "ANDROID_DATA", "ANDROID_I18N_ROOT",
                                     "ANDROID_TZDATA_ROOT", "GESHER_PROFILE", "GESHER_PORTABLE",
                                     "GESHER_LAUNCH_ERROR_FILE", "GESHER_SANDBOX", "GESHER_MICROG_SPOOF",
                                     "GESHER_CAMERA_REAR_ID", "GESHER_PROPERTY_ROOT",
                                     "GESHER_PROPERTY_ROOT_SESSION" }) {
            sb.Append("env:").Append(name).Append('=').Append(Environment.GetEnvironmentVariable(name) ?? "<unset>").Append('\n');
        }
        sb.Append("cwd=").Append(Environment.CurrentDirectory).Append('\n');
        if (!string.IsNullOrEmpty(probe)) File.WriteAllText(probe, sb.ToString(), new UTF8Encoding(false));
        Console.WriteLine("stand-in vm output");
        int code;
        return int.TryParse(Environment.GetEnvironmentVariable("GESHER_TEST_EXIT"), out code) ? code : 0;
    }
}
'@
$standIn = Join-Path $work 'dalvikvm.exe'
Add-Type -TypeDefinition $standInSource -OutputAssembly $standIn -OutputType ConsoleApplication

function New-Installation([string] $Directory) {
    New-Item -ItemType Directory -Force $Directory | Out-Null
    Copy-Item -LiteralPath $AppPath (Join-Path $Directory 'gesher-app.exe') -Force
    Copy-Item -LiteralPath $standIn (Join-Path $Directory 'dalvikvm.exe') -Force
    foreach ($file in 'gesher-app.ps1', 'gesher-runtime-files.ps1', 'gesher-ui.ps1', 'ui-messages.json') {
        Copy-Item -LiteralPath (Join-Path (Split-Path -Parent $ScriptPath) $file) (Join-Path $Directory $file) -Force
    }
    [IO.File]::WriteAllText((Join-Path $Directory 'icudt76l.dat'), 'icu')
    [IO.File]::WriteAllText((Join-Path $Directory 'framework-res.apk'), 'framework-res')
    [IO.File]::WriteAllText((Join-Path $Directory 'build.prop'), "ro.build.version.sdk=36`n")
    [IO.File]::WriteAllText((Join-Path $Directory 'gesher-version.ini'), "[Gesher]`r`nVersion=1.2.3`r`n")
}
New-Installation $install

$saved = @{}
foreach ($name in 'GESHER_PROFILE', 'GESHER_PORTABLE', 'GESHER_LAUNCH_ERROR_FILE', 'GESHER_TEST_PROBE',
                  'GESHER_TEST_EXIT', 'GESHER_SANDBOX', 'GESHER_MICROG_SPOOF', 'GESHER_CAMERA_REAR_ID',
                  'GESHER_PROPERTY_ROOT', 'GESHER_PROPERTY_ROOT_SESSION', 'GESHER_PROPERTY_SESSION', 'GESHER_BINDER') {
    $saved[$name] = [Environment]::GetEnvironmentVariable($name)
}
$probe = Join-Path $work 'probe.txt'

function Invoke-NativeApp([string] $Exe, [string[]] $Arguments, [int] $Exit = 0) {
    Remove-Item -LiteralPath $probe -ErrorAction SilentlyContinue
    $env:GESHER_TEST_PROBE = $probe
    $env:GESHER_TEST_EXIT = "$Exit"
    $psi = [Diagnostics.ProcessStartInfo]::new($Exe)
    $psi.Arguments = (($Arguments | ForEach-Object { if ($_ -match '[\s"]' -or $_ -eq '') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ } }) -join ' ')
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.WorkingDirectory = $work
    $p = [Diagnostics.Process]::Start($psi)
    $err = $p.StandardError.ReadToEndAsync()
    $out = $p.StandardOutput.ReadToEndAsync()
    if (-not $p.WaitForExit(60000)) {
        # Keep the owned native launcher alive until taskkill has also found its
        # ART child; killing only the parent would leave that child running.
        & "$env:SystemRoot\System32\taskkill.exe" /PID $p.Id /T /F | Out-Null
        throw "$Exe $($psi.Arguments) did not exit within 60 s"
    }
    $p.WaitForExit()
    $lines = if (Test-Path -LiteralPath $probe) { @([IO.File]::ReadAllLines($probe)) } else { @() }
    [pscustomobject]@{
        Code = $p.ExitCode
        Output = $out.Result + $err.Result
        Args = @($lines | Where-Object { $_.StartsWith('arg=') } | ForEach-Object { $_.Substring(4) })
        Env = $lines | Where-Object { $_.StartsWith('env:') } | ForEach-Object -Begin { $h = @{} } -Process {
            $k, $v = $_.Substring(4) -split '=', 2; $h[$k] = $v } -End { $h }
    }
}

function Get-MainClassArguments($Result) {
    $index = [Array]::IndexOf([string[]] $Result.Args, ($Result.Args | Where-Object { $_ -like 'com.gesher.*' } | Select-Object -First 1))
    if ($index -lt 0) { return @() }
    return @($Result.Args | Select-Object -Skip $index)
}

try {
    $env:GESHER_PROFILE = $profileDir
    Remove-Item Env:GESHER_PORTABLE, Env:GESHER_LAUNCH_ERROR_FILE, Env:GESHER_MICROG_SPOOF, Env:GESHER_CAMERA_REAR_ID -ErrorAction SilentlyContinue
    $env:GESHER_SANDBOX = '1'
    $exe = Join-Path $install 'gesher-app.exe'
    $drive = $install.Substring(0, 2)
    $noDrive = { param([string] $p) $p.Substring(2).Replace('\', '/') }

    # Only public operations reach this desktop VM. Never direct a synthetic
    # private command at the real machine's service from this isolated fixture.
    $ast = [Management.Automation.Language.Parser]::ParseFile((Resolve-Path $ScriptPath), [ref]$null, [ref]$null)
    $assignment = $ast.Find({ param($n) $n -is [Management.Automation.Language.AssignmentStatementAst] -and
        $n.Left.Extent.Text -eq '$commands' }, $true)
    Assert-NativeApp ($null -ne $assignment) 'gesher-app.ps1 assigns $commands'
    $commands = @($assignment.Right.FindAll({ param($n) $n -is [Management.Automation.Language.StringConstantExpressionAst] }, $true) | ForEach-Object { $_.Value })
    Assert-NativeApp ($commands.Count -ge 20) "gesher-app.ps1's command list was read ($($commands.Count))"
    $privateAssignment = $ast.Find({ param($n) $n -is [Management.Automation.Language.AssignmentStatementAst] -and
        $n.Left.Extent.Text -eq '$privateCommands' }, $true)
    Assert-NativeApp ($null -ne $privateAssignment) 'the shipped private command boundary is explicit'
    $privateCommands = @($privateAssignment.Right.FindAll({ param($n) $n -is [Management.Automation.Language.StringConstantExpressionAst] }, $true) | ForEach-Object { $_.Value })
    $apk = Join-Path $work 'app one.apk'
    [IO.File]::WriteAllText($apk, 'apk')
    foreach ($command in $commands) {
        if ($command -in 'cameras', 'apk-info', 'shutdown-standalone' -or $privateCommands -contains $command) { continue }
        $arguments = if ($command -in 'install', 'apk-icon', 'protected-launch') { @($command, $apk) } else { @($command, 'com.example', 'x y') }
        $r = Invoke-NativeApp $exe $arguments
        $main = Get-MainClassArguments $r
        Assert-NativeApp ($r.Code -eq 0) "gesher-app.exe $command exits 0: $($r.Code) $($r.Output)"
        Assert-NativeApp ($main.Count -ge 2 -and $main[0] -eq 'com.gesher.app.Launcher' -and $main[1] -eq $command) "gesher-app.exe $command runs com.gesher.app.Launcher $command (got: $($main -join ' | '))"
        if ($command -in 'install', 'apk-icon', 'protected-launch') {
            Assert-NativeApp ($main[2] -eq (& $noDrive $apk).Replace('\', '/')) "$command passes the APK's long path without its drive: $($main[2])"
        } else {
            Assert-NativeApp ((@($main | Select-Object -Skip 2) -join '|') -eq 'com.example|x y') "$command passes its arguments unchanged: $($main -join ' | ')"
        }
    }

    # The real protected script supervises explicit candidate launches. The VM
    # boundary records arguments only; this does not claim an actual lowbox launch.
    $sandboxBefore = $env:GESHER_SANDBOX
    $env:GESHER_SANDBOX = 'appcontainer-trusted'
    foreach ($route in @(@(@($apk, '--single-process'), 'launch-cohost'),
                         @(@($apk, '--system-server'), 'launch-scoped'))) {
        $r = Invoke-NativeApp $exe $route[0]
        $main = Get-MainClassArguments $r
        Assert-NativeApp ($r.Code -eq 0 -and $main[0] -eq 'com.gesher.app.Launcher' -and $main[1] -eq $route[1]) "protected native route reaches supervisor $($route[1]): $($r.Output)"
        Assert-NativeApp ($r.Env['GESHER_SANDBOX'] -eq 'appcontainer-trusted') 'explicit protected policy survives native entry'
    }
    $r = Invoke-NativeApp $exe @('apk-icon', $apk) 17
    Assert-NativeApp ($r.Code -eq 17) 'protected supervisor preserves VM failure code'
    $supervisor = Join-Path $install 'gesher-app.ps1'
    Move-Item -LiteralPath $supervisor -Destination "$supervisor.saved"
    try {
        $r = Invoke-NativeApp $exe @('apk-icon', $apk)
        Assert-NativeApp ($r.Code -ne 0 -and $r.Args.Count -eq 0) 'missing protected supervisor fails without an ordinary VM launch'
    } finally { Move-Item -LiteralPath "$supervisor.saved" -Destination $supervisor }
    Remove-Item Env:GESHER_SANDBOX
    $device = Join-Path $profileDir 'data/system/gesher-device'
    New-Item -ItemType Directory -Force (Split-Path -Parent $device) | Out-Null
    [IO.File]::WriteAllText($device, "protected_binder=true`n")
    try {
        foreach ($command in 'apk-icon') {
            $r = Invoke-NativeApp $exe @($command, $apk)
            $main = Get-MainClassArguments $r
            Assert-NativeApp ($r.Code -eq 0 -and $main[1] -eq $command -and $r.Env['GESHER_SANDBOX'] -eq 'appcontainer-trusted') "existing protected device routes $command through supervisor"
        }
    } finally { Remove-Item -LiteralPath $device }
    $owner = Join-Path $profileDir 'data/system/gesher-cohost-owner'
    $r = Invoke-NativeApp $exe @('shutdown-standalone') 17
    Assert-NativeApp ($r.Code -eq 0 -and $r.Args.Count -eq 0 -and -not (Test-Path -LiteralPath $owner)) 'standalone shutdown without state starts no VM or owner'
    $r = Invoke-NativeApp $exe @('shutdown-standalone', 'unexpected')
    Assert-NativeApp ($r.Code -eq 2 -and $r.Args.Count -eq 0) 'standalone shutdown rejects extra arguments before starting a VM'
    [IO.File]::WriteAllText($owner, "protected_binder=true`n")
    try {
        $r = Invoke-NativeApp $exe @('apk-icon', $apk)
        Assert-NativeApp ($r.Code -eq 0 -and $r.Env['GESHER_SANDBOX'] -eq 'appcontainer-trusted') 'parked cohost owner retains protected policy without a device record'
        foreach ($code in 0, 17, 2) {
            $r = Invoke-NativeApp $exe @('shutdown-standalone') $code
            $main = Get-MainClassArguments $r
            Assert-NativeApp (($main -join '|') -eq 'com.gesher.app.Launcher|shutdown-standalone' -and
                $r.Env['GESHER_SANDBOX'] -eq 'appcontainer-trusted') 'standalone shutdown reaches only the protected Java operator'
            Assert-NativeApp ($r.Code -eq $code -and (Test-Path -LiteralPath $owner)) "standalone shutdown preserves success/busy/unsupported status $code and leaves record ownership to Java"
        }
    } finally { Remove-Item -LiteralPath $owner }
    # The candidate Setup observer must also work with an older installed
    # launcher. Execute the actual production script under Windows PowerShell
    # 5.1 against real process generations; the command stub only records or
    # refuses the request, and never terminates any process.
    $observer = Join-Path (Split-Path -Parent $ScriptPath) 'gesher-standalone-retirement.ps1'
    $windowsPowerShell = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    $observerProfile = Join-Path $work 'observer-profile'
    $observerRecord = Join-Path $observerProfile 'data/system/gesher-cohost-owner'
    New-Item -ItemType Directory -Force (Split-Path -Parent $observerRecord) | Out-Null
    $observerLauncher = Join-Path $work 'previous-launcher.cmd'
    $observerInvoked = Join-Path $work 'standalone-command.txt'
    [IO.File]::WriteAllText($observerLauncher, "@echo off`r`necho %* > `"$observerInvoked`"`r`nexit /b 17`r`n")
    $observerArguments = @('-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-File', $observer,
        '-ProfileDirectory', $observerProfile, '-LauncherPath', $observerLauncher)
    $r = Invoke-NativeApp $windowsPowerShell $observerArguments
    Assert-NativeApp ($r.Code -eq 0 -and -not (Test-Path -LiteralPath $observerInvoked)) 'Setup observer accepts absent state without invoking an older launcher'
    [IO.File]::WriteAllText($observerRecord, "system_server=$PID`n")
    $r = Invoke-NativeApp $windowsPowerShell $observerArguments
    Assert-NativeApp ($r.Code -ne 0 -and -not (Test-Path -LiteralPath $observerInvoked)) 'Setup observer refuses malformed state without a mandatory birth'
    $self = [Diagnostics.Process]::GetCurrentProcess()
    try { $selfBirth = $self.StartTime.ToFileTimeUtc() }
    finally { $self.Dispose() }
    $staleRecord = ('system_server', 'servicemanager', 'binderd' | ForEach-Object { "$_=$PID`n$_.start=$($selfBirth + 1)`n" }) -join ''
    [IO.File]::WriteAllText($observerRecord, $staleRecord)
    $r = Invoke-NativeApp $windowsPowerShell $observerArguments
    Assert-NativeApp ($r.Code -eq 0 -and -not (Test-Path -LiteralPath $observerInvoked) -and
        [IO.File]::ReadAllText($observerRecord) -ceq $staleRecord) 'Setup observer recognizes a different process generation and leaves stale records untouched'
    $liveRecord = ('system_server', 'servicemanager', 'binderd' | ForEach-Object { "$_=$PID`n$_.start=$selfBirth`n" }) -join ''
    [IO.File]::WriteAllText($observerRecord, $liveRecord)
    $r = Invoke-NativeApp $windowsPowerShell $observerArguments
    Assert-NativeApp ($r.Code -eq 17 -and [IO.File]::ReadAllText($observerInvoked).Trim() -eq 'shutdown-standalone') 'Setup observer invokes the installed command for a live generation and preserves its refusal'
    Assert-NativeApp ([IO.File]::ReadAllText($observerRecord) -ceq $liveRecord) 'a refused retirement leaves the live state record intact'
    $release = Join-Path $work 'standalone-worker-release'
    $childInfo = [Diagnostics.ProcessStartInfo]::new($standIn)
    $childInfo.UseShellExecute = $false
    $childInfo.EnvironmentVariables['GESHER_TEST_RETIREMENT_RELEASE'] = $release
    $child = [Diagnostics.Process]::Start($childInfo)
    try {
        $childBirth = $child.StartTime.ToFileTimeUtc()
        $childRecord = ('system_server', 'servicemanager', 'binderd' | ForEach-Object { "$_=$($child.Id)`n$_.start=$childBirth`n" }) -join ''
        [IO.File]::WriteAllText($observerRecord, $childRecord)
        [IO.File]::WriteAllText($observerLauncher, "@echo off`r`necho %* > `"$observerInvoked`"`r`necho release > `"$release`"`r`ndel /q `"$observerRecord`"`r`nexit /b 0`r`n")
        $r = Invoke-NativeApp $windowsPowerShell $observerArguments
        Assert-NativeApp ($r.Code -eq 0 -and $child.WaitForExit(0) -and -not (Test-Path -LiteralPath $observerRecord)) 'Setup observer waits its original process handles after the accepted command removes the state record'
        Assert-NativeApp ($r.Output -match 'confirmed exit pid=') 'Setup observer reports actual retained-process completion'
    } finally {
        if (-not $child.HasExited) { $child.Kill(); [void]$child.WaitForExit(5000) }
        $child.Dispose()
    }
    [IO.File]::WriteAllText($device, '')
    try {
        $r = Invoke-NativeApp $exe @('apk-icon', $apk)
        Assert-NativeApp ($r.Code -eq 0 -and $r.Env['GESHER_SANDBOX'] -eq 'appcontainer-trusted') 'ambiguous empty device record cannot downgrade the requested route'
    } finally { Remove-Item -LiteralPath $device }
    [Environment]::SetEnvironmentVariable('GESHER_SANDBOX', $sandboxBefore)

    # The VM's options, environment and the profile's runtime files.
    $r = Invoke-NativeApp $exe @('apk-icon', $apk)
    $bcp = (('core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app') | ForEach-Object { & $noDrive (Join-Path $install "$_.jar") }) -join ':'
    Assert-NativeApp ($r.Args[0] -eq "-Xbootclasspath:$bcp") "boot class path: $($r.Args[0])"
    Assert-NativeApp ($r.Args[1] -eq "-Ximage:$(& $noDrive (Join-Path $install 'framework\boot.art'))") "boot image: $($r.Args[1])"
    Assert-NativeApp ($r.Args[2] -eq '-Xusejit:false') "JIT option: $($r.Args[2])"
    foreach ($pair in @(@('ANDROID_ROOT', 'system'), @('ANDROID_ART_ROOT', 'art'), @('ANDROID_DATA', 'data'), @('ANDROID_I18N_ROOT', 'i18n'))) {
        $expected = & $noDrive (Join-Path $profileDir $pair[1])
        Assert-NativeApp ($r.Env[$pair[0]] -eq $expected) "$($pair[0]) is $expected without a drive: $($r.Env[$pair[0]])"
    }
    Assert-NativeApp ($r.Env['ANDROID_TZDATA_ROOT'] -eq (& $noDrive (Join-Path $install 'tzdata'))) "ANDROID_TZDATA_ROOT: $($r.Env['ANDROID_TZDATA_ROOT'])"
    Assert-NativeApp ($r.Env['GESHER_PROFILE'] -eq $profileDir) "GESHER_PROFILE: $($r.Env['GESHER_PROFILE'])"
    Assert-NativeApp ($r.Env['GESHER_PORTABLE'] -eq '0') "GESHER_PORTABLE in an ordinary installation: $($r.Env['GESHER_PORTABLE'])"
    Assert-NativeApp ($r.Env['GESHER_SANDBOX'] -eq 'appcontainer-trusted') "the desktop supervisor retains AppContainer policy: $($r.Env['GESHER_SANDBOX'])"
    Assert-NativeApp ($r.Env['GESHER_LAUNCH_ERROR_FILE'] -eq '<unset>') 'no launch error file when none was given'
    foreach ($file in 'system\framework\framework-res.apk', 'system\build.prop', 'i18n\etc\icu\icudt76l.dat') {
        Assert-NativeApp (Test-Path -LiteralPath (Join-Path $profileDir $file) -PathType Leaf) "the runtime file $file reached the profile"
    }
    $stamp = [IO.File]::ReadAllText((Join-Path $profileDir 'system\.gesher-runtime-app.version'))
    Assert-NativeApp ($stamp -eq ([IO.Path]::GetFullPath($install) + "`n1.2.3")) "the runtime version stamp: $stamp"

    # This stand-in observes the native helper's environment and early failure;
    # the installed ART case below separately proves actual Java bootstrap.
    $helperData = Join-Path $profileDir 'public-shell\desktop\helper-data'
    $env:GESHER_PROPERTY_ROOT = Join-Path $work 'inherited property root'
    $env:GESHER_PROPERTY_ROOT_SESSION = 'single-native-helper-contract'
    try {
        $helperArgs = @('public-shell-helper', 'report-installed', (Join-Path $work 'public report.txt'),
            (Join-Path $profileDir 'public-shell'), (Join-Path $work 'public receipt.properties'))
        $r = Invoke-NativeApp $exe $helperArgs
        $main = Get-MainClassArguments $r
        Assert-NativeApp ($r.Code -eq 0 -and $main[0] -eq 'com.gesher.app.shell.PublicAppShell' -and
            $main[1] -eq 'report-installed') 'the desktop helper reaches PublicAppShell'
        Assert-NativeApp ($r.Env['ANDROID_DATA'] -eq (& $noDrive $helperData) -and
            (Test-Path -LiteralPath $helperData -PathType Container)) 'the helper creates and uses public desktop runtime data'
        Assert-NativeApp ($r.Env['GESHER_PROPERTY_ROOT'] -eq '<unset>' -and
            $r.Env['GESHER_PROPERTY_ROOT_SESSION'] -eq '<unset>') 'the helper clears both inherited property-root bindings'
        Assert-NativeApp ($r.Env['GESHER_SANDBOX'] -eq '<unset>') 'the helper keeps the desktop identity route'
        $r = Invoke-NativeApp $exe @('apk-icon', $apk)
        Assert-NativeApp ($r.Env['ANDROID_DATA'] -eq (& $noDrive (Join-Path $profileDir 'data')) -and
            $r.Env['GESHER_PROPERTY_ROOT'] -eq $env:GESHER_PROPERTY_ROOT -and
            $r.Env['GESHER_PROPERTY_ROOT_SESSION'] -eq $env:GESHER_PROPERTY_ROOT_SESSION) 'ordinary entry retains its data and inherited property bindings'
        Remove-Item -LiteralPath $helperData
        [IO.File]::WriteAllText($helperData, 'not a directory')
        $r = Invoke-NativeApp $exe $helperArgs
        Assert-NativeApp ($r.Code -ne 0 -and $r.Args.Count -eq 0 -and
            $r.Output.Contains('cannot create public shell runtime directory')) 'an unusable helper-data path fails before starting the VM'
    } finally {
        Remove-Item -LiteralPath $helperData -Force -ErrorAction SilentlyContinue
        foreach ($name in 'GESHER_PROPERTY_ROOT', 'GESHER_PROPERTY_ROOT_SESSION') {
            [Environment]::SetEnvironmentVariable($name, $saved[$name])
        }
    }

    # A changed runtime file with the same size and stamp is refreshed after an upgrade.
    [IO.File]::WriteAllText((Join-Path $install 'build.prop'), "ro.build.version.sdk=37`n")
    (Get-Item (Join-Path $install 'build.prop')).LastWriteTimeUtc = (Get-Item (Join-Path $profileDir 'system\build.prop')).LastWriteTimeUtc
    [IO.File]::WriteAllText((Join-Path $install 'gesher-version.ini'), "[Gesher]`r`nVersion=1.2.4`r`n")
    $r = Invoke-NativeApp $exe @('apk-icon', $apk)
    Assert-NativeApp ([IO.File]::ReadAllText((Join-Path $profileDir 'system\build.prop')) -eq "ro.build.version.sdk=37`n") 'an upgrade refreshes an equal-size runtime file'

    # Optional shared library JARs are synced read-only (ART enforces this for API 34+), while their XMLs stay writable.
    $srcJar = Join-Path $install 'org.apache.http.legacy.jar'
    $srcXml = Join-Path $install 'etc\permissions\org.apache.http.legacy.xml'
    $dstJar = Join-Path $profileDir 'system\framework\org.apache.http.legacy.jar'
    $dstXml = Join-Path $profileDir 'system\etc\permissions\org.apache.http.legacy.xml'
    New-Item -ItemType Directory -Force (Split-Path -Parent $srcXml) | Out-Null
    [IO.File]::WriteAllText($srcJar, 'jar-v1')
    [IO.File]::WriteAllText($srcXml, '<permissions/>')
    $r = Invoke-NativeApp $exe @('apk-icon', $apk)
    Assert-NativeApp ($r.Code -eq 0) "fresh sync of optional library exits 0: $($r.Code) $($r.Output)"
    Assert-NativeApp (Test-Path -LiteralPath $dstJar -PathType Leaf) 'optional library jar reached profile'
    Assert-NativeApp (Test-Path -LiteralPath $dstXml -PathType Leaf) 'optional library xml reached profile'
    Assert-NativeApp ((Get-Item -LiteralPath $dstJar).IsReadOnly) 'freshly synced optional library jar is ReadOnly'
    Assert-NativeApp (-not (Get-Item -LiteralPath $dstXml).IsReadOnly) 'freshly synced optional library xml is not ReadOnly'

    # Repairing an existing writable JAR (matching size, mtime, and generation stamp) marks it ReadOnly.
    (Get-Item -LiteralPath $dstJar).IsReadOnly = $false
    $r = Invoke-NativeApp $exe @('apk-icon', $apk)
    Assert-NativeApp ($r.Code -eq 0) "repairing writable optional library exits 0: $($r.Code) $($r.Output)"
    Assert-NativeApp ((Get-Item -LiteralPath $dstJar).IsReadOnly) 'existing writable optional library jar is marked ReadOnly'

    # Overwriting an existing ReadOnly JAR when content changes succeeds and preserves ReadOnly.
    [IO.File]::WriteAllText($srcJar, 'jar-v2-longer')
    $r = Invoke-NativeApp $exe @('apk-icon', $apk)
    Assert-NativeApp ($r.Code -eq 0) "overwriting ReadOnly optional library exits 0: $($r.Code) $($r.Output)"
    Assert-NativeApp ([IO.File]::ReadAllText($dstJar) -eq 'jar-v2-longer') 'changed optional library jar content was copied over ReadOnly destination'
    Assert-NativeApp ((Get-Item -LiteralPath $dstJar).IsReadOnly) 'overwritten optional library jar preserves ReadOnly'

    # Repairing mtime on an existing ReadOnly JAR with identical bytes updates mtime and preserves ReadOnly.
    $targetMtime = (Get-Item -LiteralPath $srcJar).LastWriteTimeUtc.AddMinutes(-5)
    (Get-Item -LiteralPath $srcJar).LastWriteTimeUtc = $targetMtime
    $r = Invoke-NativeApp $exe @('apk-icon', $apk)
    Assert-NativeApp ($r.Code -eq 0) "repairing mtime on ReadOnly optional library exits 0: $($r.Code) $($r.Output)"
    Assert-NativeApp ((Get-Item -LiteralPath $dstJar).LastWriteTimeUtc -eq $targetMtime) 'mtime was updated on ReadOnly optional library jar'
    Assert-NativeApp ((Get-Item -LiteralPath $dstJar).IsReadOnly) 'mtime-repaired optional library jar preserves ReadOnly'

    # A copy that fails because a running app holds the old JAR leaves it ReadOnly, and the next launch refreshes it.
    [IO.File]::WriteAllText($srcJar, 'jar-v3-held-by-a-reader')
    $holder = [IO.File]::Open($dstJar, 'Open', 'Read', 'Read')
    try {
        $r = Invoke-NativeApp $exe @('apk-icon', $apk)
        # PowerShell formats long exception paths over multiple console lines.
        # Preserve the copy-failure, owned file and no-VM conditions across wrapping.
        $failureText = $r.Output -replace '\s+', ''
        Assert-NativeApp ($r.Code -ne 0 -and $r.Args.Count -eq 0 -and
            $failureText.Contains('org.apache.http.legacy.jar') -and $failureText.Contains('System.IO.IOException')) "a held optional library jar fails synchronization before the VM starts: $($r.Code) $($r.Output)"
        Assert-NativeApp ((Get-Item -LiteralPath $dstJar).IsReadOnly) 'a failed copy leaves the held optional library jar ReadOnly'
    } finally { $holder.Dispose() }
    $r = Invoke-NativeApp $exe @('apk-icon', $apk)
    Assert-NativeApp ($r.Code -eq 0 -and [IO.File]::ReadAllText($dstJar) -eq 'jar-v3-held-by-a-reader') "the released optional library jar is refreshed: $($r.Code) $($r.Output)"
    Assert-NativeApp ((Get-Item -LiteralPath $dstJar).IsReadOnly) 'the refreshed optional library jar is ReadOnly'

    # The caller's launch error file goes to the Launcher as an argument, not the environment.
    $env:GESHER_LAUNCH_ERROR_FILE = Join-Path $work 'launch error.txt'
    $r = Invoke-NativeApp $exe @('apk-icon', $apk)
    Remove-Item Env:GESHER_LAUNCH_ERROR_FILE
    $main = Get-MainClassArguments $r
    Assert-NativeApp (($main -join '|') -eq "com.gesher.app.Launcher|--launch-error-file|$(Join-Path $work 'launch error.txt')|apk-icon|$((& $noDrive $apk))") "public APK inspection with a launch error file: $($main -join ' | ')"
    Assert-NativeApp ($r.Env['GESHER_LAUNCH_ERROR_FILE'] -eq '<unset>') "the VM does not inherit GESHER_LAUNCH_ERROR_FILE: $($r.Env['GESHER_LAUNCH_ERROR_FILE'])"

    # Exit codes and output pass through.
    $r = Invoke-NativeApp $exe @('apk-icon', $apk) 7
    Assert-NativeApp ($r.Code -eq 7) "the VM's exit code passes through: $($r.Code)"
    Assert-NativeApp ($r.Output.Contains('stand-in vm output')) "the VM's output passes through: $($r.Output)"

    # Explicit --single-process retains the protected cohost supervisor and original case-insensitive flag.
    $r = Invoke-NativeApp $exe @($apk, '--Single-Process', '--headless')
    $main = Get-MainClassArguments $r
    Assert-NativeApp (($main -join '|') -eq "com.gesher.app.Launcher|launch-cohost|$((& $noDrive $apk))|--headless") "--single-process: $($main -join ' | ')"

    # cameras: the selection with the profile's mounting file, and its recorded choice.
    [IO.File]::WriteAllText((Join-Path $profileDir 'camera-rear'), ([char]0xFEFF) + "cam-1`r`n", [Text.UTF8Encoding]::new($true))
    $r = Invoke-NativeApp $exe @('cameras')
    $main = Get-MainClassArguments $r
    Assert-NativeApp (($main -join '|') -eq "com.gesher.server.CameraSelection|$(& $noDrive (Join-Path $profileDir 'camera-rear'))") "cameras: $($main -join ' | ')"
    Assert-NativeApp ($r.Env['GESHER_CAMERA_REAR_ID'] -eq 'cam-1') "the recorded rear camera: $($r.Env['GESHER_CAMERA_REAR_ID'])"
    Remove-Item -LiteralPath (Join-Path $profileDir 'camera-rear')

    # apk-info: APK, output file and snapshot directory.
    $snapshot = Join-Path $work 'snapshot'
    New-Item -ItemType Directory -Force $snapshot | Out-Null
    $inspectionData = Join-Path $profileDir 'public-shell\desktop\apk-info-data'
    $env:GESHER_PROPERTY_ROOT = Join-Path $work 'inherited property root'
    $env:GESHER_PROPERTY_ROOT_SESSION = 'single-native-inspection-contract'
    try {
        $r = Invoke-NativeApp $exe @('apk-info', $apk, (Join-Path $work 'info.txt'), $snapshot)
        Assert-NativeApp ($r.Env['ANDROID_DATA'] -eq (& $noDrive $inspectionData) -and
            (Test-Path -LiteralPath $inspectionData -PathType Container)) 'apk-info creates its desktop runtime directory'
        Assert-NativeApp ($r.Env['GESHER_PROPERTY_ROOT'] -eq '<unset>' -and
            $r.Env['GESHER_PROPERTY_ROOT_SESSION'] -eq '<unset>' -and
            $r.Env['GESHER_SANDBOX'] -eq 'appcontainer-trusted') 'apk-info clears inherited property roots and preserves sandbox policy'
        Remove-Item -LiteralPath $inspectionData
        [IO.File]::WriteAllText($inspectionData, 'not a directory')
        $blocked = Invoke-NativeApp $exe @('apk-info', $apk, (Join-Path $work 'info.txt'))
        Assert-NativeApp ($blocked.Code -ne 0 -and $blocked.Args.Count -eq 0) 'apk-info fails before VM startup if desktop data is unavailable'
    } finally {
        Remove-Item -LiteralPath $inspectionData -Force -ErrorAction SilentlyContinue
        foreach ($name in 'GESHER_PROPERTY_ROOT', 'GESHER_PROPERTY_ROOT_SESSION') {
            [Environment]::SetEnvironmentVariable($name, $saved[$name])
        }
    }
    $main = Get-MainClassArguments $r
    Assert-NativeApp (($main -join '|') -eq "com.gesher.app.Launcher|apk-info|$(& $noDrive $apk)|$(& $noDrive (Join-Path $work 'info.txt'))|$(& $noDrive $snapshot)") "apk-info: $($main -join ' | ')"
    Assert-NativeApp ($r.Code -ne 0) 'a VM stand-in which produces no inspected report cannot claim successful private package metadata'
    $r = Invoke-NativeApp $exe @('apk-info', $apk)
    Assert-NativeApp ($r.Code -eq 2) "apk-info without OUT is a usage error: $($r.Code)"

    # A scoped device is now created by the protected Java supervisor. A VM
    # stand-in can attest delegation/exit only, not its processes or log files.
    $r = Invoke-NativeApp $exe @($apk, '--system-server')
    $main = Get-MainClassArguments $r
    Assert-NativeApp ($r.Code -eq 0) "--system-server preserves supervisor success: $($r.Code) $($r.Output)"
    Assert-NativeApp (($main -join '|') -eq "com.gesher.app.Launcher|launch-scoped|$((& $noDrive $apk))") "--system-server delegates the actual APK to its protected supervisor: $($main -join ' | ')"
    Assert-NativeApp (-not (Test-Path -LiteralPath (Join-Path $profileDir 'logs\run-system_server.log'))) 'the native desktop entrypoint does not create an unprotected stand-in device'

    # No arguments: usage, exit 2. Real private shutdown is covered by installed CI.
    $r = Invoke-NativeApp $exe @()
    Assert-NativeApp ($r.Code -eq 2 -and $r.Output.Contains('accounts')) "usage: $($r.Code) $($r.Output)"
    # Portable layout: App\ next to portable.marker, the profile in Data.
    Remove-Item Env:GESHER_PROFILE
    $portable = Join-Path $work 'portable'
    New-Installation (Join-Path $portable 'App')
    [IO.File]::WriteAllText((Join-Path $portable 'portable.marker'), '')
    $r = Invoke-NativeApp (Join-Path $portable 'App\gesher-app.exe') @('apk-icon', $apk)
    Assert-NativeApp ($r.Env['GESHER_PORTABLE'] -eq '1') "GESHER_PORTABLE in a portable layout: $($r.Env['GESHER_PORTABLE'])"
    Assert-NativeApp ($r.Env['GESHER_PROFILE'] -eq (Join-Path $portable 'Data')) "the portable profile: $($r.Env['GESHER_PROFILE'])"
    $r = Invoke-NativeApp (Join-Path $portable 'App\gesher-app.exe') @('public-shell-helper', 'remove', 'com.gesher.fixture', (Join-Path $portable 'Data\public-shell'))
    $portableHelperData = Join-Path $portable 'Data\public-shell\desktop\helper-data'
    Assert-NativeApp ($r.Code -eq 0 -and $r.Env['GESHER_PORTABLE'] -eq '1' -and
        $r.Env['ANDROID_DATA'] -eq (& $noDrive $portableHelperData) -and
        (Test-Path -LiteralPath $portableHelperData -PathType Container)) 'the portable helper uses its own public desktop runtime data'
    $env:GESHER_PROFILE = $profileDir

    # A VM that cannot start fails, with a message.
    Remove-Item -LiteralPath (Join-Path $install 'dalvikvm.exe')
    $r = Invoke-NativeApp $exe @('apk-icon', $apk)
    $failureText = $r.Output -replace '\s+', ''
    Assert-NativeApp ($r.Code -ne 0 -and $r.Args.Count -eq 0 -and $failureText.Contains('dalvikvm.exe') -and
        $failureText.Contains('CommandNotFoundException')) "a missing VM fails and identifies the missing executable: $($r.Code) $($r.Output)"
    Copy-Item -LiteralPath $standIn (Join-Path $install 'dalvikvm.exe') -Force

    # gesher-launch.exe runs gesher-app.exe (not PowerShell) when it is installed.
    if ($LauncherPath) {
        Copy-Item -LiteralPath (Get-Item -LiteralPath $LauncherPath).FullName (Join-Path $install 'gesher-launch.exe') -Force
        $r = Invoke-NativeApp (Join-Path $install 'gesher-launch.exe') @('apk-icon', $apk) 5
        $main = Get-MainClassArguments $r
        Assert-NativeApp ($r.Code -eq 5) "gesher-launch passes on gesher-app.exe's exit code: $($r.Code) $($r.Output)"
        Assert-NativeApp (($main -join '|') -eq "com.gesher.app.Launcher|apk-icon|$(& $noDrive $apk)") "gesher-launch -> gesher-app.exe -> Launcher: $($main -join ' | ')"
        Assert-NativeApp ($r.Output.Contains('stand-in vm output')) "gesher-launch passes on the output: $($r.Output)"
    }

    # Real installed ART, not the copied VM stand-in: public metadata completion
    # must bootstrap with inaccessible legacy data and a stale inherited root.
    # Keep the temporary profile on the installed executable's drive, as required
    # by the native entrypoint (the caller's normal TEMP may be on another drive).
    $helperParent = [IO.Path]::GetTempPath()
    if ([IO.Path]::GetPathRoot($helperParent) -ine [IO.Path]::GetPathRoot($AppPath)) {
        $helperParent = Split-Path -Parent $AppPath
    }
    $helperWork = Join-Path $helperParent ('gesher-installed-helper-' + [Guid]::NewGuid().ToString('N'))
    $legacyData = Join-Path $helperWork 'data'
    $legacyMarker = Join-Path $legacyData 'legacy-marker.txt'
    $legacyAcl = $null
    $legacyMarkerAcl = $null
    try {
        New-Item -ItemType Directory -Force $legacyData | Out-Null
        [IO.File]::WriteAllText($legacyMarker, 'sealed legacy data')
        $legacyAcl = Get-Acl -LiteralPath $legacyData
        $legacyMarkerAcl = Get-Acl -LiteralPath $legacyMarker
        $deniedAcl = Get-Acl -LiteralPath $legacyData
        $deniedMarkerAcl = Get-Acl -LiteralPath $legacyMarker
        # Deny data access for this exact identity, including an elevated test
        # runner, but retain ReadPermissions/ChangePermissions for restoration.
        # Apply an explicit deny to each object: an existing file's explicit
        # allows can take precedence over a deny inherited from its parent.
        $deny = [Security.AccessControl.FileSystemAccessRule]::new(
            [Security.Principal.WindowsIdentity]::GetCurrent().User,
            [Security.AccessControl.FileSystemRights]'ReadData, WriteData, AppendData, Delete',
            [Security.AccessControl.InheritanceFlags]::None,
            [Security.AccessControl.PropagationFlags]::None,
            [Security.AccessControl.AccessControlType]::Deny)
        $deniedAcl.AddAccessRule($deny)
        $deniedMarkerAcl.AddAccessRule($deny)
        Set-Acl -LiteralPath $legacyData -AclObject $deniedAcl
        Set-Acl -LiteralPath $legacyMarker -AclObject $deniedMarkerAcl
        $sealedSddl = (Get-Acl -LiteralPath $legacyData).Sddl
        $sealedMarkerSddl = (Get-Acl -LiteralPath $legacyMarker).Sddl
        $denied = $false
        try { $file = [IO.File]::OpenRead($legacyMarker); $file.Dispose() }
        catch [UnauthorizedAccessException] { $denied = $true }
        Assert-NativeApp $denied 'the real helper fixture denies desktop reads of legacy data'
        $denied = $false
        try { [IO.File]::WriteAllText((Join-Path $legacyData 'unexpected-write.txt'), 'must be denied') }
        catch [UnauthorizedAccessException] { $denied = $true }
        Assert-NativeApp $denied 'the real helper fixture denies desktop writes to legacy data'

        $report = Join-Path $helperWork 'public report.txt'
        $receipt = Join-Path $helperWork 'public receipt.properties'
        $staleRoot = Join-Path $helperWork 'invalid-property-root'
        [IO.File]::WriteAllText($report, "package=com.gesher.fixture`ninstalled_version_code=1`n")
        [IO.File]::WriteAllText($receipt, "format=Gesher public shell v1`npackage=com.gesher.fixture`nversion_code=42`nversion_name=Helper fixture`n")
        [IO.File]::WriteAllText($staleRoot, 'not a directory')
        $env:GESHER_PROFILE = $helperWork
        Remove-Item Env:GESHER_BINDER -ErrorAction SilentlyContinue
        $env:GESHER_PROPERTY_SESSION = 'native-helper-' + [Guid]::NewGuid().ToString('N')
        $env:GESHER_PROPERTY_ROOT_SESSION = 'single-' + $env:GESHER_PROPERTY_SESSION
        $env:GESHER_PROPERTY_ROOT = $staleRoot
        $env:GESHER_SANDBOX = 'appcontainer-trusted'

        # Run the installed pre-consent stage directly. Calling the native
        # wrapper with a successful report would contact the live private device.
        $inputApk = Join-Path $helperWork 'components.apk'
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot '../../../dist/components.apk') -Destination $inputApk
        $inspection = Join-Path $helperWork 'inspection.txt'
        $payload = Join-Path $helperWork 'snapshot'
        [void][IO.Directory]::CreateDirectory($payload)
        $supervisor = Join-Path (Split-Path -Parent $AppPath) 'gesher-app.ps1'
        $r = Invoke-NativeApp "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" @(
            '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $supervisor, 'apk-info', $inputApk, $inspection, $payload)
        Assert-NativeApp ($r.Code -eq 0) "installed apk-info bootstraps with sealed legacy data: $($r.Code) $($r.Output)"
        $facts = [IO.File]::ReadAllLines($inspection)
        Assert-NativeApp ($facts -ccontains 'package=com.gesher.components' -and $facts -ccontains 'version_code=1' -and
            ($facts -cmatch '^inputs_sha256=[a-f0-9]{64}$').Count -eq 1) 'apk-info reports the real package, version and snapshot digest'
        Assert-NativeApp ((Get-FileHash -LiteralPath (Join-Path $payload 'components.apk')).Hash -eq
            (Get-FileHash -LiteralPath $inputApk).Hash) 'apk-info captured the inspected APK unchanged'
        $inspectionProperties = Join-Path $helperWork 'public-shell\desktop\apk-info-data\system\gesher-properties'
        Assert-NativeApp (@(Get-ChildItem -LiteralPath $inspectionProperties -Filter '*.area' -File).Count -gt 0) 'apk-info publishes its own desktop property area'

        $r = Invoke-NativeApp $AppPath @('public-shell-helper', 'report-installed', $report,
            (Join-Path $helperWork 'public-shell'), $receipt)
        Assert-NativeApp ($r.Code -eq 0) "installed PublicAppShell bootstraps with sealed legacy data and an invalid inherited property root: $($r.Code) $($r.Output)"
        Assert-NativeApp ([IO.File]::ReadAllText($report) -ceq "package=com.gesher.fixture`ninstalled_version_code=42`ninstalled_version_name=Helper fixture`n") 'real Java helper completes the public installed-version report'
        $propertyDirectory = Join-Path $helperWork 'public-shell\desktop\helper-data\system\gesher-properties'
        Assert-NativeApp (@(Get-ChildItem -LiteralPath $propertyDirectory -Filter '*.area' -File).Count -gt 0) 'real property bootstrap publishes its area under helper-data'
        Assert-NativeApp ([IO.File]::ReadAllText($staleRoot) -ceq 'not a directory') 'the invalid inherited property root remains untouched'
        Assert-NativeApp ((Get-Acl -LiteralPath $legacyData).Sddl -ceq $sealedSddl) 'the helper preserves the denied legacy data ACL'
        Assert-NativeApp ((Get-Acl -LiteralPath $legacyMarker).Sddl -ceq $sealedMarkerSddl) 'the helper preserves the denied legacy marker ACL'
        Set-Acl -LiteralPath $legacyData -AclObject $legacyAcl
        Set-Acl -LiteralPath $legacyMarker -AclObject $legacyMarkerAcl
        Assert-NativeApp ([IO.File]::ReadAllText($legacyMarker) -ceq 'sealed legacy data' -and
            @(Get-ChildItem -LiteralPath $legacyData -Force).Count -eq 1) 'the helper leaves legacy data unchanged'
        Write-Host 'PASS  installed apk-info and PublicAppShell: real ART bootstrap with denied legacy data and an invalid inherited property root'
    } finally {
        try {
            if ($null -ne $legacyAcl) { Set-Acl -LiteralPath $legacyData -AclObject $legacyAcl }
        } finally {
            try {
                if ($null -ne $legacyMarkerAcl) { Set-Acl -LiteralPath $legacyMarker -AclObject $legacyMarkerAcl }
            } finally {
                Remove-Item -LiteralPath $helperWork -Recurse -Force -ErrorAction SilentlyContinue
            }
        }
    }
} finally {
    foreach ($name in $saved.Keys) { [Environment]::SetEnvironmentVariable($name, $saved[$name]) }
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "PASS  gesher-app.exe: $script:checks native launcher checks"
