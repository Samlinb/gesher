# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Android shell: home screen, Settings destinations, the Back key and Settings search.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# Android launcher and Settings screens are initialized after all legacy events.
$script:AndroidPage = 'home'
$script:AndroidPageBeforeRecents = 'home'
$script:InlineAppInfoState = $null
$script:AndroidRecentRefreshAt = [DateTime]::MinValue
$homePage = $window.FindName('AndroidHomePage')
$settingsPage = $window.FindName('AndroidSettingsPage')
$homeApps = $window.FindName('AndroidHomeApps')
$homeEmpty = $window.FindName('AndroidNoApps')
$categoryList = $window.FindName('AndroidSettingsCategories')
$detailHost = $window.FindName('AndroidSettingsDetail')
$pageTitle = $window.FindName('AndroidSettingsPageTitle')
$settingsSearch = $window.FindName('AndroidSettingsSearch')
$settingsSearchHint = $window.FindName('AndroidSettingsSearchPlaceholder')
$settingsClearSearch = $window.FindName('AndroidSettingsClearSearch')
$settingsNoMatches = $window.FindName('AndroidSettingsNoMatches')
$settingsGeneralHeader = $window.FindName('AndroidSettingsGeneralHeader')
$settingsGeneralGroup = $window.FindName('AndroidSettingsGeneralGroup')
$settingsSystemHeader = $window.FindName('AndroidSettingsSystemHeader')
$settingsSystemGroup = $window.FindName('AndroidSettingsSystemGroup')
$appsOverview = $window.FindName('AndroidAppsOverview')
$androidAppsCount = $window.FindName('AndroidAppsCount')
$homeSearch = $window.FindName('AndroidHomeSearch')
$homeSearchHint = $window.FindName('AndroidHomeSearchHint')
$homeClearSearch = $window.FindName('AndroidHomeClearSearch')

$script:AndroidRoutes = @(
    @{ Key='device'; Id='Device'; Label='android_device'; Match='runtime device start stop nfc reader contactless מכשיר הפעלה קורא כרטיסים' },
    @{ Key='apps'; Id='Apps'; Label='android_all_apps'; Match='applications apps permissions אפליקציות הרשאות' },
    @{ Key='battery'; Id='Battery'; Label='android_battery'; Match='battery power percent charging סוללה טעינה אחוזים' },
    @{ Key='storage'; Id='Storage'; Label='cp_pc_storage_title'; Match='storage drives disks PC folders אחסון כוננים מחשב תיקיות' },
    @{ Key='notifications'; Id='Notifications'; Label='android_notifications'; Match='notification popup alerts heads up התראות קופצות הודעות' },
    @{ Key='bluetooth'; Id='Bluetooth'; Label='android_bluetooth'; Match='bluetooth paired wireless radio בלוטוס התקנים צימוד' },
    @{ Key='google'; Id='Google'; Label='android_google'; Match='microg google accounts גוגל חשבונות' },
    @{ Key='store'; Id='Store'; Label='android_store'; Match='aurora store חנות' },
    @{ Key='camera'; Id='Camera'; Label='android_camera'; Match='camera images מצלמה תמונות' },
    @{ Key='updates'; Id='Updates'; Label='android_updates'; Match='updates version עדכון גרסה' },
    @{ Key='about'; Id='About'; Label='android_about'; Match='about logs מידע יומנים' }
)

