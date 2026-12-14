# Copyright (C) 2026 The Gesher Authors
# SPDX-License-Identifier: Apache-2.0
# UI and source contracts; live Android APK notification behavior requires a native runtime.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Add-Type -AssemblyName PresentationFramework,PresentationCore,WindowsBase
$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
# The production view loader merges the theme into the dashboard.
. (Join-Path $root 'tools/package/gesher-ui.ps1')
. (Join-Path $root 'tools/package/gesher-panel-view.ps1')
$window = New-PanelView 'dashboard' @{ PanelFlowDirection = [System.Windows.FlowDirection]::LeftToRight }
try {
    foreach ($name in @('AndroidHomePage','AndroidHomeApps','AndroidSettingsPage',
            'AndroidInlineAppInfo','AndroidBatteryPage','AndroidRecentAppsPage',
            'AndroidNotifyAndroid','AndroidNotifyWindows','AndroidNotificationsPage',
            'AndroidNotificationSettings','AndroidNotifyStyles','AndroidNotifyExplanation',
            'SettingsNavNotifications','AndroidNavBack','AndroidNavRecents','AndroidGestureHome')) {
        if (-not $window.FindName($name)) { throw "Missing Android view or notification control: $name" }
    }
    foreach ($name in @('AndroidNotifyWindows','AndroidNotifyAndroid')) {
        $choice = $window.FindName($name)
        if (-not ($choice -is [System.Windows.Controls.RadioButton]) -or
                $choice.GroupName -ne 'NotifyStyle') {
            throw "Notification appearance is not an exclusive Settings choice: $name"
        }
    }
    $panel = Get-ControlCenterSource (Join-Path $root 'tools/package/gesher-control-panel.ps1')
    foreach ($token in @("Key='notifications'; Id='Notifications'",
                         'Show-AndroidScreen ([string]$sender.Tag)',
                         "AndroidNotificationsPage",
                         'Software\Gesher\Notifications',
                         'RegistryValueKind]::DWord')) {
        if (-not $panel.Contains($token)) { throw "Notification UI event handling missing: $token" }
    }
    $catalog = [IO.File]::ReadAllText((Join-Path $root 'tools/package/ui-messages.json'),[Text.Encoding]::UTF8) | ConvertFrom-Json
    foreach ($key in @('android_notifications','android_notifications_windows',
                       'android_notifications_android','android_notifications_popup_style',
                       'android_notifications_note')) {
        $entry = $catalog.messages.PSObject.Properties[$key]
        if (-not $entry -or -not $entry.Value.en -or -not $entry.Value.he) {
            throw "Missing translation: $key"
        }
    }
    $manager = [IO.File]::ReadAllText((Join-Path $root 'app/java/com/gesher/server/NotificationManagerService.java'))
    $windowsHostSource = [IO.File]::ReadAllText((Join-Path $root 'app/java/com/gesher/server/WindowsHost.java'))
    $bridge = [IO.File]::ReadAllText((Join-Path $root 'compat/windows/notifications.cc'))
    $registration = [IO.File]::ReadAllText((Join-Path $root 'compat/devsvc/devsvc_natives.cc'))
    $header = [IO.File]::ReadAllText((Join-Path $root 'compat/windows/android_heads_up.h'))
    foreach ($method in 'AndroidHeadsUpEnabled','ShowAndroidHeadsUp','DismissAndroidHeadsUp','ClearAndroidHeadsUps') {
        $symbol = 'Java_com_gesher_server_WindowsHost_native' + $method
        if (-not $header.Contains($method + '(') -or -not $bridge.Contains($symbol + '(') -or
            -not $registration.Contains('GESHER_JNI_SYSV(' + $symbol + ')') -or
            -not $registration.Contains('{"native' + $method + '",')) {
            throw "Unregistered Android renderer method: $method"
        }
    }
    $renderer = [IO.File]::ReadAllText((Join-Path $root 'compat/windows/android_heads_up.cc'))
    $cmake = [IO.File]::ReadAllText((Join-Path $root 'compat/windows/windows.cmake'))
    foreach ($token in @('WindowsHost.androidHeadsUpEnabled()', 'suppressPopup || androidStyle',
                         'importance == NotificationManager.IMPORTANCE_LOW',
                         'FLAG_ONLY_ALERT_ONCE','"n|" + key',
                         'WindowsHost.showAndroidHeadsUp(')) {
        if (-not $manager.Contains($token)) { throw "Notification lifecycle missing: $token" }
    }
    foreach ($token in @('nativeShowAndroidHeadsUp','nativeDismissAndroidHeadsUp',
                         'nativeClearAndroidHeadsUps','nativeRemoveToastIfLaunch')) {
        if (-not $windowsHostSource.Contains($token)) { throw "WindowsHost interface missing: $token" }
    }
    foreach ($token in @('Java_com_gesher_server_WindowsHost_nativeShowAndroidHeadsUp',
                         'Java_com_gesher_server_WindowsHost_nativeDismissAndroidHeadsUp',
                         'Java_com_gesher_server_WindowsHost_nativeClearAndroidHeadsUps')) {
        if (-not $bridge.Contains($token)) { throw "Native JNI bridge missing: $token" }
    }
    foreach ($token in @('PopupStyle','gesher_toast_activated',
                         'WM_MOUSEACTIVATE','WS_EX_NOACTIVATE','SameKey(',
                         'GdiplusStartup','WM_TIMER','g_pending.erase(')) {
        if (-not $renderer.Contains($token)) { throw "Native display/cancel logic missing: $token" }
    }
    foreach ($token in @('android_heads_up.cc','gdiplus','-UNOGDI')) {
        if (-not $cmake.Contains($token)) { throw "Native renderer build input missing: $token" }
    }
    Write-Host 'PASS Android notification style Settings, localization, backend and cancellation contracts'
} finally {
    $window.Close()
}
