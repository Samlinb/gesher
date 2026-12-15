# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Actual installed private service and production backup/clear/restart commands.
param([Parameter(Mandatory)][string] $RuntimeDirectory,
      [Parameter(Mandatory)][string] $EvidenceDirectory)
$ErrorActionPreference = 'Stop'
. $PSScriptRoot/InstalledPrivateDeviceHelpers.ps1
$app = $RuntimeDirectory
$null = New-Item -ItemType Directory -Force $EvidenceDirectory
$package = 'com.gesher.lifecycle'
# Run the installed panel's query through the real private operator and Binder.
# CI is elevated, so the native routing test separately checks the UAC boundary.
& {
    param($here, $pkg)
    . (Join-Path $here 'gesher-panel-access.ps1')
    $result = Invoke-PanelSpecialAccess @($pkg) 'device-admin'
    $lines = @($result.Lines | Where-Object { $_ -ne '' })
    if ($result.ExitCode -ne 0 -or $lines.Count -ne 1 -or $lines[0] -cne "device-admin`tinactive") {
        throw "Expected one inactive device admin receipt for the installed lifecycle fixture ($($result.ExitCode))"
    }
    $missing = Invoke-PanelSpecialAccess @('com.gesher.absentadminfixture') 'device-admin'
    if ($missing.ExitCode -eq 0 -or ($missing.Lines -cmatch '^device-admin\t')) {
        throw 'Missing package returned a device admin state'
    }
    Write-Host 'PASS  installed panel reads device admin status and rejects an absent package'
} $app $package
# The clean installed profile has one active view. Check the real lowbox
# writer's output, including files beyond MAX_PATH.
$views = [IO.Directory]::GetDirectories((Join-Path $script:PrivateRealm 'system-views'), 'system-*')
if ($views.Count -ne 1) { throw 'Expected one installed private system view' }
if (-not [IO.File]::Exists($views[0] + '\etc\permissions\privapp-permissions-microg.xml')) {
    throw 'The protected system view is missing the microG permission policy'
}
$security = $views[0] + '\etc\security'
$manifest = [IO.File]::ReadAllLines($security + '\.gesher-trust-state\.gesher-cacerts')
if (-not $manifest.Count) { throw 'The protected Android trust store is empty' }
foreach ($row in $manifest) {
    if ($row -cnotmatch '^([0-9a-f]{8}\.[0-9]+) ([0-9a-f]{64})$' -or
        -not [IO.File]::Exists($security + '\cacerts\' + $Matches[1])) {
        throw 'Missing or invalid certificate in protected Android trust store'
    }
}
Write-Host "PASS  protected system view has $($manifest.Count) certificates"
# Emulate an upgraded/partially published desktop cache without modifying the
# installed package or the sealed private data. Exercise the real service,
# native start command and Java public-shell helper, then the panel's reader.
$script:PublicShellRoot = Join-Path $env:LOCALAPPDATA 'Gesher/public-shell'
$publicMetadata = Join-Path $script:PublicShellRoot "$package/metadata.properties"
$publicIcon = Join-Path $script:PublicShellRoot "$package/icon.ico"
$publicBootstrap = Join-Path $script:PublicShellRoot '.packages-synced-v1'
if (-not (Test-Path -LiteralPath $publicMetadata -PathType Leaf)) {
    throw 'The installed lifecycle fixture has no public metadata before the recovery probe'
}
$desktop = [Environment]::GetFolderPath('DesktopDirectory')
$desktopLinksBefore = @(Get-ChildItem -LiteralPath $desktop -Filter '*.lnk' -File | ForEach-Object Name | Sort-Object)
Remove-Item -LiteralPath $publicMetadata
if (Test-Path -LiteralPath $publicIcon) { Remove-Item -LiteralPath $publicIcon }
if (Test-Path -LiteralPath $publicBootstrap) { Remove-Item -LiteralPath $publicBootstrap }
$recovery = Invoke-InstalledGesher start | Out-String
$recoveryCode = $LASTEXITCODE
$recovery | Set-Content -LiteralPath (Join-Path $EvidenceDirectory 'public-shell-recovery.txt')
if ($recoveryCode -ne 0 -or $recovery -match 'desktop integration failed' -or
    -not (Test-Path -LiteralPath $publicMetadata -PathType Leaf) -or
    -not (Test-Path -LiteralPath $publicBootstrap -PathType Leaf)) {
    throw 'Start did not republish the real installed package and finish public-shell recovery'
}
if ([IO.File]::ReadAllText($publicBootstrap) -cne "Gesher public shell bootstrap v1`n") {
    throw 'Public-shell recovery did not publish a complete bootstrap receipt'
}
# Support both the existing panel and its module-based composition (#817).
# Extract only the readers: loading a full UI module would also run its setup.
foreach ($reader in @(
    @{ Name = 'ConvertFrom-PropertiesEscapes'; Module = 'gesher-panel-proxy.ps1' },
    @{ Name = 'Get-InstalledApps'; Module = 'gesher-panel-apps.ps1' }
)) {
    $name = $reader.Name
    $source = Join-Path $app $reader.Module
    if (-not (Test-Path -LiteralPath $source)) { $source = Join-Path $app 'gesher-control-panel.ps1' }
    $tokens = $null; $parseErrors = $null
    $panel = [Management.Automation.Language.Parser]::ParseFile($source, [ref]$tokens, [ref]$parseErrors)
    if ($parseErrors.Count) { throw ($parseErrors | Out-String) }
    $definition = $panel.Find({ param($node)
        $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $true)
    if (-not $definition) { throw "Missing installed panel function: $name" }
    Invoke-Expression $definition.Extent.Text
}
$recovered = @(Get-InstalledApps | Where-Object { $_.Package -ceq $package })
if ($recovered.Count -ne 1 -or -not $recovered[0].Launchable -or -not $recovered[0].IconPath) {
    throw 'The production panel reader did not recover the installed app, its launcher and icon'
}
$desktopLinksAfter = @(Get-ChildItem -LiteralPath $desktop -Filter '*.lnk' -File | ForEach-Object Name | Sort-Object)
if (($desktopLinksBefore -join "`n") -cne ($desktopLinksAfter -join "`n")) {
    throw 'Automatic public-shell recovery added or removed desktop shortcuts without a request'
}
'PASS  installed public-shell recovery: real service and Java helper restore the panel entry without desktop shortcuts'
$marker = 'Gesher installed private-data fixture ' + [guid]::NewGuid()
$file = Join-Path $privateData "data/$package/files/gesher-ci-private.txt"
$null = New-Item -ItemType Directory -Force (Split-Path $file)
[IO.File]::WriteAllText($file, $marker)
Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Security.Principal;
public static class GesherPrivateDataProbe {
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr value);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool CreateRestrictedToken(IntPtr token, uint flags, uint disabled, IntPtr sids, uint privileges, IntPtr deleted, uint restricted, IntPtr restricting, out IntPtr result);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool ImpersonateLoggedOnUser(IntPtr token);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool RevertToSelf();
    public static void DeniedToStandardUser(string path) {
        IntPtr token, limited;
        if (!OpenProcessToken(GetCurrentProcess(), 0x2000000, out token)) throw new Win32Exception();
        try {
            if (!CreateRestrictedToken(token, 4, 0, IntPtr.Zero, 0, IntPtr.Zero, 0, IntPtr.Zero, out limited)) throw new Win32Exception();
            try {
                if (!ImpersonateLoggedOnUser(limited)) throw new Win32Exception();
                try {
                    var identity = WindowsIdentity.GetCurrent();
                    if (new WindowsPrincipal(identity).IsInRole(WindowsBuiltInRole.Administrator)) throw new Exception("Negative probe retained administrator authority");
                    try { File.ReadAllBytes(path); }
                    catch (UnauthorizedAccessException) { return; }
                    throw new Exception("The same Windows user could read private application data without elevation");
                } finally { if (!RevertToSelf()) Environment.FailFast("Cannot leave test impersonation"); }
            } finally { CloseHandle(limited); }
        } finally { CloseHandle(token); }
    }
}
'@
[GesherPrivateDataProbe]::DeniedToStandardUser($file)
function Check-Backup([string] $Label) {
    $archive = Join-Path $EvidenceDirectory "$Label.zip"
    Invoke-InstalledGesher backup $package $archive | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'The production private backup failed' }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::OpenRead($archive)
    try {
        $entry = $zip.GetEntry('credential/files/gesher-ci-private.txt')
        if (-not $entry) { throw 'The real private backup omitted application data' }
        $reader = [IO.StreamReader]::new($entry.Open())
        try { if ($reader.ReadToEnd() -cne $marker) { throw 'The private backup changed application data' } }
        finally { $reader.Dispose() }
    } finally { $zip.Dispose() }
}
Check-Backup before-restart
Invoke-InstalledGesher shutdown | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'Could not stop the private realm for persistence qualification' }
# In this disposable runner's empty addon slot, a marker alone must not
# enable the addon. Require evidence that the actual server verified the copy.
$markerPath = Join-Path $env:LOCALAPPDATA 'Gesher\microg.enabled'
$slot = Join-Path $env:LOCALAPPDATA 'Gesher\system\priv-app\com.google.android.gms\base.apk'
if ((Test-Path $markerPath) -or (Test-Path $slot)) { throw 'Expected a clean addon profile' }
[void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($slot))
try {
    [IO.File]::WriteAllText($slot, 'not an APK')
    [IO.File]::WriteAllText($markerPath, "official-microg-v1`r`n")
    Invoke-InstalledGesher start | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'Could not restart the private realm' }
    $state = & "$app/gesher-app.exe" desktop-state | Out-String
    if ($LASTEXITCODE -ne 0 -or $state -cnotmatch "(?m)^microg`tMA==\r?$") {
        throw 'Private desktop did not report the rejected addon as inactive'
    }
    $serverLog = Get-Content -Raw -LiteralPath (Join-Path $script:PrivateRealm 'logs/system_server.log')
    if ($serverLog -notmatch 'microg addon com\.google\.android\.gms rejected: .*Untrusted microG addon') {
        throw 'The protected server did not exercise the official signer gate'
    }
} finally {
    Remove-Item -LiteralPath $markerPath, $slot -Force -ErrorAction SilentlyContinue
}
Check-Backup after-restart
Invoke-InstalledGesher clear-data $package | Out-Host
if ($LASTEXITCODE -ne 0 -or (Test-Path -LiteralPath $file)) { throw 'Private clear-data failed to remove application data' }
Invoke-InstalledGesher launch $package --headless --wait | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'The cleared installation could not be admitted again' }
$remainingStages = @(Get-ChildItem -LiteralPath (Join-Path $script:PrivateRealm stage) -Directory -Filter 'operator-*')
if ($remainingStages.Count) { throw 'Completed private commands left operator staging files behind' }
'PASS  installed private service: real backup preserves data across realm restart; clear removes data and the app launches again'

