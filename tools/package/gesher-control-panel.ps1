# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Gesher Control Center (לוח הבקרה של גשר) - GUI Dashboard for apps and Google Play services.

$ErrorActionPreference = 'Stop'
$here = if ($PSScriptRoot) { $PSScriptRoot } elseif ($MyInvocation.MyCommand.Path) { Split-Path -Parent $MyInvocation.MyCommand.Path } else { (Resolve-Path (Join-Path $PWD 'tools/package')).Path }
. (Join-Path $here 'gesher-runtime-files.ps1')
$root = Set-GesherProfileEnvironment $here
$script:PublicShellRoot = Join-Path $root 'public-shell'

# One Control Center. A second start (the Start menu again, or an app's "App info", which
# the system server answers by writing the package here and opening the panel:
# ControlCenter.java) signals the open panel, which comes to the front and takes the
# request on its live-refresh timer, and exits. The mutex is only a name (never owned);
# a panel closes its handles as its window closes, so a start right after that opens a
# new one. "Reopen" after an update starts the new version while the old one is still
# open: GESHER_PANEL_REOPEN lets that start through.
$script:PanelReopen = ($env:GESHER_PANEL_REOPEN -eq '1')
Remove-Item Env:GESHER_PANEL_REOPEN -ErrorAction SilentlyContinue
$script:PanelInstanceCreated = $false
$panelName = Get-GesherControlPanelName $root
$script:PanelInstance = [System.Threading.Mutex]::new($false, $panelName, [ref] $script:PanelInstanceCreated)
$script:PanelShowEvent = [System.Threading.EventWaitHandle]::new($false, [System.Threading.EventResetMode]::AutoReset, ($panelName + '.Show'))
if (-not $script:PanelInstanceCreated -and -not $script:PanelReopen) {
    $null = $script:PanelShowEvent.Set()
    exit 0
}

Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase, System.Drawing

# Set explicit AppUserModelID so Windows taskbar groups under Gesher instead of PowerShell host
try {
    . (Join-Path $here 'gesher-panel-native.ps1')
    [Gesher.Win32ShellGroup]::SetCurrentProcessExplicitAppUserModelID("Gesher.ControlPanel")
} catch { }

. (Join-Path $here 'gesher-ui.ps1')
. (Join-Path $here 'gesher-update.ps1')
. (Join-Path $here 'gesher-panel-view.ps1')
. (Join-Path $here 'gesher-android-host.ps1')
$script:UpdateDirectory = Join-Path $root 'updates'
# Legacy single-file requests are imported for an older running server.
$script:PanelRequestFile = Join-Path $root 'data/system/control-panel-request'
$script:PanelRequestsDir = Join-Path $root 'data/system/control-panel-requests'
# Requests waiting for their result: one file per token, holding the package (ControlCenter.java).
$script:PanelResultsDir = Join-Path $root 'data/system/control-panel-results'
# The package whose details are shown for a request: a new request never replaces its tokens.
$script:PanelShowingFile = Join-Path $root 'data/system/control-panel-showing'
$script:PanelLogFile = Join-Path $root 'logs/control-panel.log'
# Apps whose tasks are windows of their own (ADR 0088; AppWindows.java): separate.<package>=true.
$script:AppWindowsFile = Join-Path $root 'data/system/app-windows.properties'
# Gesher's own proxy (ProxySetting.java, docs/network.md): proxy=<every app>, proxy.<package>=<one app>.
$script:ProxyFile = Join-Path $root 'data/system/proxy.properties'
# Gesher's camera settings: image_picker_fallback=true.
$script:CameraFile = Join-Path $root 'data/system/camera.properties'
# Gesher's PC non-system storage settings: pc_storage_enabled=true|false, pc_drives=D,E,...
$script:PcStorageFile = Join-Path $root 'data/system/pc-storage.properties'
# The installed private runtime keeps these settings and requests; the panel reads a local cache.
. (Join-Path $here 'gesher-panel-private-desktop.ps1')

$isHe = ($script:GesherUiLanguage -eq 'he')
$flowDirection = if ($isHe) { 'RightToLeft' } else { 'LeftToRight' }

