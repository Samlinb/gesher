# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Execute the production addon script. Substitute network and final APK launcher
# only; profile discovery, file promotion, failure propagation and environment
# restoration run against real files. No downloads or Android runtime required.
param([string] $PackageDirectory = (Join-Path $PSScriptRoot '../../../tools/package'))
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$PackageDirectory = [IO.Path]::GetFullPath($PackageDirectory)
$addon = Join-Path $PackageDirectory 'gesher-app-microg.ps1'
$script:checks = 0
function Assert-Addon([bool] $condition, [string] $message) {
    if (-not $condition) { throw $message }
    $script:checks++
}
$saved = @{}
foreach ($name in 'GESHER_PROFILE', 'GESHER_PORTABLE', 'GESHER_PANEL_UI_LANGUAGE', 'LOCALAPPDATA', 'TEMP', 'GESHER_ADDON_CHECK_RECORD', 'GESHER_ADDON_CHECK_EXIT') {
    $saved[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
}
$work = Join-Path ([IO.Path]::GetTempPath()) ('gesher-addon-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
try {
    $portable = Join-Path $work 'USB'
    $runtime = Join-Path $portable 'App'
    $normal = Join-Path $work 'Installed'
    foreach ($directory in $runtime, $normal) {
        New-Item -ItemType Directory -Path $directory -Force | Out-Null
        Copy-Item -LiteralPath (Join-Path $PackageDirectory 'gesher-runtime-files.ps1') -Destination $directory
        [IO.File]::WriteAllText((Join-Path $directory 'gesher-app.ps1'), @'
param([Parameter(ValueFromRemainingArguments)][string[]] $Arguments)
. (Join-Path $PSScriptRoot 'gesher-runtime-files.ps1')
$profile = Set-GesherProfileEnvironment $PSScriptRoot
@{ Profile = $profile; Portable = $env:GESHER_PORTABLE; Arguments = $Arguments } |
    ConvertTo-Json | Set-Content -LiteralPath $env:GESHER_ADDON_CHECK_RECORD -Encoding UTF8
exit ([int]$env:GESHER_ADDON_CHECK_EXIT)
'@)
    }
    [IO.File]::WriteAllText((Join-Path $portable 'portable.marker'), '')
    $env:GESHER_ADDON_CHECK_RECORD = Join-Path $work 'launched.json'
    $env:GESHER_ADDON_CHECK_EXIT = '0'
    $env:GESHER_PANEL_UI_LANGUAGE = 'en'
    $env:LOCALAPPDATA = Join-Path $work 'HostProfile'
    $env:TEMP = Join-Path $work 'HostTemp'
    $env:GESHER_PROFILE = Join-Path $work 'CallerProfile'
    $callerProfile = $env:GESHER_PROFILE
    $env:GESHER_PORTABLE = '0'
    $targetProfile = Join-Path $work 'ExplicitProfile'
    $apk = Join-Path $work 'supplied.apk'
    [IO.File]::WriteAllText($apk, 'APK boundary fixture')

    $probe = @{ Downloads = 0; FailDownload = $true; DownloadUri = '' }
    function Invoke-WebRequest {
        param([string] $Uri, [string] $OutFile, [switch] $UseBasicParsing)
        $probe.Downloads++
        $probe.DownloadUri = $Uri
        [IO.File]::WriteAllText($OutFile, 'APK boundary fixture')
        if ($probe.FailDownload) { throw [IO.IOException]::new('Interrupted fixture download') }
    }

    & $addon -StoreOnly -StoreApk $apk -ProfileRoot $targetProfile -RuntimeDir $runtime
    $record = Get-Content -LiteralPath $env:GESHER_ADDON_CHECK_RECORD -Raw | ConvertFrom-Json
    Assert-Addon ($record.Profile -ceq $targetProfile) 'Store install ignored its explicit new profile'
    Assert-Addon ($record.Portable -ceq '1') 'Portable store install enabled host integration'
    Assert-Addon ($record.Arguments[0] -ceq 'install' -and $record.Arguments[1] -ceq $apk) 'Supplied APK did not reach the launcher'
    Assert-Addon ($probe.Downloads -eq 0) 'Supplied APK unexpectedly triggered network access'
    Assert-Addon ($env:GESHER_PROFILE -ceq $callerProfile -and $env:GESHER_PORTABLE -ceq '0') 'Store launch leaked its environment to the caller'

    $env:GESHER_ADDON_CHECK_EXIT = '7'
    $failed = $false
    try { & $addon -StoreOnly -StoreApk $apk -ProfileRoot $targetProfile -RuntimeDir $runtime } catch { $failed = $true }
    Assert-Addon $failed 'Failed APK launcher was reported as successful'
    Assert-Addon ($env:GESHER_PROFILE -ceq $callerProfile -and $env:GESHER_PORTABLE -ceq '0') 'Failed store launch leaked its environment'
    $env:GESHER_ADDON_CHECK_EXIT = '0'

    # An upgrade may leave a complete APK from the previous release in the cache.
    $downloads = Join-Path $targetProfile 'downloads'
    New-Item -ItemType Directory -Path $downloads -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $downloads 'AuroraStore-4.8.4.apk'), 'previous release')
    $cache = Join-Path $downloads 'AuroraStore-4.8.5.apk'
    $failed = $false
    try { & $addon -StoreOnly -ProfileRoot $targetProfile -RuntimeDir $runtime } catch { $failed = $true }
    Assert-Addon $failed 'Interrupted download unexpectedly succeeded'
    Assert-Addon (-not (Test-Path -LiteralPath $cache)) 'Interrupted download was cached as a complete APK'
    Assert-Addon (-not (Test-Path -LiteralPath ($cache + '.partial'))) 'Interrupted download left a partial file'
    Assert-Addon (-not (Test-Path -LiteralPath $env:TEMP)) 'Portable addon download wrote host TEMP'

    $probe.FailDownload = $false
    & $addon -StoreOnly -ProfileRoot $targetProfile -RuntimeDir $runtime
    $record = Get-Content -LiteralPath $env:GESHER_ADDON_CHECK_RECORD -Raw | ConvertFrom-Json
    Assert-Addon ($probe.Downloads -eq 2) 'Retry reused interrupted bytes instead of downloading'
    $storeUrl = 'https://auroraoss.com/downloads/AuroraStore/Release/AuroraStore-4.8.5.apk'
    Assert-Addon ($probe.DownloadUri -ceq $storeUrl) 'Aurora download regressed from the pinned version'
    $setup = [IO.File]::ReadAllText((Join-Path $PackageDirectory 'gesher.iss'))
    Assert-Addon ($setup.Contains("DownloadOptional('$storeUrl',")) 'Setup and the store helper disagree on the Aurora release'
    Assert-Addon ((Test-Path -LiteralPath $cache) -and -not (Test-Path -LiteralPath ($cache + '.partial'))) 'Complete download was not atomically promoted'
    Assert-Addon ($record.Arguments[1] -ceq $cache) 'Portable cached APK did not reach the launcher'
    & $addon -StoreOnly -ProfileRoot $targetProfile -RuntimeDir $runtime
    Assert-Addon ($probe.Downloads -eq 2) 'Complete cached APK was downloaded again'

    # microG's automatic downloads: an interrupted one (or a stopped Control Center
    # operation) must not leave an APK a later run would take as downloaded.
    $microgCache = Join-Path $downloads 'gesher-microg-downloads'
    $gmsCache = Join-Path $microgCache 'com.google.android.gms.apk'
    $probe.FailDownload = $true
    $failed = $false
    try { & $addon -AutoDownload -ProfileRoot $targetProfile -RuntimeDir $runtime } catch { $failed = $true }
    Assert-Addon $failed 'Interrupted microG download unexpectedly succeeded'
    Assert-Addon (-not (Test-Path -LiteralPath $gmsCache) -and -not (Test-Path -LiteralPath ($gmsCache + '.partial'))) 'Interrupted microG download left a file a retry would reuse'
    # A killed helper (a stopped Control Center operation) runs no cleanup: its
    # partial file must be replaced, never promoted or reused.
    [IO.File]::WriteAllText($gmsCache + '.partial', 'stale partial download')
    $probe.FailDownload = $false
    $before = $probe.Downloads
    # No Android runtime in this fixture: staging stops after the downloads.
    $retryError = $null
    try { & $addon -AutoDownload -ProfileRoot $targetProfile -RuntimeDir $runtime } catch { $retryError = $_.Exception.Message }
    Assert-Addon ($retryError -and -not $retryError.Contains('Interrupted fixture download')) "microG retry did not reach runtime staging: $retryError"
    Assert-Addon ($probe.Downloads -eq $before + 3) 'microG retry did not download each addon once'
    Assert-Addon ([IO.File]::ReadAllText($gmsCache) -ceq 'APK boundary fixture') 'microG retry promoted a stale partial download'
    foreach ($name in 'com.google.android.gms.apk', 'com.android.vending.apk', 'com.google.android.gsf.apk') {
        $file = Join-Path $microgCache $name
        Assert-Addon ((Test-Path -LiteralPath $file) -and -not (Test-Path -LiteralPath ($file + '.partial'))) "Complete microG download was not promoted: $name"
    }

    $env:GESHER_PROFILE = $null
    & $addon -StoreOnly -StoreApk $apk -RuntimeDir $runtime
    $record = Get-Content -LiteralPath $env:GESHER_ADDON_CHECK_RECORD -Raw | ConvertFrom-Json
    Assert-Addon ($record.Profile -ceq (Join-Path $portable 'Data')) 'Implicit addon profile diverged from the portable launcher'
    Assert-Addon (-not $env:GESHER_PROFILE) 'Implicit addon profile leaked into the caller'
    $env:GESHER_PORTABLE = '1'
    & $addon -StoreOnly -StoreApk $apk -RuntimeDir $normal
    $record = Get-Content -LiteralPath $env:GESHER_ADDON_CHECK_RECORD -Raw | ConvertFrom-Json
    Assert-Addon ($record.Profile -ceq (Join-Path $env:LOCALAPPDATA 'Gesher') -and $record.Portable -ceq '0') 'Regular addon launch inherited portable state'
    Assert-Addon ($env:GESHER_PORTABLE -ceq '1') 'Regular addon launch changed caller environment'
    Assert-Addon (-not (Test-Path -LiteralPath $env:LOCALAPPDATA)) 'Fixture unexpectedly wrote host profile data'
    # -Remove of addons published read-only (base.apk, a staged base.apk.new and extracted
    # libraries), and an interrupted removal that a rerun finishes.
    $removeProfile = Join-Path $work 'RemoveProfile'
    $addonPackages = 'com.google.android.gms', 'com.android.vending', 'com.google.android.gsf'
    $published = @()
    foreach ($package in $addonPackages) {
        $slot = Join-Path $removeProfile "system/priv-app/$package"
        New-Item -ItemType Directory -Force (Join-Path $slot 'lib/x86_64') | Out-Null
        foreach ($name in 'base.apk', 'base.apk.new', 'lib/x86_64/libfixture.so') {
            $file = Join-Path $slot $name
            [IO.File]::WriteAllText($file, 'published addon code')
            (Get-Item -LiteralPath $file).IsReadOnly = $true
            $published += $file
        }
    }
    function Set-RemoveFixtureMarkers {
        [IO.File]::WriteAllText((Join-Path $removeProfile 'microg.enabled'), 'official-microg-v1')
        [IO.File]::WriteAllText((Join-Path $removeProfile 'microg.release'), 'v0.0.0')
    }
    Set-RemoveFixtureMarkers
    $lockedFile = Join-Path $removeProfile 'system/priv-app/com.android.vending/base.apk'
    $held = [IO.File]::Open($lockedFile, 'Open', 'Read', 'None')
    $failed = $false
    try { & $addon -Remove -ProfileRoot $removeProfile -RuntimeDir $runtime } catch { $failed = $true } finally { $held.Dispose() }
    Assert-Addon $failed 'An addon file that could not be deleted was reported as removed'
    Assert-Addon (-not (Test-Path -LiteralPath (Join-Path $removeProfile 'microg.enabled'))) 'A failed removal left microG enabled'
    Assert-Addon (Test-Path -LiteralPath (Join-Path $removeProfile 'microg.release')) 'A failed removal forgot that it is incomplete'
    Assert-Addon (Test-Path -LiteralPath $lockedFile) 'The locked addon file disappeared'
    & $addon -Remove -ProfileRoot $removeProfile -RuntimeDir $runtime
    Assert-Addon (-not @($published | Where-Object { Test-Path -LiteralPath $_ }).Count) 'Read-only published addon code survived -Remove'
    Assert-Addon (-not (Test-Path -LiteralPath (Join-Path $removeProfile 'microg.release'))) 'Completed removal kept its release record'
    Write-Host "Portable addon checks passed ($script:checks)."
} finally {
    foreach ($name in $saved.Keys) { [Environment]::SetEnvironmentVariable($name, $saved[$name], 'Process') }
    Remove-Item -LiteralPath $work -Recurse -Force
}
