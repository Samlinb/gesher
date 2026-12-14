# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# CI runs elevated: inspect the actual protected realm without publishing its
# private logs or paths through an ordinary desktop command.
. (Join-Path $PSScriptRoot 'PrivateRuntimeLogs.ps1')
$privateSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$emptyProfileHash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([byte[]]@())).ToLowerInvariant()
$script:PrivateRealm = Join-Path $env:ProgramData "Gesher Protected Android/$privateSid/desktop-$emptyProfileHash"
$privateData = Join-Path $script:PrivateRealm data
$device = Join-Path $privateData system/gesher-device
function Get-PrivateAppLog([string] $Package) {
    $files = @(Get-ChildItem -Path (Join-Path $script:PrivateRealm "logs/$Package.*.log*") -ErrorAction SilentlyContinue)
    if (-not $files.Count) { return '' }
    Get-Content -LiteralPath $files.FullName -ErrorAction SilentlyContinue | Out-String
}
function Add-PrivateLaunchEvidence([string] $Output) {
    $receipt = [regex]::Match($Output, '(?m)^launched\t([A-Za-z0-9_.]+)\t')
    if ($receipt.Success) { return $Output + (Get-PrivateAppLog $receipt.Groups[1].Value) }
    return $Output
}
function Get-PrivateOperatorLog {
    $file = Get-ChildItem -Path (Join-Path $script:PrivateRealm 'logs/operator.*.log') -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
    if ($file) { Get-Content -Raw -LiteralPath $file.FullName -ErrorAction SilentlyContinue }
}
function Invoke-InstalledGesher {
    $output = & "$app/gesher-app.cmd" @args 2>&1 | Out-String
    $code = $LASTEXITCODE
    Add-PrivateLaunchEvidence $output
    if ($code -ne 0) {
        Write-GesherPrivateOperatorFailureForTest ''
        Get-PrivateOperatorLog
    }
    $global:LASTEXITCODE = $code
}
function Get-InstalledUiLog {
    (Get-Content -Raw $uiLog -ErrorAction SilentlyContinue) + (Get-PrivateAppLog com.gesher.uiapp) +
        (Get-Content -Raw (Join-Path $script:PrivateRealm logs/system_server.log*) -ErrorAction SilentlyContinue | Out-String)
}
