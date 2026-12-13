param(
    [Parameter(Mandatory)][string]$Dir,
    [Parameter(Mandatory)][string]$Name,
    [switch]$WithoutBroker,
    [switch]$NativePeerName
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
if ($NativePeerName -and (!$WithoutBroker -or $Name -cne 'linger_contract')) {
    throw 'The native peer-name oracle is only valid for the explicit brokerless linger fixture'
}
$Dir = (Resolve-Path -LiteralPath $Dir).Path
$previousKey = $env:GESHER_BINDER
$broker = $null
# Keep the private path short enough for the real Windows AF_UNIX pathname
# bound after caller-side absolute resolution. Each invocation still has its
# own unpredictable directory, broker and owned process tree.
$fixtureDir = Join-Path ([IO.Path]::GetTempPath()) ('gr-' + [Guid]::NewGuid().ToString('N').Substring(0, 16))
[void][IO.Directory]::CreateDirectory($fixtureDir)
Push-Location -LiteralPath $fixtureDir
try {
    if ($WithoutBroker) {
        Remove-Item Env:GESHER_BINDER -ErrorAction SilentlyContinue
    } else {
        $env:GESHER_BINDER = 'unix-rights-' + [Guid]::NewGuid().ToString('N')
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class UnixRightsPipe {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool WaitNamedPipe(string name, uint milliseconds);
}
'@
        $broker = Start-Process -FilePath (Join-Path $Dir 'binderd.exe') -ArgumentList $env:GESHER_BINDER -NoNewWindow -PassThru
        $null = $broker.Handle
        $pipe = '\\.\pipe\gesher-binder-' + $env:GESHER_BINDER
        $ready = $false
        $deadline = [Diagnostics.Stopwatch]::StartNew()
        while ($deadline.ElapsedMilliseconds -lt 10000 -and !$broker.HasExited) {
            if ([UnixRightsPipe]::WaitNamedPipe($pipe, 100)) { $ready = $true; break }
            Start-Sleep -Milliseconds 20
        }
        if (!$ready) { throw 'The isolated broker did not publish its named pipe' }
    }
    $fixtureArguments = @()
    if ($NativePeerName) { $fixtureArguments += '--windows-native-peer-name' }
    & (Join-Path $Dir ($Name + '.exe')) @fixtureArguments
    $code = $LASTEXITCODE
    if ($code -ne 0) { throw "Fixture $Name failed with exit $code" }
    if ($null -ne $broker -and $broker.HasExited) {
        throw "The isolated broker exited during fixture $Name"
    }
    Write-Host "UNIX_RIGHTS_FIXTURE_SUCCESS name=$Name broker=$(!$WithoutBroker)"
} finally {
    if ($null -ne $broker) {
        if (!$broker.HasExited) {
            $broker.Kill()
            if (!$broker.WaitForExit(5000)) { throw 'The owned broker did not exit after termination' }
        }
        $broker.Dispose()
    }
    $env:GESHER_BINDER = $previousKey
    Pop-Location
    Remove-Item -LiteralPath $fixtureDir -Recurse -Force
}
