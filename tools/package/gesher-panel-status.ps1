# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The status bar: the PC's real battery, network and Bluetooth state.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

$script:AndroidHostPrefs = Get-AndroidUiPreferences $root
$script:AndroidHostSnapshot = $null
$script:AndroidHostLastRead = [DateTime]::MinValue

function Update-AndroidHostIndicators([switch]$Force) {
    $now = [DateTime]::Now
    if (-not $Force -and ($now - $script:AndroidHostLastRead).TotalSeconds -lt 12) { return }
    $script:AndroidHostLastRead = $now
    try { $snap = Get-AndroidHostSnapshot }
    catch {
        Write-PanelLog "android host status: $($_.Exception.Message)"
        return
    }
    $script:AndroidHostSnapshot = $snap
    $batteryRoot = $window.FindName('AndroidBatteryRoot')
    $batteryDetail = $window.FindName('AndroidBatteryDetailPercent')
    $batteryStatus = $window.FindName('AndroidBatteryDetailStatus')
    if ($snap.BatteryAvailable) {
        $batteryRoot.Visibility = 'Visible'
        $window.FindName('AndroidBatteryFill').Width = 17.0 * ($snap.BatteryPercent / 100.0)
        $window.FindName('AndroidBatteryPercent').Text = "$($snap.BatteryPercent)%"
        $window.FindName('AndroidBatteryPercent').Visibility =
            if ($script:AndroidHostPrefs.ShowBatteryPercent) { 'Visible' } else { 'Collapsed' }
        $window.FindName('AndroidChargingGlyph').Visibility =
            if ($snap.Charging) { 'Visible' } else { 'Collapsed' }
        $batteryDetail.Text = "$($snap.BatteryPercent)%"
        $batteryStatus.Text = Get-GesherText $(if ($snap.Charging) { 'android_battery_charging' } elseif ($snap.PluggedIn) { 'android_battery_plugged' } else { 'android_battery_discharging' })
    } else {
        $batteryRoot.Visibility = 'Collapsed'
        $batteryDetail.Text = '—'
        $batteryStatus.Text = Get-GesherText 'android_battery_no_battery'
    }
    $wifiIcon = $window.FindName('AndroidWiFiIcon')
    $ethernetIcon = $window.FindName('AndroidEthernetIcon')
    $offlineIcon = $window.FindName('AndroidOfflineIcon')
    $wifiIcon.Visibility = if ($snap.Network -eq 'wifi') { 'Visible' } else { 'Collapsed' }
    $ethernetIcon.Visibility = if ($snap.Network -eq 'ethernet') { 'Visible' } else { 'Collapsed' }
    $offlineIcon.Visibility = if ($snap.Network -eq 'offline') { 'Visible' } else { 'Collapsed' }
    if ($snap.Network -eq 'wifi') {
        # The number of illuminated arcs follows the actual WLAN signal quality.
        $window.FindName('AndroidWifiHigh').Opacity = if ($snap.WifiSignal -ge 67) { 1.0 } else { 0.2 }
        $window.FindName('AndroidWifiMid').Opacity = if ($snap.WifiSignal -ge 34) { 1.0 } else { 0.2 }
        $window.FindName('AndroidWifiLow').Opacity = 1.0
        $wifiIcon.ToolTip = "Wi-Fi: $($snap.WifiSignal)%"
    }
    $bluetoothStatus = $window.FindName('AndroidBluetoothStatus')
    $bluetoothStatus.Text = Get-GesherText $(if ($snap.BluetoothRadio) { 'android_bluetooth_available' } else { 'android_bluetooth_no_radio' })
}