# The launcher is not a shortcut bar. Settings is an app icon alongside
# launchable Android packages. Unlaunchable packages stay in Settings > Apps.
function Update-AndroidHomeApps {
    if (-not $homeApps) { return }
    $installed = @($script:ViewState.AppItems | Where-Object {
        $_.LaunchVisibility -eq [System.Windows.Visibility]::Visible
    })
    $searchTerm = if ($homeSearch) { ([string]$homeSearch.Text).Trim() } else { '' }
    $launcherItems = [Collections.Generic.List[object]]::new()
    foreach ($app in $installed) {
        if (-not $searchTerm -or
            ([string]$app.Label).IndexOf($searchTerm,[StringComparison]::CurrentCultureIgnoreCase) -ge 0 -or
            ([string]$app.Package).IndexOf($searchTerm,[StringComparison]::CurrentCultureIgnoreCase) -ge 0) {
            $launcherItems.Add($app)
        }
    }
    $settingsApp = [PSCustomObject]@{
        Package = '__gesher_settings__'
        Label = (Get-GesherText 'android_settings')
        IconImage = $null
    }
    if (-not $searchTerm -or
        ([string]$settingsApp.Label).IndexOf($searchTerm,[StringComparison]::CurrentCultureIgnoreCase) -ge 0 -or
        'settings'.IndexOf($searchTerm,[StringComparison]::CurrentCultureIgnoreCase) -ge 0) {
        # Settings is pinned as the first app so it remains visible even
        # when many Android packages are installed.
        $launcherItems.Insert(0, $settingsApp)
    }
    $homeApps.ItemsSource = $launcherItems
    $homeEmpty.Visibility = if ($launcherItems.Count -eq 0) { 'Visible' } else { 'Collapsed' }
    $androidAppsCount.Text = ('{0} {1}' -f @($script:ViewState.AppItems).Count,
        (Get-GesherText 'android_apps_count_suffix'))
    $homeSearchHint.Visibility = if ($searchTerm) { 'Collapsed' } else { 'Visible' }
    if ($homeClearSearch) { $homeClearSearch.Visibility = if ($searchTerm) { 'Visible' } else { 'Collapsed' } }
}
function Update-AndroidClock {
    $now = [DateTime]::Now
    Update-AndroidHostIndicators
    $stamp = $now.ToString('yyyyMMddHHmm')
    if ($script:AndroidClockStamp -eq $stamp) { return }
    $script:AndroidClockStamp = $stamp
    ($window.FindName('AndroidHomeClock')).Text = $now.ToString('HH:mm')
    ($window.FindName('AndroidSystemTime')).Text = $now.ToString('HH:mm')
    $culture = if ($isHe) { [Globalization.CultureInfo]::GetCultureInfo('he-IL') } else {
        [Globalization.CultureInfo]::GetCultureInfo('en-US')
    }
    ($window.FindName('AndroidHomeDate')).Text = $now.ToString('dddd, d MMMM', $culture)
}

function Set-AndroidCategory([string] $page) {
    $rows = $panelLayout.RowDefinitions
    $visibilityNames = @{
        AndroidDeviceCard = ($page -eq 'device')
        AndroidGoogleCard = ($page -eq 'google')
        AndroidStoreCard = ($page -eq 'store')
        AndroidCameraCard = ($page -eq 'camera')
        AndroidUpdatesCard = ($page -eq 'updates')
        AndroidFooterCard = ($page -eq 'about')
        ApplicationsSection = ($page -eq 'apps')
        ServicesCards = ($page -in @('google','store'))
        UpperCardsScroll = ($page -in @('google','store','camera','updates'))
    }
    foreach ($key in $visibilityNames.Keys) {
        $target = $window.FindName($key)
        if ($target) { $target.Visibility = if ($visibilityNames[$key]) { 'Visible' } else { 'Collapsed' } }
    }
    $appsSplitter.Visibility = 'Collapsed'
    $zero = [System.Windows.GridLength]::new(0)
    $star = [System.Windows.GridLength]::new(1,[System.Windows.GridUnitType]::Star)
    $rows[0].Height = if ($page -eq 'device') { [System.Windows.GridLength]::Auto } else { $zero }
    $rows[1].Height = if ($page -in @('google','store','camera','updates')) { $star } else { $zero }
    $rows[2].Height = $zero
    $rows[3].MinHeight = if ($page -eq 'apps') { 230 } else { 0 }
    $rows[3].Height = if ($page -eq 'apps') { $star } else { $zero }
    $rows[4].Height = if ($page -eq 'about') { [System.Windows.GridLength]::Auto } else { $zero }
    $upperCardsRow.MaxHeight = [double]::PositiveInfinity
    $upperCardsScroll.MaxHeight = [double]::PositiveInfinity
    $panelScroll.ScrollToTop()
}

