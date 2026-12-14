# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Control Center offers "Launch" only for packages with a MAIN/LAUNCHER activity, as a
# launcher lists them: AppShell records a package without one in
# data/data/<package>/gesher-shell/no-launcher-activity (com.gesher.camera, for example).
param(
    [string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1')
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../../..'))
$source = Get-ControlCenterSource $PanelPath
$tokens = $null; $parseErrors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseInput($source, [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw ($parseErrors | Out-String) }
foreach ($name in 'Get-FileStamp', 'Get-PanelAppIcon', 'Get-SeparateWindowApps', 'Get-InstalledApps', 'Update-AppsView', 'Update-AppsFilter',
        'ConvertTo-ProxyValue', 'Read-ProxyProperties', 'ConvertFrom-PropertiesEscapes', 'Get-ProxySettings', 'Get-ProxyDisplayText') {
    $definitions = @($ast.FindAll({
        param($node)
        $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $false))
    if ($definitions.Count -ne 1) { throw "Expected one production function: $name" }
    . ([scriptblock]::Create($definitions[0].Extent.Text))
}

$script:Checks = 0
function Assert-Launch([bool] $value, [string] $message) {
    if (-not $value) { throw $message }
    $script:Checks++
}

# The Android Settings App Info page offers Launch ("Open"): its button follows the
# app's LaunchVisibility, and the home screen lists only launchable apps.
$packageDirectory = Split-Path ([IO.Path]::GetFullPath($PanelPath))
[xml]$appInfoView = [IO.File]::ReadAllText((Join-Path $packageDirectory 'gesher-panel-appinfo.xaml'))
$launchButtons = @($appInfoView.SelectNodes('//*[local-name()="Button"]') | Where-Object { $_.GetAttribute('Name') -eq 'AppInfoLaunch' })
Assert-Launch ($launchButtons.Count -eq 1 -and $launchButtons[0].InnerXml.Contains('{DynamicResource Text_android_app_open}')) 'App Info must define one localized Launch button'
$appInfoSource = [IO.File]::ReadAllText((Join-Path $packageDirectory 'gesher-android-appinfo.ps1'))
Assert-Launch ($appInfoSource.Contains("`$info.FindName('AppInfoLaunch').Visibility = `$item.LaunchVisibility")) 'The Launch button does not follow LaunchVisibility'
$homeFunction = @($ast.FindAll({ param($node)
    $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Update-AndroidHomeApps'
}, $false))
Assert-Launch ($homeFunction.Count -eq 1 -and $homeFunction[0].Extent.Text.Contains('$_.LaunchVisibility -eq [System.Windows.Visibility]::Visible')) 'The home screen does not list only launchable apps'

$scratchRoot = [IO.Path]::GetFullPath((Join-Path $repo 'out')) + [IO.Path]::DirectorySeparatorChar
$scratch = Join-Path $scratchRoot ('gesher-panel-launch-' + [Guid]::NewGuid().ToString('N'))
$root = $scratch
$script:PrivateDesktop = $false
$script:PublicShellRoot = Join-Path $root 'public-shell'
$script:AppWindowsFile = Join-Path $root 'system/app-windows.properties'
$script:ProxyFile = Join-Path $root 'data/system/proxy.properties'
$icoFile = Join-Path $root 'gesher.ico'
$appsList = [PSCustomObject]@{ ItemsSource = $null }
$script:ViewState = @{ AppFiles = @(); Icons = @{}; AppsSignature = $null }
try {
    [void][IO.Directory]::CreateDirectory((Join-Path $root 'data/system'))
    [IO.File]::WriteAllText((Join-Path $root 'data/system/packages.list'),
        "com.example.app`t/data/app/com.example.app-1`t1`t1`ncom.gesher.camera`t/data/app/com.gesher.camera-1`t1`t1`n")
    $marker = Join-Path $root 'data/data/com.gesher.camera/gesher-shell/no-launcher-activity'
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($marker))
    [IO.File]::WriteAllBytes($marker, [byte[]]@())

    $installed = Get-InstalledApps
    Assert-Launch ($installed.Count -eq 2) 'Both packages are listed'
    Update-AppsView $installed
    $app = $appsList.ItemsSource | Where-Object Package -eq 'com.example.app'
    $camera = $appsList.ItemsSource | Where-Object Package -eq 'com.gesher.camera'
    Assert-Launch ($app.LaunchVisibility -eq [System.Windows.Visibility]::Visible) 'A package with a launcher activity lost Launch'
    Assert-Launch ($camera.LaunchVisibility -eq [System.Windows.Visibility]::Collapsed) 'A package without a launcher activity offers Launch'
    Assert-Launch ($script:ViewState.AppFiles -contains $marker) 'The marker is not watched for live refresh'

    # The package gains a launcher activity (an update): AppShell removes the marker.
    Remove-Item -LiteralPath $marker
    Update-AppsView (Get-InstalledApps)
    $camera = $appsList.ItemsSource | Where-Object Package -eq 'com.gesher.camera'
    Assert-Launch ($camera.LaunchVisibility -eq [System.Windows.Visibility]::Visible) 'Launch did not come back once the marker was removed'

    # The search narrows the shown rows (name or package, any case) and a live
    # refresh keeps applying it; clearing it shows every installed app again.
    $script:AppSearchView = @{
        Box = [PSCustomObject]@{ Text = ' CAMERA ' }
        Placeholder = [PSCustomObject]@{ Visibility = $null }
        Clear = [PSCustomObject]@{ Visibility = $null }
        NoMatches = [PSCustomObject]@{ Visibility = $null }
    }
    Update-AppsFilter
    Assert-Launch (@($appsList.ItemsSource).Count -eq 1 -and @($appsList.ItemsSource)[0].Package -ceq 'com.gesher.camera') 'Search did not narrow the list to the matching app'
    Assert-Launch ($script:AppSearchView.Clear.Visibility -eq [System.Windows.Visibility]::Visible -and
        $script:AppSearchView.Placeholder.Visibility -eq [System.Windows.Visibility]::Collapsed) 'Search text did not show its clear control'
    [IO.File]::WriteAllBytes($marker, [byte[]]@())
    Update-AppsView (Get-InstalledApps)
    Assert-Launch (@($appsList.ItemsSource).Count -eq 1 -and @($appsList.ItemsSource)[0].LaunchVisibility -eq [System.Windows.Visibility]::Collapsed) 'A live refresh dropped the search or kept stale rows'
    $script:AppSearchView.Box.Text = 'no-such-app'
    Update-AppsFilter
    Assert-Launch (@($appsList.ItemsSource).Count -eq 0 -and $script:AppSearchView.NoMatches.Visibility -eq [System.Windows.Visibility]::Visible) 'An unmatched search did not say so'
    $script:AppSearchView.Box.Text = ''
    Update-AppsFilter
    Assert-Launch (@($appsList.ItemsSource).Count -eq 2 -and [Object]::ReferenceEquals($appsList.ItemsSource, $script:ViewState.AppItems) -and
        $script:AppSearchView.NoMatches.Visibility -eq [System.Windows.Visibility]::Collapsed -and
        $script:AppSearchView.Placeholder.Visibility -eq [System.Windows.Visibility]::Visible) 'Clearing the search did not restore every app'
    "PASS: control panel launch contracts ($script:Checks checks)"
} finally {
    if (([IO.Path]::GetFullPath($scratch)).StartsWith($scratchRoot, [StringComparison]::OrdinalIgnoreCase)) {
        Remove-Item -LiteralPath $scratch -Recurse -Force -ErrorAction SilentlyContinue
    }
}
