# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Window layout, the device/microG/store views, the busy state and the live refresh of the dashboard.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

function Update-PanelWindowLayout {
    if ($script:AndroidPage -and $script:AndroidPage -ne 'legacy') { return }
    # A short or scaled display can scroll the complete dashboard. Its app list
    # keeps a useful viewport rather than being squeezed behind the update and camera cards.
    $panelLayout.Height = [Math]::Max(740, $panelScroll.ActualHeight - 48)
    # The cards above the applications scroll on their own rather than squeeze the
    # applications below their minimum; the splitter moves between these bounds and
    # never stretches the cards past their own height into empty space.
    if ($upperCardsRow -and $upperCards -and $upperCards.ActualHeight -gt 0) {
        $rows = $panelLayout.RowDefinitions
        $room = $panelLayout.Height - $rows[0].ActualHeight - $rows[2].ActualHeight - $rows[4].ActualHeight - $rows[3].MinHeight
        $room = [Math]::Max(0, $room)
        $upperCardsRow.MaxHeight = [Math]::Min($upperCards.ActualHeight, $room)
        # An auto-sized row would clip its cards without a scroll bar; bounding the
        # viewer itself lets it measure against the room it really has.
        if ($upperCardsScroll) { $upperCardsScroll.MaxHeight = $room }
    }
}

function Set-Busy([bool] $busy, [string] $msg = '') {
    # While an action runs (including its nested MessageBox loops) live refresh stays out of the way;
    # every action ends with a full Refresh-Dashboard before it clears the busy state.
    $script:IsBusy = $busy
    $btnToggleDevice.IsEnabled = -not $busy
    $servicesCards.IsEnabled = -not $busy
    $applicationsSection.IsEnabled = -not $busy
    $window.AllowDrop = -not $busy
    $btnInstallUpdate.IsEnabled = -not $busy
    $btnReopenPanel.IsEnabled = -not $busy
    if ($busy) {
        $activityBar.Visibility = [System.Windows.Visibility]::Visible
        $activityBar.IsIndeterminate = $true
        $statusMessage.Text = if ($msg) { $msg } else { Get-GesherText 'cp_status_working' }
    } else {
        $activityBar.Visibility = [System.Windows.Visibility]::Hidden
        $activityBar.IsIndeterminate = $false
        $statusMessage.Text = if ($msg) { $msg } else { Get-GesherText 'cp_status_ready' }
    }
}

# Each Update-* part redraws its controls only when the state it shows actually changed.
function Update-DeviceView([bool] $deviceRunning) {
    if ($script:ViewState.Device -eq $deviceRunning) { return }
    $script:ViewState.Device = $deviceRunning
    if ($deviceRunning) {
        $deviceIndicator.Background = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#146C2E')
        $deviceStatusText.Text = Get-GesherText 'cp_device_running'
        $btnToggleDevice.Content = Get-GesherText 'cp_btn_stop'
    } else {
        $deviceIndicator.Background = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#74777F')
        $deviceStatusText.Text = Get-GesherText 'cp_device_stopped'
        $btnToggleDevice.Content = Get-GesherText 'cp_btn_start'
    }
}

function Update-MicrogView([string] $microgStatus) {
    if ($script:ViewState.Microg -eq $microgStatus) { return }
    $script:ViewState.Microg = $microgStatus
    if ($microgStatus -eq 'active') {
        $microgBadge.Background = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#E9F5E9')
        $microgBadgeText.Foreground = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#146C2E')
        $microgBadgeText.Text = Get-GesherText 'cp_microg_enabled'
        $btnEnableMicrog.Visibility = [System.Windows.Visibility]::Collapsed
        $btnGoogleLogin.Visibility = [System.Windows.Visibility]::Visible
        $btnMicrogSettings.Visibility = [System.Windows.Visibility]::Visible
        $btnManageAccounts.Visibility = [System.Windows.Visibility]::Visible
        $btnDisableMicrog.Visibility = [System.Windows.Visibility]::Visible
    } else {
        $microgBadge.Background = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#EEF1F8')
        $microgBadgeText.Foreground = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#44474E')
        $staged = $microgStatus -eq 'staged'
        $microgBadgeText.Text = if ($staged) { Get-GesherText 'cp_microg_staged' } else { Get-GesherText 'cp_microg_disabled' }
        $btnEnableMicrog.Visibility = if ($staged) { [System.Windows.Visibility]::Collapsed } else { [System.Windows.Visibility]::Visible }
        $btnGoogleLogin.Visibility = [System.Windows.Visibility]::Collapsed
        $btnMicrogSettings.Visibility = [System.Windows.Visibility]::Collapsed
        $btnManageAccounts.Visibility = [System.Windows.Visibility]::Collapsed
        $btnDisableMicrog.Visibility = if ($staged) { [System.Windows.Visibility]::Visible } else { [System.Windows.Visibility]::Collapsed }
    }
}

function Update-StoreView($installed) {
    $hasStore = [bool]($installed | Where-Object { $_.Package -eq 'com.aurora.store' })
    if ($script:ViewState.Store -eq $hasStore) { return }
    $script:ViewState.Store = $hasStore
    if ($hasStore) {
        $storeBadge.Background = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#E9F5E9')
        $storeBadgeText.Foreground = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#146C2E')
        $storeBadgeText.Text = Get-GesherText 'cp_store_installed'
        $btnInstallStore.Visibility = [System.Windows.Visibility]::Collapsed
        $btnOpenStore.Visibility = [System.Windows.Visibility]::Visible
    } else {
        $storeBadge.Background = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#EEF1F8')
        $storeBadgeText.Foreground = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#44474E')
        $storeBadgeText.Text = Get-GesherText 'cp_store_not_installed'
        $btnInstallStore.Visibility = [System.Windows.Visibility]::Visible
        $btnOpenStore.Visibility = [System.Windows.Visibility]::Collapsed
    }
}

