# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Dedicated fresh CI profile, never an existing/populated user installation.
# Only this repository's synthetic signed APK is installed before export.
[CmdletBinding()]
param([Parameter(Mandatory)][ValidateSet('Source','Target')][string] $Mode,
      [Parameter(Mandatory)][string] $InstallerDirectory,
      [Parameter(Mandatory)][string] $TransferDirectory,
      [string] $FixtureApk = '')
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
. $PSScriptRoot/PrivateRuntimeLogs.ps1
. $PSScriptRoot/../helpers/PortableTransferInventory.ps1
if (-not ('PortablePasswordAutomation' -as [type])) {
    Add-Type -Path (Join-Path $PSScriptRoot '../helpers/PortablePasswordAutomation.cs')
}
if ($env:CI -ne 'true' -or $env:GITHUB_ACTIONS -ne 'true' -or -not $env:RUNNER_TEMP) {
    throw 'This disposable synthetic transfer fixture requires GitHub CI.'
}
$work = Join-Path $env:RUNNER_TEMP ('gesher-synthetic-transfer-' + [guid]::NewGuid().ToString('N'))
if (Test-Path -LiteralPath $work) { throw 'The synthetic transfer workspace must be new.' }
$null = New-Item -ItemType Directory -Path $work
$setup = @(Get-ChildItem -LiteralPath $InstallerDirectory -Filter 'gesher-setup-*.exe')
$zip = @(Get-ChildItem -LiteralPath $InstallerDirectory -Filter '*-portable.zip')
if ($setup.Count -ne 1 -or $zip.Count -ne 1) { throw 'Exactly one same-run installer and portable ZIP are required.' }
$installed = Start-Process -FilePath $setup[0].FullName -ArgumentList '/VERYSILENT','/SUPPRESSMSGBOXES','/NORESTART' -Wait -PassThru -WindowStyle Hidden
if ($installed.ExitCode -ne 0) { throw "Fresh CI runtime installation failed: $($installed.ExitCode)" }
$installed.Dispose()
Expand-Archive -LiteralPath $zip[0].FullName -DestinationPath $work
$root = Join-Path $work 'GesherPortable'
$runtime = Join-Path $root 'App'
$profile = Join-Path $root 'Data'
$realm = Get-GesherPrivateRealmForTest $profile
$data = Join-Path $realm 'data'
# Prove this cannot collect an existing installation. Do not start Hello, import
# ordinary desktop data or run any other APK before creating this fixture.
if ((Test-Path -LiteralPath $realm) -or (Test-Path -LiteralPath (Join-Path $profile 'data')) -or
    (Test-Path -LiteralPath (Join-Path $profile 'portable-data.gsh'))) {
    throw 'Refusing transfer: the supposedly fresh synthetic profile already has runtime data.'
}
$package = 'com.gesher.portablefixture'
$sequence = 0
function Invoke-TransferApp([string[]] $Arguments, [string] $Name, [switch] $ApproveSyntheticIsolation) {
    $script:sequence++
    $info = [Diagnostics.ProcessStartInfo]::new((Join-Path $runtime 'gesher-app.exe'))
    foreach ($arg in $Arguments) { $info.ArgumentList.Add($arg) }
    $info.WorkingDirectory = $runtime; $info.UseShellExecute = $false; $info.CreateNoWindow = $true
    $info.RedirectStandardOutput = $true; $info.RedirectStandardError = $true
    foreach ($key in @($info.Environment.Keys)) {
        if ($key -like 'ANDROID_*' -or $key -like 'GESHER_*') { $info.Environment.Remove($key) | Out-Null }
    }
    $info.Environment['GESHER_PANEL_UI_LANGUAGE'] = 'en'
    $process = [Diagnostics.Process]::new(); $process.StartInfo = $info; $passwords = $null
    try {
        if (-not $process.Start()) { throw 'Cannot start actual packaged native launcher.' }
        $passwords = [PortablePasswordAutomation]::new($process, $work, 'correct', [bool]$ApproveSyntheticIsolation)
        $stdout = $process.StandardOutput.ReadToEndAsync(); $stderr = $process.StandardError.ReadToEndAsync()
        if (-not $process.WaitForExit(240000)) { $process.Kill($true); throw "Synthetic transfer $Name timed out." }
        $passwords.Dispose()
        if ($passwords.Error) { throw $passwords.Error }
        $script:prompts = $passwords.Prompts
        $script:isolationPrompts = $passwords.IsolationPrompts
        if (-not $stdout.Wait(5000) -or -not $stderr.Wait(5000)) { throw 'Native launcher pipes did not close.' }
        if ($process.ExitCode -ne 0) { throw "Synthetic transfer $Name failed: $($process.ExitCode): $($stderr.Result)" }
        return $stdout.Result + "`n" + $stderr.Result
    } finally {
        if ($passwords) { $passwords.Dispose() }
        if (-not $process.HasExited) { $process.Kill($true); $process.WaitForExit() }
        $process.Dispose()
    }
}
function Assert-FixtureOnly {
    param([switch] $AfterIsolationTransition,
          [AllowNull()][AllowEmptyCollection()][string[]] $ExpectedRetiredDirectories)
    $entries = @(Get-Content -LiteralPath (Join-Path $data 'system/packages.list') | Where-Object { $_ -and -not $_.StartsWith('#') })
    if ($entries.Count -ne 1 -or ($entries[0] -split "`t")[0] -cne $package) {
        throw 'Refusing transfer: the fresh profile contains something other than the single synthetic fixture APK.'
    }
    $inventoryArguments = @{ DataDirectory=$data; AfterIsolationTransition=$AfterIsolationTransition.IsPresent }
    if ($PSBoundParameters.ContainsKey('ExpectedRetiredDirectories')) {
        $inventoryArguments.ExpectedDirectories = $ExpectedRetiredDirectories
    }
    $script:retiredDirectories = @(Get-PortableTransferInventory @inventoryArguments)
    $listing = Invoke-TransferApp @('list') 'inspect-current-private-apk-path'
    if ($listing -notmatch "(?m)^package`tcom\.gesher\.portablefixture`t\d+\s*$") {
        throw 'The actual package service did not report the synthetic APK.'
    }
    # The public list receipt deliberately does not disclose private code paths.
    # Observe ApplicationInfo from the fixture that actually ran, using the
    # elevated CI host's private log, rather than inventing a relocated path.
    $trace = Get-Content -LiteralPath (Get-GesherPrivateAppLogForTest $package $profile) -Raw
    $match = [regex]::Match($trace, '(?m)PortableTransfer code path: (.+?)\r?$')
    if (-not $match.Success) { throw 'The actual app did not report its loaded ApplicationInfo source path.' }
    $code = $match.Groups[1].Value.Replace('/', '\')
    if ($code -match '^\\mnt\\([a-zA-Z])\\(.*)$') { $code = $Matches[1] + ':\' + $Matches[2] }
    elseif ($code.StartsWith('\')) { $code = [IO.Path]::GetPathRoot($data).TrimEnd('\') + $code }
    $code = [PortablePasswordAutomation]::FullPath($code)
    if (-not $code.StartsWith(([IO.Path]::GetFullPath($data).TrimEnd('\') + '\app\'), [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Synthetic transfer APK code is outside its new private profile.'
    }
    $apk = if (Test-Path -LiteralPath $code -PathType Container) { Join-Path $code 'base.apk' } else { $code }
    return (Get-FileHash -LiteralPath $apk -Algorithm SHA256).Hash
}
$snapshot = Join-Path $profile 'portable-data.gsh'
if ($Mode -eq 'Target') {
    $source = Get-Content -LiteralPath (Join-Path $TransferDirectory 'source.json') -Raw | ConvertFrom-Json
    if ($source.SourceCommit -cne $env:GITHUB_SHA -or $source.SourceJob -eq $env:GITHUB_JOB -or
        $source.SourceOsBuild -eq [Environment]::OSVersion.Version.Build -or
        (Get-FileHash -LiteralPath (Join-Path $TransferDirectory 'portable-data.gsh')).Hash -cne $source.SnapshotSha256) {
        throw 'Transfer evidence is not from the same commit on the distinct source Windows CI job.'
    }
    $null = New-Item -ItemType Directory -Force $profile
    Copy-Item -LiteralPath (Join-Path $TransferDirectory 'portable-data.gsh') -Destination $snapshot
} else {
    $FixtureApk = (Resolve-Path -LiteralPath $FixtureApk).ProviderPath
    $null = Invoke-TransferApp @('install', $FixtureApk) 'install-only-synthetic-fixture'
    if ($script:prompts -ne 1) { throw 'Fresh synthetic profile did not require actual password setup.' }
}
$launched = Invoke-TransferApp @('launch', $package, '--headless', '--keep-task', '--wait') 'use-original-keys-and-account'
if ($Mode -eq 'Target' -and $script:prompts -ne 1) { throw 'Cross-PC import did not require actual desktop unlock.' }
if ($launched -notmatch "(?m)^exited`tcom\.gesher\.portablefixture`t0\s*$") { throw 'The real fixture app did not exit successfully.' }
$appLog = Get-GesherPrivateAppLogForTest $package $profile
$text = Get-Content -LiteralPath $appLog -Raw
$expected = if ($Mode -eq 'Source') { 'SEED PASS: original AES/HMAC and account created through public Android APIs' }
    else { 'VERIFY PASS: original AES/HMAC, authorizations, account password/token/data' }
if (-not $text.Contains($expected)) { throw "Actual Android $Mode key/account operations did not pass: $text" }
$apkHash = if ($Mode -eq 'Target') {
    Assert-FixtureOnly -AfterIsolationTransition -ExpectedRetiredDirectories $source.RetiredDirectories
} else { Assert-FixtureOnly }
if ($Mode -eq 'Source' -and $apkHash -cne (Get-FileHash -LiteralPath $FixtureApk).Hash) { throw 'The private APK is not the synthetic fixture input.' }
if ($Mode -eq 'Target' -and $apkHash -cne $source.FixtureApkSha256) { throw 'Import substituted another APK.' }
if ($Mode -eq 'Source') {
    # Only after proving the exact single synthetic APK, exercise a real
    # consented desktop/private DPAPI transition in this disposable CI VM.
    $override = Invoke-TransferApp @('app-isolation', $package, 'unisolated') 'approve-synthetic-key-identity-transition' -ApproveSyntheticIsolation
    if ($script:isolationPrompts -ne 1 -or $override -notmatch '(?m)^app-isolation\tcom\.gesher\.portablefixture\tunisolated\s*$') {
        throw 'The real synthetic isolation approval did not commit.'
    }
    $null = Invoke-TransferApp @('launch', $package, '--headless', '--keep-task', '--wait') 'verify-keys-after-real-isolation-transition'
    $text = Get-Content -LiteralPath $appLog -Raw
    if (-not $text.Contains('VERIFY PASS: original AES/HMAC, authorizations, account password/token/data')) {
        throw 'The actual source desktop identity lost the original keys or account.'
    }
    # Check again after the real transition: its scrubbed directory skeletons
    # must contain no other data, and the exact observed paths bind the import.
    if ((Assert-FixtureOnly -AfterIsolationTransition) -cne $apkHash) {
        throw 'The synthetic fixture APK changed during its isolation transition.'
    }
} else {
    $isolation = Invoke-TransferApp @('app-isolation', $package, 'status') 'require-local-isolation-approval'
    if ($isolation -notmatch '(?m)^app-isolation\tcom\.gesher\.portablefixture\tisolated\s*$') {
        throw 'A copied source-PC approval enabled desktop access on the target.'
    }
    $approval = Get-Content -LiteralPath (Join-Path $data 'system/sandbox-opt-outs.properties') -Raw
    if (-not $approval.Contains($package)) { throw 'Import silently discarded the source approval record.' }
}
$null = Invoke-TransferApp @('shutdown') 'commit-encrypted-data'
if (-not (Test-Path -LiteralPath $snapshot) -or (Test-Path -LiteralPath (Join-Path $profile 'data/app'))) {
    throw 'The portable folder has no encrypted commit or contains plaintext app code/data.'
}
if ($Mode -eq 'Source') {
    # All prior guards establish this is a newly created single-APK synthetic
    # profile on a dedicated CI VM. Never export a populated runtime test profile.
    $destination = [IO.Path]::GetFullPath($TransferDirectory)
    $temporary = [IO.Path]::GetFullPath($env:RUNNER_TEMP).TrimEnd('\') + '\'
    if (-not $destination.StartsWith($temporary, [StringComparison]::OrdinalIgnoreCase) -or (Test-Path -LiteralPath $destination)) {
        throw 'Refusing to replace transfer output or write outside runner temp.'
    }
    $null = New-Item -ItemType Directory -Path $destination
    Copy-Item -LiteralPath $snapshot -Destination (Join-Path $destination 'portable-data.gsh')
    [ordered]@{ SourceCommit=$env:GITHUB_SHA; SourceJob=$env:GITHUB_JOB
        SourceOsBuild=[Environment]::OSVersion.Version.Build; FixtureApkSha256=$apkHash
        SnapshotSha256=(Get-FileHash -LiteralPath $snapshot).Hash
        RetiredDirectories=@($script:retiredDirectories)
    } | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $destination 'source.json') -Encoding utf8NoBOM
}
Write-Host "PASS: actual $Mode portable Android AES/HMAC, key authorization and account password/token/data; encrypted shutdown committed."