function Show-AndroidScreen([string] $page) {
    if ($page -notin @('home','settings','device','apps','allapps','battery','storage','notifications','bluetooth','google','store','camera','updates','about','recents')) {
        throw "Invalid Android Settings destination: $page"
    }
    if ($script:InlineAppInfoState) {
        $script:InlineAppInfoState.Destination = $page
        $script:InlineAppInfoState.Frame.Continue = $false
        return
    }
    if ($page -eq 'recents' -and $script:AndroidPage -ne 'recents') {
        $script:AndroidPageBeforeRecents = $script:AndroidPage
    }
    $script:AndroidPage = $page
    $window.FindName('AndroidRecentAppsPage').Visibility = if ($page -eq 'recents') { 'Visible' } else { 'Collapsed' }
    $homePage.Visibility = if ($page -eq 'home') { 'Visible' } else { 'Collapsed' }
    $settingsPage.Visibility = if ($page -in @('home','recents')) { 'Collapsed' } else { 'Visible' }
    if ($page -eq 'recents') { Update-AndroidRecentApps; return }
    $categoryList.Visibility = if ($page -eq 'settings') { 'Visible' } else { 'Collapsed' }
    $detailHost.Visibility = if ($page -notin @('home','settings')) { 'Visible' } else { 'Collapsed' }
    $appsOverview.Visibility = if ($page -eq 'apps') { 'Visible' } else { 'Collapsed' }
    $window.FindName('AndroidBatteryPage').Visibility = if ($page -eq 'battery') { 'Visible' } else { 'Collapsed' }
    $window.FindName('AndroidStoragePage').Visibility = if ($page -eq 'storage') { 'Visible' } else { 'Collapsed' }
    $window.FindName('AndroidNotificationsPage').Visibility = if ($page -eq 'notifications') { 'Visible' } else { 'Collapsed' }
    $window.FindName('AndroidBluetoothPage').Visibility = if ($page -eq 'bluetooth') { 'Visible' } else { 'Collapsed' }
    $panelScroll.Visibility = if ($page -notin @('home','settings','apps','battery','storage','notifications','bluetooth')) { 'Visible' } else { 'Collapsed' }

    if ($page -eq 'home') {
        Update-AndroidHomeApps
        Update-AndroidClock
    } elseif ($page -eq 'settings') {
        $pageTitle.Text = Get-GesherText 'android_settings'
        $categoryList.ScrollToTop()
    } elseif ($page -eq 'apps') {
        $pageTitle.Text = Get-GesherText 'android_all_apps'
        $appsOverview.ScrollToTop()
        Update-AndroidHomeApps
    } elseif ($page -eq 'allapps') {
        $pageTitle.Text = Get-GesherText 'android_see_all_apps'
        Set-AndroidCategory 'apps'
    } elseif ($page -in @('battery','storage','notifications','bluetooth')) {
        $key = switch ($page) {
            'battery' { 'android_battery' }
            'storage' { 'cp_pc_storage_title' }
            'notifications' { 'android_notifications' }
            'bluetooth' { 'android_bluetooth' }
        }
        $pageTitle.Text = Get-GesherText $key
        if ($page -eq 'storage') { Update-PcStorageView }
        else { Update-AndroidHostIndicators -Force }
    } else {
        $route = $script:AndroidRoutes | Where-Object { $_.Key -eq $page } | Select-Object -First 1
        $pageTitle.Text = Get-GesherText $route.Label
        Set-AndroidCategory $page
    }
}

function Go-AndroidBack {
    if ($script:InlineAppInfoState) {
        $script:InlineAppInfoState.Destination = $script:InlineAppInfoState.ReturnTo
        $script:InlineAppInfoState.Frame.Continue = $false
        return
    }
    if ($script:AndroidPage -eq 'recents') {
        Show-AndroidScreen $script:AndroidPageBeforeRecents
        return
    }
    if ($script:AndroidPage -eq 'home') { return }
    if ($script:AndroidPage -eq 'settings') { Show-AndroidScreen 'home' }
    elseif ($script:AndroidPage -eq 'allapps') { Show-AndroidScreen 'apps' }
    else { Show-AndroidScreen 'settings' }
}

function Update-AndroidSettingsSearch {
    $query = ([string]$settingsSearch.Text).Trim()
    $settingsSearchHint.Visibility = if ($query) { 'Collapsed' } else { 'Visible' }
    if ($settingsClearSearch) { $settingsClearSearch.Visibility = if ($query) { 'Visible' } else { 'Collapsed' } }
    $found = 0
    $general = 0
    $system = 0
    $summaries = @{
        device='android_device_summary'; apps='android_apps_summary'
        battery='android_battery_summary'; storage='android_storage_summary'
        notifications='android_notifications_summary'; bluetooth='android_bluetooth_summary'
        google='android_google_summary'; store='android_store_summary'
        camera='android_camera_summary'; updates='android_updates_summary'
        about='android_about_summary'
    }
    foreach ($route in $script:AndroidRoutes) {
        $button = $window.FindName("SettingsNav$($route.Id)")
        $description = Get-GesherText $summaries[$route.Key]
        $searchable = (Get-GesherText $route.Label) + ' ' + $description + ' ' + $route.Match
        $show = (-not $query -or $searchable.IndexOf($query,[StringComparison]::CurrentCultureIgnoreCase) -ge 0)
        $button.Visibility = if ($show) { 'Visible' } else { 'Collapsed' }
        if ($show) {
            $found++
            if ($route.Key -in @('camera','updates','about')) { $system++ }
            else { $general++ }
        }
    }
    $settingsGeneralHeader.Visibility = if ($general) { 'Visible' } else { 'Collapsed' }
    $settingsGeneralGroup.Visibility = if ($general) { 'Visible' } else { 'Collapsed' }
    $settingsSystemHeader.Visibility = if ($system) { 'Visible' } else { 'Collapsed' }
    $settingsSystemGroup.Visibility = if ($system) { 'Visible' } else { 'Collapsed' }
    $settingsNoMatches.Visibility = if ($found -eq 0) { 'Visible' } else { 'Collapsed' }
}
