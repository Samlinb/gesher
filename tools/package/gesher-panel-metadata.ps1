# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Change detection: file stamps of the runtime state and the metadata watch while the window is visible.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# Cheap change detection: length and write time of the files the dashboard derives its state from.
# Notifications normally trigger refresh. These UI-thread stamps recover missed events only
# while the panel is visible; native/.NET callbacks never execute PowerShell off the dispatcher.
function Get-FileStamp([string] $path, [hashtable] $ReadStamps = $null) {
    if ($null -ne $ReadStamps -and $ReadStamps.ContainsKey($path)) { return $ReadStamps[$path] }
    $stamp = '-'
    try {
        $info = [System.IO.FileInfo]::new($path)
        if ($info.Exists) { $stamp = "$($info.Length):$($info.LastWriteTimeUtc.Ticks)" }
    } catch { }
    if ($null -ne $ReadStamps) { $ReadStamps[$path] = $stamp }
    return $stamp
}

function Get-StateStamp {
    Sync-PrivateDesktopState
    return (@(
        Get-PrivateDeviceStatus
        if ($script:PrivateDesktop) { $script:PrivateMicrogLoaded }
        Get-PublicAppStamp
        Get-FileStamp (Join-Path $root 'data/system/gesher-device.ready')
        Get-FileStamp (Join-Path $root 'data/system/packages.list')
        Get-FileStamp (Join-Path $root 'microg.enabled')
        Get-FileStamp (Join-Path $root 'system/priv-app/com.google.android.gms/base.apk')
        Get-FileStamp $script:AppWindowsFile
        Get-FileStamp $script:ProxyFile
        Get-FileStamp $script:CameraFile
        Get-FileStamp $script:PcStorageFile
    ) -join '|')
}

# Shortcut labels and icons are written after packages.list, so they are tracked separately.
function Get-AppFilesStamp([hashtable] $ReadStamps = $null) {
    return (@($script:ViewState.AppFiles | ForEach-Object {
        if ($null -eq $ReadStamps) { Get-FileStamp $_ }
        else {
            if (-not $ReadStamps.ContainsKey($_)) { throw "Application metadata was not captured before reading: $_" }
            $ReadStamps[$_]
        }
    }) -join '|')
}

function Test-PanelMetadataVisible {
    return $window.IsVisible -and $window.WindowState -ne 'Minimized'
}

function Request-PanelMetadataRefresh {
    # Called on the WPF dispatcher, including notifications marshalled by the monitor.
    $now = [DateTime]::UtcNow
    if (-not $script:LiveState.PendingFirst) { $script:LiveState.PendingFirst = $now }
    $script:LiveState.PendingSince = $now
}

function Update-PanelMetadataWatch {
    if (-not $script:MetadataMonitor) { return }
    $paths = @(
        (Join-Path $root 'data/system/gesher-device.ready')
        (Join-Path $root 'data/system/packages.list')
        (Join-Path $root 'microg.enabled')
        (Join-Path $root 'system/priv-app/com.google.android.gms/base.apk')
        $script:AppWindowsFile
        $script:ProxyFile
        $(if (-not [string]::IsNullOrEmpty($script:CameraFile)) { $script:CameraFile })
        $(if (-not [string]::IsNullOrEmpty($script:PcStorageFile)) { $script:PcStorageFile })
    ) + @($script:ViewState.AppFiles)
    $script:MetadataMonitor.SetFiles($root, [string[]]$paths)
}

function Invoke-PanelMetadataVisibilityChanged {
    if (-not (Test-PanelMetadataVisible)) {
        $script:LiveState.InitialShowPending = $false
        $script:LiveState.WasVisible = $false
        return
    }
    if ($script:LiveState.InitialShowPending) {
        $script:LiveState.WasVisible = $true
        return
    }
    # Restore resynchronizes even if the watcher overflowed or a directory was replaced.
    $script:LiveState.WasVisible = $false
    Request-PanelMetadataRefresh
}

function Invoke-PanelMetadataActivated {
    try {
        if ($script:LiveState.InitialShowPending -and (Test-PanelMetadataVisible)) {
            $script:LiveState.InitialShowPending = $false
            $script:LiveState.WasVisible = $true
            return
        }
        Invoke-PanelMetadataVisibilityChanged
        if (-not $script:IsBusy -and (Test-PanelMetadataVisible)) {
            $script:LiveState.WasVisible = $true
            Refresh-Dashboard
        }
    } catch { }
}

function Initialize-PanelMetadata {
    try {
        $context = [System.Windows.Threading.DispatcherSynchronizationContext]::new($window.Dispatcher,
            [System.Windows.Threading.DispatcherPriority]::Background)
        $script:MetadataMonitor = [Gesher.PanelChangeMonitor]::new($context)
        $script:MetadataMonitor.add_Changed({
            try {
                if ($null -ne $script:LiveState.IgnoreChangedGeneration) {
                    $ignored = $script:LiveState.IgnoreChangedGeneration
                    $script:LiveState.IgnoreChangedGeneration = $null
                    if ($script:MetadataMonitor -and $script:MetadataMonitor.Generation -eq $ignored) { return }
                }
                Request-PanelMetadataRefresh
            } catch { }
        })
    } catch { $script:MetadataMonitor = $null }
    $window.Add_StateChanged({ Invoke-PanelMetadataVisibilityChanged })
    $window.Add_IsVisibleChanged({ Invoke-PanelMetadataVisibilityChanged })
    $window.Add_Activated({ Invoke-PanelMetadataActivated })
    $window.Add_Closed({ Close-PanelMetadata })
}

function Close-PanelMetadata {
    if ($script:MetadataMonitor) {
        $script:MetadataMonitor.Dispose()
        $script:MetadataMonitor = $null
    }
}