# Full re-evaluation; used at load, after every panel action and when live refresh sees a change.
function Refresh-Dashboard {
    # Subscribe before the first snapshot. Only the setup notification already covered
    # by that snapshot may be ignored; changes during the read must remain dirty.
    if ($script:MetadataMonitor -and $script:MetadataMonitor.WatcherCount -eq 0) {
        Update-PanelMetadataWatch
        if ($script:MetadataMonitor.WatcherCount -gt 0) {
            $script:LiveState.IgnoreChangedGeneration = $script:MetadataMonitor.Generation
        }
    }
    $generation = if ($script:MetadataMonitor) { $script:MetadataMonitor.Generation } else { 0 }
    # State and per-path app stamps precede their reads so visible recovery also
    # notices changes during a read when no notification arrives. App paths are
    # discovered by this refresh, so serialize the captured stamps only after
    # discovery instead of comparing the previous view's path set with the new one.
    $stateStamp = Get-StateStamp
    $appReadStamps = @{}
    # A transient read/render failure must leave a retry pending even when the files have
    # stopped changing. Commit the observed stamps only after the whole refresh succeeds.
    if (-not $script:LiveState.PendingSince) { Request-PanelMetadataRefresh }
    Update-DeviceView (Get-DeviceStatus)
    Update-MicrogView (Get-MicrogStatus)
    if (Get-Command Update-CameraView -ErrorAction SilentlyContinue) { Update-CameraView }
    if (Get-Command Update-PcStorageView -ErrorAction SilentlyContinue) { Update-PcStorageView }
    $installed = Get-InstalledApps $appReadStamps
    Update-StoreView $installed
    Update-AppsView $installed $appReadStamps
    $appsStamp = Get-AppFilesStamp $appReadStamps
    Update-PanelMetadataWatch
    if ($null -eq $script:LiveState.Stamp -and -not (Test-PanelMetadataVisible)) {
        $script:LiveState.InitialShowPending = $true
    }
    $script:LiveState.Stamp = $stateStamp
    $script:LiveState.AppsStamp = $appsStamp
    $script:LiveState.RecoveryAt = [DateTime]::UtcNow.AddMilliseconds($script:LiveRefreshRecoveryMs)
    # Do not acknowledge an event arriving during the read or a watch replacement gap.
    if ($script:MetadataMonitor -and $script:MetadataMonitor.Generation -ne $generation) {
        Request-PanelMetadataRefresh
    } else { $script:LiveState.PendingSince = $null; $script:LiveState.PendingFirst = $null }
}

# Always release the action guard: a transient refresh failure is retried by the timer.
function Complete-DashboardAction {
    try { Refresh-Dashboard } finally { Set-Busy $false }
}

# The shared UI heartbeat still services activation, actions and update progress.
# Metadata uses debounced notifications plus visible-only missed-event recovery.
# A hidden/minimized view does no periodic file/PID/icon scans, even when marked dirty.
$script:LiveRefreshIntervalMs = 500
$script:LiveRefreshDebounceMs = 400
$script:LiveRefreshMaximumDelayMs = 2000
$script:LiveRefreshRecoveryMs = 5000

function Invoke-LiveRefreshTick {
    $live = $script:LiveState
    $live.Tick++
    if (-not (Test-PanelMetadataVisible)) { $live.WasVisible = $false; return }
    if ($script:IsBusy) { return }
    if (-not $live.WasVisible) {
        $live.WasVisible = $true
        Refresh-Dashboard
        return
    }
    $live.InitialShowPending = $false
    $now = [DateTime]::UtcNow
    if (-not $live.RecoveryAt -or $now -ge $live.RecoveryAt) {
        $live.RecoveryAt = $now.AddMilliseconds($script:LiveRefreshRecoveryMs)
        $stamp = Get-StateStamp
        $appsStamp = Get-AppFilesStamp
        Update-DeviceView (Get-DeviceStatus)
        if (($stamp -ne $live.Stamp -or $appsStamp -ne $live.AppsStamp) -and -not $live.PendingSince) {
            Request-PanelMetadataRefresh
        }
        if ($script:MetadataMonitor -and -not $script:MetadataMonitor.Healthy) { Update-PanelMetadataWatch }
    }
    if ($live.PendingSince -and (($now - $live.PendingSince).TotalMilliseconds -ge $script:LiveRefreshDebounceMs -or
            ($live.PendingFirst -and ($now - $live.PendingFirst).TotalMilliseconds -ge $script:LiveRefreshMaximumDelayMs))) {
        Refresh-Dashboard
    }
}

function Invoke-PanelHeartbeat {
    if ($script:ActionState.Closed) { return }
    try { Complete-PanelAction } catch { }
    try { Complete-PanelActionClose } catch { }
    if ($script:ActionState.Closed) { return }
    try { Clear-PanelSpecialAccessWorkers } catch { }
    try { Invoke-PanelRequest } catch { }
    try { Invoke-PanelUpdateTick } catch {
        Set-PanelUpdateStatus 'cp_update_check_failed' @() $_.Exception.Message
        Update-PanelUpdateView
    }
    try { Invoke-LiveRefreshTick } catch { }
}
