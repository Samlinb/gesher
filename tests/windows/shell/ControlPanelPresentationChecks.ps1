# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([string] $PackageDirectory = (Join-Path $PSScriptRoot '../../../tools/package'))
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName PresentationFramework
$package = [IO.Path]::GetFullPath($PackageDirectory)
. (Join-Path $package 'gesher-ui.ps1')
. (Join-Path $package 'gesher-panel-view.ps1')
$manifest = [IO.File]::ReadAllText((Join-Path $PSScriptRoot '../../../tools/package/gesher.iss'))
foreach ($file in 'gesher-diagnostics.ps1','gesher-app-context-menu.ps1','gesher-android-host.ps1','gesher-android-appinfo.ps1','gesher-android-appdata.ps1','gesher-panel-appinfo.xaml','gesher-panel-view.ps1','gesher-panel-theme.xaml','gesher-panel-dashboard.xaml','gesher-panel-confirm.xaml','gesher-panel-message.xaml') {
    if (-not (Test-Path -LiteralPath (Join-Path $package $file))) { throw "Missing resource: $file" }
    if (-not $manifest.Contains(('Source: "{0}"; DestDir: "{{app}}"; Flags: ignoreversion' -f $file))) { throw "Unpackaged resource: $file" }
}
foreach ($language in 'en','he') {
    $script:GesherUiLanguage = $language
    foreach ($name in 'dashboard','confirm','message') {
        $view = New-PanelView $name @{
            PanelFlowDirection = [System.Windows.FlowDirection]$(if ($language -eq 'he') { 'RightToLeft' } else { 'LeftToRight' })
            PanelBadgeBackground = [System.Windows.Media.Brushes]::Red
            PanelBadgeForeground = [System.Windows.Media.Brushes]::Blue
            PanelMessageSymbol = '!'
        }
        if ($name -eq 'dashboard') {
            if ($view.Title -cne (Get-GesherText 'cp_title')) { throw 'Title resource missing' }
            $proxyAll = $view.FindName('BtnProxyAll')
            if (-not $proxyAll -or $proxyAll.Content -cne (Get-GesherText 'cp_btn_proxy_all')) {
                throw 'Global proxy button missing or not localized'
            }
            $openLogs = $view.FindName('BtnOpenLogs')
            if (-not $openLogs -or $openLogs.Content -cne (Get-GesherText 'cp_btn_open_logs')) {
                throw 'Open logs location button missing or not localized'
            }
            if ($view.FindName('BtnExportLogs').Content -cne (Get-GesherText 'cp_btn_export_logs')) { throw 'Export diagnostics button missing or not localized' }
            $list = $view.FindName('AppsList')
            $row = $list.ItemTemplate.LoadContent()
            if (-not $row) { throw 'Item template failed' }
            # The detached template needs the same resources it inherits in the dashboard.
            $row.Resources = $view.Resources
            if ($row.Name -cne 'AndroidAppInfoRow' -or
                $row.GetBindingExpression([System.Windows.FrameworkElement]::TagProperty).ParentBinding.Path.Path -ne 'Package') {
                throw 'App Info row missing its package binding'
            }
            # The proxy editor now lives in App Info. Its actual action is
            # exercised after recycling by ControlPanelVirtualizationChecks.
            $info = New-PanelView 'appinfo' @{ PanelFlowDirection = $view.FlowDirection }
            try {
                if ($info.FindName('AppInfoProxy').Content -cne (Get-GesherText 'android_app_network') -or
                    $info.FindName('AppInfoIsolation').Content -cne (Get-GesherText 'cp_btn_app_isolation')) {
                    throw 'Per-app proxy or isolation action missing or not localized'
                }
            } finally { $info.Close() }
            $rowGrid = $row.Content
            $proxyText = @($rowGrid.Children[1].Children | Where-Object {
                $_.GetBindingExpression([System.Windows.Controls.TextBlock]::TextProperty).ParentBinding.Path.Path -eq 'ProxyText'
            })
            if ($proxyText.Count -ne 1 -or
                $proxyText[0].GetBindingExpression([System.Windows.UIElement]::VisibilityProperty).ParentBinding.Path.Path -ne 'ProxyVisibility') {
                throw 'Per-app proxy status bindings missing'
            }
            $literal = "{literal} & <text>`t`nHebrew"
            $view.Resources['Text_cp_title'] = $literal
            if ($view.Title -cne $literal) { throw 'Resource was interpreted as markup' }
        } elseif ($name -eq 'confirm') {
            $view.Resources['PanelConfirmStyle'] = $view.Resources['DangerActionButton']
            if ($view.FindName('BtnConfirm').Style -ne $view.Resources['DangerActionButton']) { throw 'Confirm style missing' }
        } else {
            if (-not $view.FindName('BtnDiagnostics')) { throw 'Error dialog diagnostics entry is missing' }
            if ($view.FindName('BtnOk').IsCancel -ne $true) { throw 'Cancel contract changed' }
        }
        $view.Close()
    }
}
foreach ($file in Get-ChildItem (Join-Path $package '*.ps1')) {
    $tokens = $null; $errors = $null
    $null = [System.Management.Automation.Language.Parser]::ParseFile($file.FullName, [ref]$tokens, [ref]$errors)
    if ($errors.Count) { throw ($errors | Out-String) }
}
'Panel presentation load and PowerShell parse checks passed (en/he).'
