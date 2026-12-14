# SPDX-License-Identifier: Apache-2.0
# Runs the signed AndroidKeyStore fixture on a disposable copy of a prepared Gesher
# runtime and requires every KeySpecCases check to pass.
param(
    [Parameter(Mandatory)] [string] $PortableApp,
    [Parameter(Mandatory)] [string] $Apk
)

$ErrorActionPreference = 'Stop'
$source = (Resolve-Path -LiteralPath $PortableApp).Path
$apkSource = (Resolve-Path -LiteralPath $Apk).Path
if (!(Test-Path -LiteralPath (Join-Path $source 'gesher-app.cmd'))) {
    throw 'PortableApp must name the prepared runtime App directory'
}
$work = Join-Path $env:TEMP ('gesher-signed-keystore-' + [guid]::NewGuid().ToString('N'))
$runtime = Join-Path $work 'App'
$fixture = Join-Path $work 'keystore.apk'
New-Item -ItemType Directory -Path $work | Out-Null
Copy-Item -LiteralPath $source -Destination $runtime -Recurse
Copy-Item -LiteralPath $apkSource -Destination $fixture
New-Item -ItemType File -Path (Join-Path $work 'portable.marker') | Out-Null
$package = 'com.gesher.keystore'
$launcher = Join-Path $runtime 'gesher-app.cmd'
$profile = Join-Path $work 'profile'
$logs = Join-Path $profile 'logs'
$log = Join-Path $logs "$package.log"
$serverLog = Join-Path $logs 'system_server.log'
. (Join-Path $PSScriptRoot '../../windows/shell/PrivateRuntimeLogs.ps1')
$environment = @{
    GESHER_PROFILE = $profile
    GESHER_LOGS = $null
    GESHER_IDLE_TIMEOUT = '120'
    GESHER_LOCALES = 'en-US'
}
"Owned fixture work directory $work"
Get-FileHash -LiteralPath $fixture,(Join-Path $runtime 'gesher-app.jar'),(Join-Path $runtime 'dalvikvm.exe')
$previous = @{}
Push-Location $work
foreach ($name in $environment.Keys) {
    $previous[$name] = [Environment]::GetEnvironmentVariable($name)
    [Environment]::SetEnvironmentVariable($name, $environment[$name])
}

function Invoke-Launcher([string] $Command, [string] $Label, [int] $Seconds = 120) {
    $out = Join-Path $work "$Label.out"
    $err = Join-Path $work "$Label.err"
    $arguments = '/d /s /c ""' + $launcher + '" ' + $Command + '"'
    $process = Start-Process $env:ComSpec -ArgumentList $arguments -PassThru -NoNewWindow -RedirectStandardOutput $out -RedirectStandardError $err
    try {
        $null = $process.Handle
        if (!$process.WaitForExit($Seconds * 1000)) {
            & taskkill.exe /pid $process.Id /T /F | Out-Null
            throw "Timed out waiting for $Label"
        }
        if ($process.ExitCode -ne 0) {
            throw "$Label exited $($process.ExitCode)"
        }
    } catch {
        Get-Content -LiteralPath $out,$err -Tail 30 -ErrorAction SilentlyContinue | Write-Host
        Write-GesherPrivateOperatorFailureForTest $profile
        throw
    } finally {
        $process.Dispose()
    }
}

try {
    Invoke-Launcher ('install "' + $fixture + '"') 'install'
    $log = Get-GesherPrivateAppLogForTest $package $profile
    $serverLog = Join-Path (Get-GesherPrivateRealmForTest $profile) 'logs\system_server.log'
    Invoke-Launcher "launch $package --headless --keep-task --detach" 'launch'
    $deadline = [DateTime]::UtcNow.AddSeconds(120)
    $text = ''
    do {
        if (Test-Path -LiteralPath $log) { $text = Get-Content -LiteralPath $log -Raw }
        if ($text -match 'S04 \d+/\d+ checks passed') { break }
        Start-Sleep -Milliseconds 250
    } while ([DateTime]::UtcNow -lt $deadline)
    ($text -split "`n" | Where-Object { $_ -match 'S04 ' }) -join "`n"
    $summary = [regex]::Match($text, 'S04 (\d+)/(\d+) checks passed')
    if (!$summary.Success) { throw 'The keystore fixture did not finish its checks' }
    if ($summary.Groups[1].Value -ne $summary.Groups[2].Value -or $text -match 'S04 \S+ FAIL') {
        throw 'The keystore fixture reported failed checks'
    }
    'Windows signed AndroidKeyStore checks verified'
} catch {
    Write-GesherPrivateOperatorFailureForTest $profile
    if (Test-Path -LiteralPath $serverLog) { Get-Content -LiteralPath $serverLog -Tail 60 | Write-Host }
    throw
} finally {
    try {
        Invoke-Launcher 'shutdown' 'shutdown' 45
    } finally {
        foreach ($name in $previous.Keys) { [Environment]::SetEnvironmentVariable($name, $previous[$name]) }
        Pop-Location
    }
}
