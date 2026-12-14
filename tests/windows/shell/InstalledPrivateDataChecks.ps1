# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Actual installed private service and production backup/clear/restart commands.
param([Parameter(Mandatory)][string] $RuntimeDirectory,
      [Parameter(Mandatory)][string] $EvidenceDirectory)
$ErrorActionPreference = 'Stop'
. $PSScriptRoot/InstalledPrivateDeviceHelpers.ps1
$app = $RuntimeDirectory
$null = New-Item -ItemType Directory -Force $EvidenceDirectory
$package = 'com.gesher.lifecycle'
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
Invoke-InstalledGesher start | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'Could not restart the private realm' }
Check-Backup after-restart
Invoke-InstalledGesher clear-data $package | Out-Host
if ($LASTEXITCODE -ne 0 -or (Test-Path -LiteralPath $file)) { throw 'Private clear-data failed to remove application data' }
Invoke-InstalledGesher launch $package --headless --wait | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'The cleared installation could not be admitted again' }
$remainingStages = @(Get-ChildItem -LiteralPath (Join-Path $script:PrivateRealm stage) -Directory -Filter 'operator-*')
if ($remainingStages.Count) { throw 'Completed private commands left operator staging files behind' }
'PASS  installed private service: real backup preserves data across realm restart; clear removes data and the app launches again'