# What the dashboard currently shows ($null = never drawn) and the live-refresh bookkeeping.
# Hashtables are mutated in place so event handlers never need to assign script-scope variables.
$script:IsBusy = $false
$script:ActionState = @{ Worker = $null; Completing = $false; Closed = $false; CloseRequested = $false; Message = '' }
$script:ViewState = @{ Device = $null; Microg = $null; Store = $null; AppsSignature = $null; AppFiles = @(); Icons = @{}; AppItems = @() }
$script:LiveState = @{ Stamp = $null; AppsStamp = $null; PendingSince = $null; PendingFirst = $null; Tick = 0; WasVisible = $false; RecoveryAt = $null }
$script:MetadataMonitor = $null
$script:UpdatingCameraView = $false
$script:UpdatingPcStorageView = $false

# Saved settings, runtime state and the installed apps.
. (Join-Path $here 'gesher-panel-logs.ps1')
. (Join-Path $here 'gesher-panel-preferences.ps1')
. (Join-Path $here 'gesher-panel-proxy.ps1')
. (Join-Path $here 'gesher-panel-runtime.ps1')
. (Join-Path $here 'gesher-panel-metadata.ps1')
. (Join-Path $here 'gesher-panel-apps.ps1')

# Build WPF Window in XAML
$window = New-PanelView 'dashboard' @{ PanelFlowDirection = [System.Windows.FlowDirection]$flowDirection }
$window.MaxHeight = [System.Windows.SystemParameters]::WorkArea.Height
$window.MinHeight = [Math]::Min($window.MinHeight, $window.MaxHeight)
$window.Height = [Math]::Min($window.Height, $window.MaxHeight)
# Launch as a portrait-shaped Android phone. Do not scale a 920px dashboard.
$window.Width = [Math]::Min($window.Width, [Math]::Min(412, [System.Windows.SystemParameters]::WorkArea.Width))
$window.MinWidth = [Math]::Min($window.MinWidth, $window.Width)
$window.MinHeight = [Math]::Min($window.MinHeight, $window.Height)

function Get-PanelWindowIcon([string] $path) {
    $stream = [IO.File]::OpenRead($path)
    try {
        $icon = [System.Windows.Media.Imaging.BitmapFrame]::Create($stream,
            [System.Windows.Media.Imaging.BitmapCreateOptions]::None,
            [System.Windows.Media.Imaging.BitmapCacheOption]::OnLoad)
        $icon.Freeze()
        return $icon
    } finally { $stream.Dispose() }
}

# Load the icon completely: setup must be able to replace it while this panel
# monitors the installer. The Uri overload would retain an on-demand file stream.
$icoFile = Join-Path $here 'gesher.ico'
if (Test-Path -LiteralPath $icoFile) {
    try {
        $window.Icon = Get-PanelWindowIcon $icoFile
    } catch { }
}

# Control references
$deviceIndicator = $window.FindName('DeviceIndicator')
$deviceStatusText = $window.FindName('DeviceStatusText')
$btnToggleDevice = $window.FindName('BtnToggleDevice')
$microgBadge = $window.FindName('MicrogBadge')
$microgBadgeText = $window.FindName('MicrogBadgeText')
$btnEnableMicrog = $window.FindName('BtnEnableMicrog')
$btnGoogleLogin = $window.FindName('BtnGoogleLogin')
$btnMicrogSettings = $window.FindName('BtnMicrogSettings')
$btnManageAccounts = $window.FindName('BtnManageAccounts')
$btnDisableMicrog = $window.FindName('BtnDisableMicrog')
$storeBadge = $window.FindName('StoreBadge')
$storeBadgeText = $window.FindName('StoreBadgeText')
$btnInstallStore = $window.FindName('BtnInstallStore')
$btnOpenStore = $window.FindName('BtnOpenStore')
$btnInstallApk = $window.FindName('BtnInstallApk')
$appsList = $window.FindName('AppsList')
$statusMessage = $window.FindName('StatusMessage')
$activityBar = $window.FindName('ActivityBar')
$servicesCards = $window.FindName('ServicesCards')
$applicationsSection = $window.FindName('ApplicationsSection')
$btnProxyAll = $window.FindName('BtnProxyAll')
$updateVersionText = $window.FindName('UpdateVersionText')
$updateStatusText = $window.FindName('UpdateStatusText')
$automaticUpdateChecks = $window.FindName('AutomaticUpdateChecks')
$cameraImagePickerFallback = $window.FindName('CameraImagePickerFallback')
$pcStorageEnabled = $window.FindName('PcStorageEnabled')
$pcStorageDrivesPanel = $window.FindName('PcStorageDrivesPanel')
$btnCheckUpdate = $window.FindName('BtnCheckUpdate')
$btnInstallUpdate = $window.FindName('BtnInstallUpdate')
$btnCancelUpdate = $window.FindName('BtnCancelUpdate')
$btnUpdateNotes = $window.FindName('BtnUpdateNotes')
$btnReopenPanel = $window.FindName('BtnReopenPanel')
$updateProgress = $window.FindName('UpdateProgress')
$panelScroll = $window.FindName('PanelScroll')
$panelLayout = $window.FindName('PanelLayout')
$upperCardsRow = $window.FindName('UpperCardsRow')
$upperCards = $window.FindName('UpperCards')
$upperCardsScroll = $window.FindName('UpperCardsScroll')
$appsSplitter = $window.FindName('AppsSplitter')
$script:AppSearchView = @{
    Box = $window.FindName('AppSearch')
    Placeholder = $window.FindName('AppSearchPlaceholder')
    Clear = $window.FindName('BtnClearAppSearch')
    NoMatches = $window.FindName('AppSearchNoMatches')
}

