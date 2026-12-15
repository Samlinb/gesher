# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Android runtime and microG state as the Control Center shows it.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# Helper to query device running state
function Get-DeviceStatus {
    $private = Get-PrivateDeviceStatus
    if ($private) { return $private -eq 'ready' }
    # The ready file can outlive a crashed device, so the recorded system_server PID must be alive.
    $ready = Join-Path $root 'data/system/gesher-device.ready'
    if (Test-Path -LiteralPath $ready) {
        $text = $null
        try { $text = [string](Get-Content -LiteralPath $ready -Raw -ErrorAction Stop) } catch {
            # The device is rewriting the file; keep the last state shown rather than flicker.
            return [bool]$script:ViewState.Device
        }
        $serverId = 0
        if ([int]::TryParse($text.Trim(), [ref] $serverId)) {
            $p = Get-Process -Id $serverId -ErrorAction SilentlyContinue
            if ($p) {
                try {
                    if ($script:MetadataMonitor) { $script:MetadataMonitor.SetProcess($serverId) }
                } catch { } finally { $p.Dispose() }
                return $true
            }
        }
    }
    try { if ($script:MetadataMonitor) { $script:MetadataMonitor.SetProcess(0) } } catch { }
    return $false
}

# Helper to query microG enabled state
function Get-MicrogStatus {
    if ($script:PrivateDesktop -and $null -ne $script:PrivateMicrogLoaded) {
        if ($script:PrivateMicrogLoaded) { return 'active' }
        return 'inactive'
    }
    # While stopped, show the configuration for the next boot.
    $marker = Join-Path $root 'microg.enabled'
    $gmsApk = Join-Path $root 'system/priv-app/com.google.android.gms/base.apk'
    if ((Test-Path -LiteralPath $marker) -and (Test-Path -LiteralPath $gmsApk)) {
        if ($script:PrivateDesktop) { return 'staged' }
        return 'active'
    }
    return 'inactive'
}
