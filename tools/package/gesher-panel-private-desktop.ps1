# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The installed private runtime (gesher-app.exe): its device status, the commands that change
# its desktop settings, and the local cache of its settings and App Info requests the panel reads.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

$script:PrivateDesktop = Test-Path -LiteralPath (Join-Path $here 'gesher-app.exe') -PathType Leaf
if ($script:PrivateDesktop) {
    $script:DesktopCache = Join-Path $script:PublicShellRoot 'desktop'
    $script:AppWindowsFile = Join-Path $script:DesktopCache 'app-windows.properties'
    $script:ProxyFile = Join-Path $script:DesktopCache 'proxy.properties'
    $script:CameraFile = Join-Path $script:DesktopCache 'camera.properties'
    $script:PcStorageFile = Join-Path $script:DesktopCache 'pc-storage.properties'
    $script:PanelRequestsDir = Join-Path $script:DesktopCache 'requests'
    $script:PanelResultsDir = Join-Path $script:DesktopCache 'legacy-results'
    $script:PanelShowingFile = Join-Path $script:DesktopCache 'showing'
    $script:PanelRequestFile = Join-Path $script:DesktopCache 'legacy-request'
}
function Invoke-PrivateDesktopCommand([string[]] $Arguments) {
    $result = & (Join-Path $here 'gesher-app.exe') @Arguments 2>$null
    if ($LASTEXITCODE -ne 0) { throw "Private desktop command failed ($LASTEXITCODE)" }
    return $result
}
$script:PrivateMicrogLoaded = $null
function Sync-PrivateDesktopState {
    $script:PrivateMicrogLoaded = $null
    if (-not $script:PrivateDesktop) { return }
    $status = Get-PrivateDeviceStatus
    if ($status -eq 'stopped') { return }
    $script:PrivateMicrogLoaded = $false
    if ($status -ne 'ready') { return }
    try {
        $records = @(Invoke-PrivateDesktopCommand @('desktop-state'))
        [void][IO.Directory]::CreateDirectory($script:PanelRequestsDir)
        foreach ($record in $records) {
            $fields = $record -split "`t", 2
            if ($fields.Count -ne 2) { continue }
            $name = $fields[0]
            if ($name -ceq 'microg') {
                $script:PrivateMicrogLoaded = $fields[1] -ceq 'MQ=='
                continue
            }
            if ($name -in @('camera.properties', 'pc-storage.properties', 'app-windows.properties', 'proxy.properties')) {
                $path = Join-Path $script:DesktopCache $name
            } elseif ($name -cmatch '\Arequest/([0-9]{19}-(?:host-)?[0-9a-f]{32}\.request)\z') {
                $path = Join-Path $script:PanelRequestsDir $Matches[1]
            } else { continue }
            $bytes = [Convert]::FromBase64String($fields[1])
            $same = (Test-Path -LiteralPath $path) -and
                [Convert]::ToBase64String([IO.File]::ReadAllBytes($path)) -ceq $fields[1]
            if (-not $same) {
                $temp = $path + '.native-cache.tmp'
                [IO.File]::WriteAllBytes($temp, $bytes)
                Move-Item -LiteralPath $temp -Destination $path -Force
            }
        }
    } catch { Write-PanelLog "desktop state: $($_.Exception.Message)" }
}
function Get-PrivateDeviceStatus {
    $native = Join-Path $here 'gesher-app.exe'
    if (-not (Test-Path -LiteralPath $native -PathType Leaf)) { return $null }
    try {
        $reply = (& $native status 2>$null | Out-String).Trim()
        if ($LASTEXITCODE -eq 0 -and $reply -in @('ready', 'stopped')) { return $reply }
    } catch { }
    return $null
}
