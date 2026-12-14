# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Material-style contract tests: real WPF XAML controls and deterministic search behavior.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Add-Type -AssemblyName PresentationFramework,PresentationCore,WindowsBase
$root = Resolve-Path (Join-Path $PSScriptRoot '../../..')
$scriptPath = Join-Path $root 'tools/package/gesher-control-panel.ps1'
# The production view loader merges the theme into the dashboard.
. (Join-Path $root 'tools/package/gesher-ui.ps1')
. (Join-Path $root 'tools/package/gesher-panel-view.ps1')
$xml = Get-PanelViewDocument 'dashboard'
$window = New-PanelView 'dashboard' @{ PanelFlowDirection = [System.Windows.FlowDirection]::LeftToRight }

$entries = @(
    @{ Id='Device'; Key='device'; Label='android_device' },
    @{ Id='Apps'; Key='apps'; Label='android_all_apps' },
    @{ Id='Notifications'; Key='notifications'; Label='android_notifications' },
    @{ Id='Battery'; Key='battery'; Label='android_battery' },
    @{ Id='Storage'; Key='storage'; Label='cp_pc_storage_title' },
    @{ Id='Bluetooth'; Key='bluetooth'; Label='android_bluetooth' },
    @{ Id='Google'; Key='google'; Label='android_google' },
    @{ Id='Store'; Key='store'; Label='android_store' },
    @{ Id='Camera'; Key='camera'; Label='android_camera' },
    @{ Id='Updates'; Key='updates'; Label='android_updates' },
    @{ Id='About'; Key='about'; Label='android_about' }
)
# The production launcher loads localized resources before showing the window.
# Supply the same resource keys in this isolated contract test.
$summaryLabels = @{
    device='android_device_summary'; apps='android_apps_summary'
    notifications='android_notifications_summary'; battery='android_battery_summary'
    storage='android_storage_summary'; bluetooth='android_bluetooth_summary'
    google='android_google_summary'; store='android_store_summary'
    camera='android_camera_summary'; updates='android_updates_summary'
    about='android_about_summary'
}
foreach ($route in $entries) {
    $window.Resources["Text_$($route.Label)"] = $route.Id
    $window.Resources["Text_$($summaryLabels[$route.Key])"] = $route.Key + ' description'
}
foreach ($r in $entries) {
    $b = $window.FindName("SettingsNav$($r.Id)")
    if ($null -eq $b -or $b -isnot [System.Windows.Controls.Button]) {
        throw "Missing real Settings destination $($r.Id)"
    }
    # DynamicResource values may not resolve in an unattached test Window.
    # Validate the original markup's attached automation semantics instead.
    $node = $xml.SelectSingleNode("//*[local-name()='Button' and @Name='SettingsNav$($r.Id)']")
    if (-not $node -or -not $node.GetAttribute('AutomationProperties.Name')) {
        throw "Missing accessible destination name $($r.Id)"
    }
    if (-not $node.GetAttribute('AutomationProperties.HelpText')) {
        throw "Missing accessible description $($r.Id)"
    }
    if ($b.MinHeight -lt 48) { throw "Destination target too small: $($r.Id)" }
    if ($b.Content -isnot [System.Windows.Controls.Grid]) {
        throw "Destination lost structured row content: $($r.Id)"
    }
    $icons = @($b.Content.Children | Where-Object { $_ -is [System.Windows.Controls.Border] })
    if ($icons.Count -ne 1 -or $icons[0].Width -ne $icons[0].Height) {
        throw "Destination icon container is not square: $($r.Id)"
    }
    $chevrons = @($b.Content.Children | Where-Object {
        $_ -is [System.Windows.Shapes.Path] -and [System.Windows.Controls.Grid]::GetColumn($_) -eq 2
    })
    if ($chevrons.Count -ne 1) {
        throw "Destination must use vector navigation chevron: $($r.Id)"
    }
}

