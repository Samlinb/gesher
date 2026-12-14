# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Recent apps: the visible Gesher app windows.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# Recent apps are *real visible Gesher windows*, not a simulated task list.
# Validate the installation-specific executable on every activate/close request.
function Get-AndroidRuntimePath {
    $pf = if ($env:ProgramW6432) { $env:ProgramW6432 } else { $env:ProgramFiles }
    if ($script:PrivateDesktop -and $pf) {
        $protected = Join-Path $pf 'Gesher Raw USB Broker\runtime\dalvikvm.exe'
        if ([IO.File]::Exists($protected)) { return $protected }
    }
    return Join-Path $here 'dalvikvm.exe'
}
function Update-AndroidRecentApps {
    try {
        $expected = Get-AndroidRuntimePath
        $items = @([Gesher.PanelAndroidTasks]::ListWindows($expected))
        $window.FindName('AndroidRecentWindows').ItemsSource = $items
        $window.FindName('AndroidRecentEmpty').Visibility =
            if ($items.Count) { 'Collapsed' } else { 'Visible' }
    } catch {
        Write-PanelLog "Android recent windows: $($_.Exception.Message)"
        $window.FindName('AndroidRecentWindows').ItemsSource = @()
        $window.FindName('AndroidRecentEmpty').Visibility = 'Visible'
    }
    $script:AndroidRecentRefreshAt = [DateTime]::UtcNow.AddSeconds(3)
}

$window.FindName('AndroidRecentWindows').AddHandler(
    [System.Windows.Controls.Button]::ClickEvent, [System.Windows.RoutedEventHandler]{
        param($sender, $event)
        $btn = $event.OriginalSource -as [System.Windows.Controls.Button]
        if (-not $btn -or -not $btn.Tag) { return }
        $expected = Get-AndroidRuntimePath
        try {
            if ($btn.Name -eq 'AndroidRecentClose') {
                if (-not [Gesher.PanelAndroidTasks]::CloseWindow($btn.Tag,$expected)) {
                    Show-ModernMessageDialog -Title (Get-GesherText 'android_recents') -Message (Get-GesherText 'android_recent_action_failed') -IsError $true
                }
                Update-AndroidRecentApps
                $event.Handled = $true
            } elseif ($btn.Name -eq 'AndroidRecentActivate') {
                if (-not [Gesher.PanelAndroidTasks]::ActivateWindow($btn.Tag,$expected)) {
                    Show-ModernMessageDialog -Title (Get-GesherText 'android_recents') -Message (Get-GesherText 'android_recent_action_failed') -IsError $true
                }
                $event.Handled = $true
            }
        } catch { Write-PanelLog "Android recent window action: $($_.Exception.Message)" }
    })