# The dashboard views, App Info requests from Android, dialogs, updates and the
# camera and storage screens.
. (Join-Path $here 'gesher-panel-refresh.ps1')
. (Join-Path $here 'gesher-panel-access.ps1')
. (Join-Path $here 'gesher-panel-requests.ps1')
. (Join-Path $here 'gesher-panel-dialogs.ps1')
. (Join-Path $here 'gesher-panel-updates.ps1')
. (Join-Path $here 'gesher-panel-camera.ps1')
. (Join-Path $here 'gesher-panel-storage.ps1')
$btnUpdateNotes.Add_Click({
    try {
        if ($script:UpdateState.Release) { Start-Process -FilePath $script:UpdateState.Release.Url }
    } catch { Set-PanelUpdateStatus 'cp_update_notes_failed' @() $_.Exception.Message; Update-PanelUpdateView }
})
$btnReopenPanel.Add_Click({
    try {
        # This panel is still open as the new one starts: let it through (one panel).
        $env:GESHER_PANEL_REOPEN = '1'
        try {
            Start-Process -FilePath (Join-Path $here 'gesher-launch.exe') -ArgumentList 'control-panel' -WindowStyle Hidden
        } finally { Remove-Item Env:GESHER_PANEL_REOPEN -ErrorAction SilentlyContinue }
        $window.Close()
    } catch { Set-PanelUpdateStatus 'cp_update_reopen_failed' @() $_.Exception.Message; Update-PanelUpdateView }
})
$window.Add_SizeChanged({ Update-PanelWindowLayout })
$upperCards.Add_SizeChanged({ Update-PanelWindowLayout })
# Double-clicking the splitter gives the cards their own height again.
$appsSplitter.Add_MouseDoubleClick({ $upperCardsRow.Height = [System.Windows.GridLength]::Auto })
$script:AppSearchView.Box.Add_TextChanged({ Update-AppsFilter })
$script:AppSearchView.Box.Add_PreviewKeyDown({
    param($sender, $e)
    if ($e.Key -eq [System.Windows.Input.Key]::Escape -and $sender.Text) {
        $sender.Clear()
        $e.Handled = $true
    }
})
$script:AppSearchView.Clear.Add_Click({
    $script:AppSearchView.Box.Clear()
    [void]$script:AppSearchView.Box.Focus()
})
$window.Add_ContentRendered({
    Update-PanelWindowLayout
    Start-PanelUpdateCheck -Automatic
    try { Invoke-PanelRequest } catch { }
})

# Toggle device handler
$btnToggleDevice.Add_Click({
    if ($script:IsBusy) { return }
    $command = if (Get-DeviceStatus) { 'shutdown' } else { 'start' }
    [void](Start-PanelAction 'Device' @{ Command = $command })
})

# microG Handlers
$btnEnableMicrog.Add_Click({
    [void](Start-PanelAction 'Microg' @{ Enable = $true } (Get-GesherText 'cp_staging'))
})

$btnGoogleLogin.Add_Click({
    if ($script:IsBusy) { return }
    Start-Process -FilePath (Join-Path $here 'gesher-launch.exe') -ArgumentList 'launch', 'com.google.android.gms' -WindowStyle Hidden
})

$btnMicrogSettings.Add_Click({
    if ($script:IsBusy) { return }
    Start-Process -FilePath (Join-Path $here 'gesher-launch.exe') -ArgumentList 'launch', 'com.google.android.gms' -WindowStyle Hidden
})

