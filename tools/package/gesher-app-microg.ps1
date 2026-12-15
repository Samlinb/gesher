# Stage verified, unmodified microG addons in a Gesher profile. Google Check-in,
# Cloud Messaging and account setup are controlled by microG's own settings.
param(
    [string] $GmsCoreApk,
    [string] $CompanionApk,
    [string] $GsfProxyApk,
    [string] $StoreApk,
    # The microG release the passed APKs are (Setup's own downloads).
    [string] $Release,
    [switch] $AutoDownload,
    [switch] $InstallStore,
    [switch] $StoreOnly,
    [string] $ProfileRoot = '',
    [string] $RuntimeDir = $PSScriptRoot,
    [switch] $Disable,
    [switch] $Remove
)
$ErrorActionPreference = 'Stop'
$scriptRoot = if ($PSScriptRoot) { $PSScriptRoot } elseif ($MyInvocation.MyCommand.Path) { Split-Path -Parent $MyInvocation.MyCommand.Path } else { (Get-Location).Path }
. (Join-Path $scriptRoot 'gesher-ui.ps1')
$RuntimeDir = if ($RuntimeDir) { [IO.Path]::GetFullPath($RuntimeDir) } else { $scriptRoot }
$runtimeFilesHelper = Join-Path $RuntimeDir 'gesher-runtime-files.ps1'
if (-not (Test-Path -LiteralPath $runtimeFilesHelper -PathType Leaf)) {
    $runtimeFilesHelper = Join-Path $scriptRoot 'gesher-runtime-files.ps1'
}
. $runtimeFilesHelper
if (-not $ProfileRoot) {
    $ProfileRoot = Get-GesherProfileRoot $RuntimeDir
}
$ProfileRoot = [IO.Path]::GetFullPath($ProfileRoot)
$portableRoot = Get-GesherPortableRoot $RuntimeDir
$downloadRoot = if ($portableRoot) { Join-Path $ProfileRoot 'downloads' } else { $env:TEMP }
$marker = Join-Path $ProfileRoot 'microg.enabled'
$packages = 'com.google.android.gms', 'com.android.vending', 'com.google.android.gsf'
function Initialize-MicrogDefaults([string] $ProfileRoot) {
    # Google device registration (Check-in) and Cloud Messaging stay microG's own
    # opt-in settings: this helper never writes microG's preferences.
    # Grants location and notifications to the verified official microG signer when
    # none is recorded; an existing user decision (including a denial) is kept.
    $permFile = Join-Path $ProfileRoot 'data/system/runtime-permissions'
    $permLines = @()
    if (Test-Path -LiteralPath $permFile) {
        $permLines = @(Get-Content -LiteralPath $permFile)
    }
    $signer = '9bd06727e62796c0130eb6dab39b73157451582cbd138e86c468acc395d14165'
    foreach ($permission in 'ACCESS_FINE_LOCATION', 'ACCESS_COARSE_LOCATION', 'POST_NOTIFICATIONS') {
        # Java Properties treats an unescaped colon as a key/value separator.
        $key = "com.google.android.gms\:$signer\:android.permission.$permission"
        if (-not @($permLines | Where-Object { $_.StartsWith($key + '=') }).Count) {
            $permLines += "$key=granted"
        }
    }
    New-Item -ItemType Directory -Force -Path (Split-Path $permFile) | Out-Null
    Set-Content -LiteralPath $permFile -Value $permLines -Encoding ASCII
}
function Install-AuroraStore {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        $storeTarget = if ($StoreApk -and (Test-Path -LiteralPath $StoreApk)) {
            $StoreApk
        } else {
            New-Item -ItemType Directory -Path $downloadRoot -Force | Out-Null
            $tmp = Join-Path $downloadRoot "AuroraStore-4.8.5.apk"
            if (-not (Test-Path $tmp)) {
                Write-Host "Downloading Aurora Store..."
                $partial = "$tmp.partial"
                try {
                    Invoke-WebRequest -Uri "https://auroraoss.com/downloads/AuroraStore/Release/AuroraStore-4.8.5.apk" -OutFile $partial -UseBasicParsing
                    Move-Item -LiteralPath $partial -Destination $tmp -Force
                } finally {
                    if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath $partial -Force }
                }
            }
            $tmp
        }
        Write-Host "Installing Aurora Store..."
        $previousProfile = $env:GESHER_PROFILE
        $previousPortable = $env:GESHER_PORTABLE
        try {
            $env:GESHER_PROFILE = $ProfileRoot
            & (Join-Path $RuntimeDir "gesher-app.ps1") install "$storeTarget"
            if ($LASTEXITCODE -ne 0) { throw "Aurora Store installation failed (exit $LASTEXITCODE)." }
        } finally {
            $env:GESHER_PROFILE = $previousProfile
            $env:GESHER_PORTABLE = $previousPortable
        }
    }
