# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# What a user can do with one app: launch, App Info, uninstall, its proxy and its isolation.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# Per-app Launch and Uninstall handlers (invoked via event binding or code behind)
$script:OnAppLaunch = {
    param($pkg)
    if ($script:IsBusy) { return }
    Start-Process -FilePath (Join-Path $here 'gesher-launch.exe') -ArgumentList 'launch', $pkg -WindowStyle Hidden
}

# Standalone Android App Info UI; existing special access remains functional.
. (Join-Path $here 'gesher-android-appinfo.ps1')
# A WPF routed click must never let an App Info fault terminate the entire
# Control Center. Record the detailed failure and show a non-fatal error popup.
function Invoke-PanelAppInfoSafely([string]$pkg) {
    if ($script:IsBusy -or $script:ShowingAppInfo) { return }
    $script:ShowingAppInfo = $true
    try {
        Show-AndroidAppInfoWindow $pkg -Inline
    } catch {
        $failure = $_
        Write-PanelLog "Android App Info failed for '$pkg': $($failure | Out-String)"
        try {
            Show-ModernMessageDialog -Title (Get-GesherText 'android_app_settings') -Message (
                (Get-GesherText 'android_app_info_open_error') + [Environment]::NewLine +
                [string]$failure.Exception.Message
            ) -IsError $true
        } catch {
            Write-PanelLog "Android App Info error dialog also failed: $($_.Exception)"
        }
    } finally {
        $script:ShowingAppInfo = $false
    }
}
$script:OnAppDetails = {
    param($pkg)
    Invoke-PanelAppInfoSafely ([string]$pkg)
}

$script:OnAppUninstall = {
    param($pkg)
    if ($script:IsBusy) { return }
    $item = $script:ViewState.AppItems | Where-Object { $_.Package -eq $pkg } | Select-Object -First 1
    $label = if ($item -and $item.Label) { $item.Label } else { $pkg }
    $iconImage = if ($item) { $item.IconImage } else { $null }
    Set-Busy $true
    try { $confirmed = Show-UninstallConfirmDialog -pkg $pkg -label $label -iconImage $iconImage }
    finally { Set-Busy $false }
    if ($confirmed) {
        [void](Start-PanelAction 'Uninstall' @{ Package = [string]$pkg; Label = [string]$label })
    }
}

# Install right-click context actions after both existing action handlers are ready.
. (Join-Path $here 'gesher-app-context-menu.ps1')

$script:OnAppProxy = {
    param($pkg)
    if ($script:IsBusy) { return }
    $item = $appsList.ItemsSource | Where-Object { $_.Package -eq $pkg } | Select-Object -First 1
    $label = if ($item -and $item.Label) { $item.Label } else { $pkg }
    if (Show-ProxyDialog -pkg $pkg -label $label) {
        Refresh-Dashboard
        $statusMessage.Text = Get-GesherText 'cp_proxy_saved'
    }
}

$btnProxyAll.Add_Click({
    if ($script:IsBusy) { return }
    if (Show-ProxyDialog) { $statusMessage.Text = Get-GesherText 'cp_proxy_saved' }
})

# The isolation choices of the installed private runtime (gesher-app.ps1 app-isolation).
function Show-AppIsolationMenu($button, [string] $pkg) {
    if ($script:IsBusy) { return }
    $menu = [System.Windows.Controls.ContextMenu]::new()
    $menu.PlacementTarget = $button
    $menu.Style = $window.FindResource('GesherAppContextMenu')
    $menu.FlowDirection = $window.FlowDirection
    foreach ($option in @(
        @{Text = 'cp_app_isolation_restore'; Mode = 'isolated'},
        @{Text = 'cp_app_isolation_unisolated'; Mode = 'unisolated'}
    )) {
        $item = [System.Windows.Controls.MenuItem]::new()
        $item.Style = $window.FindResource('GesherAppContextMenuItem')
        $item.Header = Get-GesherText $option.Text
        $item.Tag = @{ Package = $pkg; Mode = $option.Mode }
        $item.Add_Click({
            param($sender, $event)
            [void](Start-PanelAction 'AppIsolation' $sender.Tag)
        })
        [void]$menu.Items.Add($item)
    }
    $menu.IsOpen = $true
}