# Accounts, runtime actions, installing apps, per-app actions and support.
. (Join-Path $here 'gesher-panel-accounts.ps1')
. (Join-Path $here 'gesher-panel-background-actions.ps1')
. (Join-Path $here 'gesher-panel-install.ps1')
. (Join-Path $here 'gesher-panel-app-actions.ps1')
. (Join-Path $here 'gesher-panel-support.ps1')

# Attach click events through visual tree dispatcher
$appsList.AddHandler([System.Windows.Controls.Button]::ClickEvent, [System.Windows.RoutedEventHandler]{
    param($sender, $e)
    $box = $e.OriginalSource -as [System.Windows.Controls.CheckBox]
    if ($box -and $box.Tag) {
        try { Set-AppSeparateWindows ([string]$box.Tag) ([bool]$box.IsChecked) } catch { }
        return
    }
    $btn = $e.OriginalSource -as [System.Windows.Controls.Button]
    if ($btn -and $btn.Tag) {
        $pkg = [string]$btn.Tag
        if ($btn.Name -eq 'AndroidAppInfoRow') {
            & $script:OnAppDetails $pkg
            $e.Handled = $true
            return
        }
        if ($btn.Content -eq (Get-GesherText 'cp_btn_launch')) {
            & $script:OnAppLaunch $pkg
        } elseif ($btn.Content -eq (Get-GesherText 'cp_btn_app_info')) {
            & $script:OnAppDetails $pkg
        } elseif ($btn.Content -eq (Get-GesherText 'cp_btn_app_isolation')) {
            Show-AppIsolationMenu $btn $pkg
        } elseif ($btn.Content -eq (Get-GesherText 'cp_btn_uninstall')) {
            & $script:OnAppUninstall $pkg
        } elseif ($btn.Content -eq (Get-GesherText 'cp_btn_proxy')) {
            & $script:OnAppProxy $pkg
        }
    }
})

# Live refresh: reflect devices started/stopped, apps installed and microG toggled outside the panel.
# Handler failures (e.g. a file mid-rewrite) are dropped; the next tick or activation retries.
$script:LiveTimer = [System.Windows.Threading.DispatcherTimer]::new()
$script:LiveTimer.Interval = [TimeSpan]::FromMilliseconds($script:LiveRefreshIntervalMs)
$script:LiveTimer.Add_Tick({ Invoke-PanelHeartbeat })
Initialize-PanelMetadata
$window.Add_Closing({
    param($sender, $event)
    # A running operation: ask whether to stop it (the window closes once it has).
    if (-not (Test-PanelActionClose)) { $event.Cancel = $true; Confirm-PanelActionStop; return }
    # Finish or cancel the separate setup wizard before closing its progress view.
    # Checking and downloading can always be cancelled by closing this window.
    Complete-PanelUpdateInstallation
    if ($script:UpdateState.Installer -or $script:UpdateState.Phase -eq 'Installing') {
        $event.Cancel = $true
        Set-PanelUpdateStatus 'cp_update_finish_setup'
        Update-PanelUpdateView
    }
})
$window.Add_Closed({
    $script:ActionState.Closed = $true
    if ($script:InlineAppInfoState) { $script:InlineAppInfoState.Frame.Continue = $false }
    Close-PanelUpdates
    $script:LiveTimer.Stop()
    # Free the single-panel name now, not after the update worker drains: a start right
    # after this window closed opens a new panel instead of signalling this one.
    try { $script:PanelShowEvent.Dispose() } catch { }
    try { $script:PanelInstance.Dispose() } catch { }
    $script:PanelShowEvent = $null
})

# The Android shell: navigation, the status bar and recent apps.
. (Join-Path $here 'gesher-panel-navigation.ps1')
. (Join-Path $here 'gesher-panel-status.ps1')
. (Join-Path $here 'gesher-panel-recents.ps1')

$homeApps.AddHandler([System.Windows.Controls.Button]::ClickEvent,
    [System.Windows.RoutedEventHandler]{
        param($sender,$e)
        $button = $e.OriginalSource -as [System.Windows.Controls.Button]
        if (-not $button -or -not $button.Tag) { return }
        $pkg = [string]$button.Tag
        if ($pkg -eq '__gesher_settings__') {
            Show-AndroidScreen 'settings'
            $e.Handled = $true
        } elseif ($pkg -cmatch '\A[A-Za-z_][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)+\z') {
            & $script:OnAppLaunch $pkg
            $e.Handled = $true
        }
    })