if ($Disable -and $Remove) { throw (Get-GesherText 'microg_choose') }
if (($Disable -or $Remove) -and ($GmsCoreApk -or $CompanionApk -or $GsfProxyApk -or
        $Release -or $StoreApk -or $AutoDownload -or $InstallStore -or $StoreOnly)) {
    throw (Get-GesherText 'microg_no_files')
}
if ($StoreOnly -or ($InstallStore -and -not $AutoDownload -and -not $GmsCoreApk -and
        -not $CompanionApk -and -not $GsfProxyApk)) { Install-AuroraStore; return }
if ($Disable) {
    if (Test-Path -LiteralPath $marker) { Remove-Item -LiteralPath $marker }
    Write-Host (Get-GesherText 'microg_disabled')
    return
}
# Replacing mapped APK contents can invalidate the verified identity. Require the
# device to be stopped, and stage complete verified files before changing slots.
$ready = Join-Path $ProfileRoot 'data/system/gesher-device.ready'
if (Test-Path -LiteralPath $ready) {
    $serverId = 0
    if ([int]::TryParse((Get-Content -LiteralPath $ready -Raw).Trim(), [ref] $serverId)) {
        if (Get-Process -Id $serverId -ErrorAction SilentlyContinue) {
            throw (Get-GesherText 'microg_stop')
        }
    }
}
if ($Remove) {
    # Disable first: a failure below leaves microG off, never half-enabled. The release
    # record goes last, so an interrupted removal is still visible and rerunning finishes it.
    if (Test-Path -LiteralPath $marker) { Remove-Item -LiteralPath $marker -Force }
    $releaseFile = Join-Path $ProfileRoot 'microg.release'
    foreach ($package in $packages) {
        # Only known filenames; never recursively remove application/account data.
        foreach ($name in 'base.apk', 'base.apk.new') {
            $file = Join-Path $ProfileRoot "system/priv-app/$package/$name"
            # Published addon code is read-only.
            if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file -Force }
        }
        # The window icon com.gesher.app.shell.AppShell wrote for the staged addon, and its
        # folder once empty (an installed update's shortcut record is gesher-app's).
        $shell = Join-Path $ProfileRoot "data/data/$package/gesher-shell"
        $icon = Join-Path $shell 'icon.ico'
        if (-not (Test-Path -LiteralPath (Join-Path $shell 'shortcut.properties')) -and
                (Test-Path -LiteralPath $icon -PathType Leaf)) {
            Remove-Item -LiteralPath $icon
            if (-not @(Get-ChildItem -LiteralPath $shell -Force).Count) { Remove-Item -LiteralPath $shell }
        }
        # Libraries startup extracted from these APKs; only regular .so files in
        # plain (non-reparse) directories, and those directories only once empty.
        $libRoot = Join-Path $ProfileRoot "system/priv-app/$package/lib"
        if ((Test-Path -LiteralPath $libRoot -PathType Container) -and
                -not ((Get-Item -LiteralPath $libRoot -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            foreach ($isa in 'x86_64', 'arm64') {
                $libDir = Join-Path $libRoot $isa
                if (-not (Test-Path -LiteralPath $libDir -PathType Container)) { continue }
                if ((Get-Item -LiteralPath $libDir -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { continue }
                Get-ChildItem -LiteralPath $libDir -Filter '*.so' -File -Force |
                    Where-Object { -not ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) } |
                    Remove-Item -Force
                if (-not @(Get-ChildItem -LiteralPath $libDir -Force).Count) { Remove-Item -LiteralPath $libDir }
            }
            if (-not @(Get-ChildItem -LiteralPath $libRoot -Force).Count) { Remove-Item -LiteralPath $libRoot }
        }
    }
    if (Test-Path -LiteralPath $releaseFile) { Remove-Item -LiteralPath $releaseFile -Force }
    Write-Host (Get-GesherText 'microg_removed')
    return
}
# Publishes a download only once it is complete: a stopped or failed download
# leaves no file that a later run would take as already downloaded.
function Save-MicrogDownload([string] $Uri, [string] $Target) {
    $partial = "$Target.partial"
    try {
        Invoke-WebRequest -Uri $Uri -OutFile $partial -UseBasicParsing
        Move-Item -LiteralPath $partial -Destination $Target -Force
    } finally {
        if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath $partial -Force }
    }
}
if ($AutoDownload) {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $downloadDir = Join-Path $downloadRoot "gesher-microg-downloads"
    New-Item -ItemType Directory -Force -Path $downloadDir | Out-Null
    if (-not $GmsCoreApk) {
        $gmsTarget = Join-Path $downloadDir 'com.google.android.gms.apk'
        if (-not (Test-Path $gmsTarget)) {
            Write-Host "Downloading official microG Services (GmsCore)..."
            Save-MicrogDownload "https://github.com/microg/GmsCore/releases/download/v0.3.17.252432/com.google.android.gms-252432034.apk" $gmsTarget
        }
        $GmsCoreApk = $gmsTarget
    }
    if (-not $CompanionApk) {
        $vendingTarget = Join-Path $downloadDir 'com.android.vending.apk'
        if (-not (Test-Path $vendingTarget)) {
            Write-Host "Downloading official microG Companion..."
            Save-MicrogDownload "https://github.com/microg/GmsCore/releases/download/v0.3.17.252432/com.android.vending-84022634.apk" $vendingTarget
        }
        $CompanionApk = $vendingTarget
    }
    if (-not $GsfProxyApk) {
        $gsfTarget = Join-Path $downloadDir 'com.google.android.gsf.apk'
        if (-not (Test-Path $gsfTarget)) {
            Write-Host "Downloading official GsfProxy..."
            Save-MicrogDownload "https://github.com/microg/GsfProxy/releases/download/v0.1.0/GsfProxy.apk" $gsfTarget
        }
        $GsfProxyApk = $gsfTarget
    }
}
if (-not $GmsCoreApk) { throw (Get-GesherText 'microg_pass_apk') }
$entries = @(
    @{ Package = $packages[0]; Source = $GmsCoreApk },
    @{ Package = $packages[1]; Source = $CompanionApk },
    @{ Package = $packages[2]; Source = $GsfProxyApk }
) | Where-Object { $_.Source }
foreach ($entry in $entries) {
    if (-not (Test-Path -LiteralPath $entry.Source -PathType Leaf)) {
        throw (Get-GesherText 'microg_missing' @($entry.Source))
    }
    $entry.Source = (Resolve-Path -LiteralPath $entry.Source).ProviderPath
}
$runtimeFilesHelper = Join-Path $RuntimeDir 'gesher-runtime-files.ps1'
if (-not (Test-Path -LiteralPath $runtimeFilesHelper -PathType Leaf)) {
    $runtimeFilesHelper = Join-Path $scriptRoot 'gesher-runtime-files.ps1'
}
. $runtimeFilesHelper
$runtimeDrive = [IO.Path]::GetPathRoot($RuntimeDir).TrimEnd('\').TrimEnd(':')
function AndroidPath([string] $path) {
    return ConvertTo-GesherAndroidPath -Path ([IO.Path]::GetFullPath($path)) -BaseDrive $runtimeDrive
}
$dalvikvm = Join-Path $RuntimeDir 'dalvikvm.exe'
if (-not (Test-Path -LiteralPath $dalvikvm)) {
    throw (Get-GesherText 'microg_runtime')
}
# Only public runtime data needed to start the offline APK verifier. Child-only
# environment variables keep the calling shell's profile/UID unchanged.
foreach ($dir in 'system', 'art', 'data', 'i18n/etc/icu') {
    New-Item -ItemType Directory -Force (Join-Path $ProfileRoot $dir) | Out-Null
}
$icu = @(Get-ChildItem -LiteralPath $RuntimeDir -Filter 'icudt*l.dat')
if ($icu.Count -ne 1) { throw (Get-GesherText 'microg_icu') }
$icuTarget = Join-Path $ProfileRoot "i18n/etc/icu/$($icu[0].Name)"
if (-not (Test-Path -LiteralPath $icuTarget) -or (Get-Item $icuTarget).Length -ne $icu[0].Length) {
    Copy-Item -LiteralPath $icu[0].FullName -Destination $icuTarget -Force
}
$bcp = (('core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app') |
    ForEach-Object { AndroidPath (Join-Path $RuntimeDir "$_.jar") }) -join ':'
$staged = @()
try {
    foreach ($entry in $entries) {
        $slot = Join-Path $ProfileRoot "system/priv-app/$($entry.Package)"
        New-Item -ItemType Directory -Force -Path $slot | Out-Null
        $temp = Join-Path $slot 'base.apk.new'
        Copy-Item -LiteralPath $entry.Source -Destination $temp -Force
        $staged += $temp
        (Get-Item -LiteralPath $temp).IsReadOnly = $true
        $arguments = @("-Xbootclasspath:$bcp", "-Ximage:$(AndroidPath (Join-Path $RuntimeDir 'framework/boot.art'))",
            '-Xusejit:false', 'com.gesher.server.MicrogAddons',
            'verify', $entry.Package, (AndroidPath $temp))
        $psi = [Diagnostics.ProcessStartInfo]::new($dalvikvm)
        $psi.Arguments = ($arguments | ForEach-Object { '"' + $_ + '"' }) -join ' '
        $psi.WorkingDirectory = $RuntimeDir
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.EnvironmentVariables['ANDROID_ROOT'] = AndroidPath "$ProfileRoot/system"
        $psi.EnvironmentVariables['ANDROID_ART_ROOT'] = AndroidPath "$ProfileRoot/art"
        $psi.EnvironmentVariables['ANDROID_DATA'] = AndroidPath "$ProfileRoot/data"
        $psi.EnvironmentVariables['GESHER_PROFILE'] = $ProfileRoot
        $psi.EnvironmentVariables['GESHER_PORTABLE'] = if ($portableRoot) { '1' } else { '0' }
        $psi.EnvironmentVariables['ANDROID_I18N_ROOT'] = AndroidPath "$ProfileRoot/i18n"
        $psi.EnvironmentVariables['ANDROID_TZDATA_ROOT'] = AndroidPath "$RuntimeDir/tzdata"
        $process = [Diagnostics.Process]::Start($psi)
        try {
            $output = $process.StandardOutput.ReadToEndAsync()
            $errors = $process.StandardError.ReadToEndAsync()
            if (-not $process.WaitForExit(120000)) {
                $process.Kill()
                $process.WaitForExit()
                throw (Get-GesherText 'microg_timeout')
            }
            $stdout = $output.GetAwaiter().GetResult()
            $stderr = $errors.GetAwaiter().GetResult()
            if ($process.ExitCode -ne 0 -or -not $stdout.Contains("Verified official microG addon: $($entry.Package)")) {
                throw (Get-GesherText 'microg_verify_failed' @($entry.Package, $stderr))
            }
            Write-Host (Get-GesherText 'microg_verified' @($entry.Package))
        } finally { $process.Dispose() }
    }
    foreach ($entry in $entries) {
        $slot = Join-Path $ProfileRoot "system/priv-app/$($entry.Package)"
        Move-Item -LiteralPath (Join-Path $slot 'base.apk.new') -Destination (Join-Path $slot 'base.apk') -Force
    }
    Set-Content -LiteralPath $marker -Value 'official-microg-v1' -Encoding ASCII
    # The release Setup compares to offer a microG update (gesher.iss
    # MicrogRelease): the one -AutoDownload fetches when no APK was passed, or
    # the -Release Setup gives for its own downloads; otherwise unknown.
    $releaseFile = Join-Path $ProfileRoot 'microg.release'
    $passed = @('GmsCoreApk', 'CompanionApk', 'GsfProxyApk' |
        Where-Object { $PSBoundParameters.ContainsKey($_) }).Count
    $stagedRelease = if ($Release) { $Release }
        elseif ($AutoDownload -and -not $passed) { 'v0.3.17.252432' }
    if ($stagedRelease) {
        Set-Content -LiteralPath $releaseFile -Value $stagedRelease -Encoding ASCII
    } elseif (Test-Path -LiteralPath $releaseFile) {
        Remove-Item -LiteralPath $releaseFile
    }

    Initialize-MicrogDefaults $ProfileRoot



} finally {
    foreach ($temp in $staged) {
        if (Test-Path -LiteralPath $temp) { Remove-Item -LiteralPath $temp -Force }
    }
}
if ($InstallStore) { Install-AuroraStore }
Write-Host (Get-GesherText 'microg_staged')
Write-Host (Get-GesherText 'microg_settings')