$notifyWin = $window.FindName('AndroidNotifyWindows')
$notifyAndroid = $window.FindName('AndroidNotifyAndroid')
if (-not $notifyWin -or -not $notifyAndroid -or $notifyWin.GroupName -cne $notifyAndroid.GroupName) {
    throw 'Notification style choices lost WPF single-choice radio semantics'
}
$radioStyle = $window.TryFindResource([System.Windows.Controls.RadioButton])
if ($null -eq $radioStyle -or $null -eq $radioStyle.Setters) {
    throw 'Missing custom Android radio appearance'
}
foreach ($name in @('AndroidHomeClearSearch','AndroidSettingsClearSearch')) {
    $button = $window.FindName($name)
    if ($null -eq $button -or $button.MinHeight -lt 48 -or $button.MinWidth -lt 48) {
        throw "Missing accessible search clear control $name"
    }
}
foreach ($name in @('AndroidSettingsGeneralHeader','AndroidSettingsSystemHeader',
                    'AndroidSettingsGeneralGroup','AndroidSettingsSystemGroup')) {
    if (-not $window.FindName($name)) { throw "Missing Settings search category group $name" }
}

$source = Get-ControlCenterSource $scriptPath
$tokens = $null; $errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseInput($source, [ref]$tokens, [ref]$errors)
if ($errors.Count -ne 0) { throw 'Control Center script must parse successfully' }
$fn = @($ast.FindAll({
    param($node)
    $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
        $node.Name -eq 'Update-AndroidSettingsSearch'
}, $true))
if ($fn.Count -ne 1) { throw 'Missing Settings search function' }
. ([scriptblock]::Create($fn[0].Extent.Text))
function Get-GesherText([string]$key) { return $key }
$script:AndroidRoutes = @($entries | ForEach-Object {
    @{ Key=$_.Key; Id=$_.Id; Label=$_.Label; Match=$_.Key }
})
$settingsSearch = $window.FindName('AndroidSettingsSearch')
$settingsSearchHint = $window.FindName('AndroidSettingsSearchPlaceholder')
$settingsClearSearch = $window.FindName('AndroidSettingsClearSearch')
$settingsNoMatches = $window.FindName('AndroidSettingsNoMatches')
$settingsGeneralHeader = $window.FindName('AndroidSettingsGeneralHeader')
$settingsGeneralGroup = $window.FindName('AndroidSettingsGeneralGroup')
$settingsSystemHeader = $window.FindName('AndroidSettingsSystemHeader')
$settingsSystemGroup = $window.FindName('AndroidSettingsSystemGroup')

$settingsSearch.Text = 'bluetooth'
Update-AndroidSettingsSearch
if ($window.FindName('SettingsNavBluetooth').Visibility -ne 'Visible' -or
    $window.FindName('SettingsNavCamera').Visibility -ne 'Collapsed' -or
    $settingsSystemGroup.Visibility -ne 'Collapsed' -or
    $settingsGeneralGroup.Visibility -ne 'Visible' -or
    $settingsClearSearch.Visibility -ne 'Visible') {
    throw 'Settings search must filter categories, hide empty group, and display Clear'
}
$settingsSearch.Text = '__no_matching_settings__'
Update-AndroidSettingsSearch
if ($settingsGeneralGroup.Visibility -ne 'Collapsed' -or
    $settingsSystemGroup.Visibility -ne 'Collapsed' -or
    $settingsNoMatches.Visibility -ne 'Visible') {
    throw 'Empty search must show an empty state instead of blank category surfaces'
}
$settingsSearch.Text = ''
Update-AndroidSettingsSearch
if ($settingsGeneralGroup.Visibility -ne 'Visible' -or
    $settingsSystemGroup.Visibility -ne 'Visible' -or
    $settingsClearSearch.Visibility -ne 'Collapsed') {
    throw 'Clearing search must restore all Settings groups and hide Clear'
}
$window.Close()
Write-Host 'PASS 11 Material destinations, accessible controls, vector navigation, radio semantics, search and empty group behavior'