($window.FindName('AndroidGestureHome')).Add_Click({ Show-AndroidScreen 'home' })
($window.FindName('AndroidNavBack')).Add_Click({ Go-AndroidBack })
# Android mirrors the back navigation glyph in right-to-left locales.
if ($isHe) {
    $backGlyph = $window.FindName('AndroidNavBackGlyph')
    if ($backGlyph) { $backGlyph.RenderTransform = [System.Windows.Media.ScaleTransform]::new(-1, 1) }
}
($window.FindName('AndroidNavRecents')).Add_Click({
    if ($script:AndroidPage -eq 'recents') {
        Show-AndroidScreen $script:AndroidPageBeforeRecents
    } else { Show-AndroidScreen 'recents' }
})
($window.FindName('AndroidSettingsBack')).Add_Click({ Go-AndroidBack })
($window.FindName('AndroidAppsSeeAll')).Add_Click({ Show-AndroidScreen 'allapps' })
($window.FindName('AndroidAppsInstall')).Add_Click({
    if (-not $script:IsBusy) {
        $btnInstallApk.RaiseEvent([System.Windows.RoutedEventArgs]::new(
            [System.Windows.Controls.Primitives.ButtonBase]::ClickEvent))
    }
})
($window.FindName('AndroidAppsNetwork')).Add_Click({
    if (-not $script:IsBusy) {
        $btnProxyAll.RaiseEvent([System.Windows.RoutedEventArgs]::new(
            [System.Windows.Controls.Primitives.ButtonBase]::ClickEvent))
    }
})
foreach ($route in $script:AndroidRoutes) {
    ($window.FindName("SettingsNav$($route.Id)")).Add_Click({
        param($sender,$e)
        Show-AndroidScreen ([string]$sender.Tag)
    })
}
$homeClearSearch.Add_Click({ $homeSearch.Clear(); [void]$homeSearch.Focus() })
$settingsClearSearch.Add_Click({ $settingsSearch.Clear(); [void]$settingsSearch.Focus() })
$homeSearch.Add_TextChanged({ Update-AndroidHomeApps })
$settingsSearch.Add_TextChanged({ Update-AndroidSettingsSearch })

# Notification, battery percentage and Bluetooth settings.
. (Join-Path $here 'gesher-panel-device-settings.ps1')
# Settings > Device > NFC reader: the user's reader markings and the offer to mark one.
. (Join-Path $here 'gesher-panel-nfc.ps1')

$window.Add_PreviewKeyDown({
    param($sender,$e)
    if ($e.Key -ne [System.Windows.Input.Key]::Escape) { return }
    $focused = [System.Windows.Input.Keyboard]::FocusedElement
    if ($focused -is [System.Windows.Controls.TextBox]) {
        # Android back from a search field clears the query first. Other text
        # inputs retain their edits, preserving native WPF text editing.
        if ($focused -eq $homeSearch -or $focused -eq $settingsSearch -or
            $focused -eq $script:AppSearchView.Box) {
            if ($focused.Text) {
                $focused.Clear()
                $e.Handled = $true
                return
            }
            [void][System.Windows.Input.Keyboard]::ClearFocus()
        } else {
            return
        }
    }
    if ($script:AndroidPage -eq 'home' -and -not $script:InlineAppInfoState) { return }
    Go-AndroidBack
    $e.Handled = $true
})
Update-AndroidHomeApps
Update-AndroidClock
Show-AndroidScreen 'home'
$script:LiveTimer.Add_Tick({
    if ($window.IsVisible -and $window.WindowState -ne 'Minimized') { Update-AndroidClock }
    if ($script:AndroidPage -eq 'recents' -and [DateTime]::UtcNow -ge $script:AndroidRecentRefreshAt) {
        Update-AndroidRecentApps
    }
})

# Initial load
Refresh-Dashboard
$script:LiveTimer.Start()
try { $window.ShowDialog() | Out-Null }
finally {
    $script:LiveTimer.Stop()
    Complete-PanelVisitReportsOnExit
    Close-PanelMetadata
    Close-PanelUpdates
    # The window is already closed. Drain the cooperatively cancelled, bounded
    # request here so the worker can delete partial files before its runspace ends.
    # EndInvoke is never allowed to wait on the live WPF dispatcher.
    Complete-PanelUpdateWorker -Wait
    if ($script:UpdateState.Installer) { $script:UpdateState.Installer.Dispose() }
}