# Keep a real APK reader outside the stopped application's job. On NTFS it
# blocks renaming the installed directory, including after the normal retries.
$codeRoot = Join-Path $privateData 'app'
$old = @(Get-ChildItem -LiteralPath $codeRoot -Directory -Filter "$package-*")
if ($old.Count -ne 1) { throw 'Expected exactly one installed lifecycle generation' }
$oldCode = $old[0].FullName
$base = Join-Path $oldCode 'base.apk'
if (-not (Get-Item -LiteralPath $base).IsReadOnly) { throw 'Installed lifecycle APK was writable' }
$null = New-Item -ItemType Directory -Force (Split-Path $file)
[IO.File]::WriteAllText($file, 'retire with this generation')
$listed = '(?m)^package\tcom\.gesher\.lifecycle\t'
$reader = [IO.File]::Open($base, 'Open', 'Read', 'ReadWrite')
try {
    Invoke-InstalledGesher uninstall $package | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'A held APK blocked the installed uninstall transaction' }
    $list = Invoke-InstalledGesher list | Out-String
    if ($LASTEXITCODE -ne 0 -or $list -match $listed -or (Test-Path -LiteralPath $file)) {
        throw 'Uninstall left the package registered or its data live'
    }
    $trash = Join-Path $privateData 'system/uninstall-trash'
    $held = @(Get-ChildItem -LiteralPath $trash -Directory -Filter 'uninstall-*' | Where-Object {
        (Test-Path -LiteralPath (Join-Path $_.FullName 'held-code')) -and
            ((Get-Content -LiteralPath (Join-Path $_.FullName 'journal')) -contains "package=$package")
    })
    if ($held.Count -ne 1 -or -not (Test-Path -LiteralPath $base) -or
            (Test-Path -LiteralPath (Join-Path $held[0].FullName 'item-1'))) {
        throw 'Expected a reserved held generation with retired CE data reaped'
    }
    Invoke-InstalledGesher install "$app\lifecycle.apk" | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'Reinstallation while the old APK was held failed' }
    $new = @(Get-ChildItem -LiteralPath $codeRoot -Directory -Filter "$package-*" |
        Where-Object { $_.FullName -ne $oldCode })
    if ($new.Count -ne 1 -or (Test-Path -LiteralPath $file) -or -not (Test-Path -LiteralPath $base)) {
        throw 'Reinstallation reused held code or old application data'
    }
} finally {
    $reader.Dispose()
}
Invoke-InstalledGesher shutdown | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'Could not stop the device after releasing the APK' }
Invoke-InstalledGesher start | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'Could not recover the device after releasing the APK' }
$list = Invoke-InstalledGesher list | Out-String
if ($LASTEXITCODE -ne 0 -or $list -notmatch $listed -or (Test-Path -LiteralPath $oldCode) -or
        (Test-Path -LiteralPath $held[0].FullName) -or
        -not (Test-Path -LiteralPath (Join-Path $new[0].FullName 'base.apk'))) {
    throw 'Restart failed to reap only the retired generation'
}
'PASS  held APK uninstall retires data, reserves code, permits fresh installation and reaps on restart'
