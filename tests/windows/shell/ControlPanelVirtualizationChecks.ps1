# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Real WPF layout and routed production buttons, with process launch/uninstall adapted.
param([string] $SourceRef, [switch] $Measure)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../../..'))
$path = Join-Path $repo 'tools/package/gesher-control-panel.ps1'
$source = if ($SourceRef) { (& git -C $repo show "${SourceRef}:tools/package/gesher-control-panel.ps1") -join "`n" } else { Get-ControlCenterSource $path }
$tokens = $null; $errors = $null
$ast = [Management.Automation.Language.Parser]::ParseInput($source, [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw ($errors | Out-String) }
$assignment = @($ast.FindAll({ param($node)
    $node -is [Management.Automation.Language.AssignmentStatementAst] -and $node.Left.Extent.Text -eq '[xml]$xaml'
}, $false))
if ($SourceRef -and $assignment.Count -ne 1) { throw 'Expected legacy production window XAML' }
if (-not $SourceRef) { . (Join-Path $repo 'tools/package/gesher-panel-view.ps1') }
$uiAst = [Management.Automation.Language.Parser]::ParseFile((Join-Path $repo 'tools/package/gesher-ui.ps1'), [ref]$tokens, [ref]$errors)
$textFunction = $uiAst.Find({ param($node) $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Get-GesherText' }, $false)
. ([scriptblock]::Create($textFunction.Extent.Text))
$script:GesherUiCatalog = Get-Content -LiteralPath (Join-Path $repo 'tools/package/ui-messages.json') -Raw -Encoding UTF8 | ConvertFrom-Json
$begin = $source.IndexOf('# Attach click events through visual tree dispatcher')
$end = $source.IndexOf('# Live refresh: reflect devices', $begin)
if ($begin -lt 0 -or $end -le $begin) { throw 'Production routed-button boundary changed' }
$handler = [scriptblock]::Create($source.Substring($begin, $end - $begin))
$script:Checks = 0
function Assert-List([bool] $condition, [string] $message) {
    if (-not $condition) { throw $message }
    $script:Checks++
}
function Find-Visual($node, [type] $type) {
    if ($node -is $type) { $node }
    for ($i = 0; $i -lt [Windows.Media.VisualTreeHelper]::GetChildrenCount($node); $i++) {
        Find-Visual ([Windows.Media.VisualTreeHelper]::GetChild($node, $i)) $type
    }
}
function Settle-Layout {
    $window.UpdateLayout()
    $window.Dispatcher.Invoke([Action]{}, [Windows.Threading.DispatcherPriority]::Render)
    $window.Dispatcher.Invoke([Action]{}, [Windows.Threading.DispatcherPriority]::ApplicationIdle)
    $window.UpdateLayout()
}
function Count-Containers {
    $count = 0
    for ($i = 0; $i -lt $appsList.Items.Count; $i++) {
        if ($null -ne $appsList.ItemContainerGenerator.ContainerFromIndex($i)) { $count++ }
    }
    return $count
}
$script:OnAppLaunch = { param($pkg) $script:Launched = $pkg }
$script:OnAppUninstall = { param($pkg) $script:Uninstalled = $pkg }
$script:OnAppDetails = { param($pkg) $script:Detailed = $pkg }
$script:OnAppProxy = { param($pkg) $script:ProxyEdited = $pkg }
if (-not $SourceRef) {
    $here = Join-Path $repo 'tools/package'
    . (Join-Path $here 'gesher-android-appinfo.ps1')
    $category = $ast.Find({ param($node)
        $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Set-AndroidCategory'
    }, $false)
    . ([scriptblock]::Create($category.Extent.Text))
    function Show-AndroidScreen([string]$page) { $script:BackTo = $page }
    $script:AndroidPage = 'allapps'
    $script:IsBusy = $false
    $script:InlineAppInfoState = $null
    $script:OnAppDetails = {
        param($pkg)
        $script:Detailed = $pkg
        Show-AndroidAppInfoWindow $pkg -Inline
    }
}
$savedSandbox = $env:GESHER_SANDBOX
$here = Join-Path ([IO.Path]::GetTempPath()) ('gesher-panel-virtualization-' + [Guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $here
try {
foreach ($language in 'en', 'he') {
    foreach ($height in 600, 820) {
        $contained = -not $SourceRef -and $height -eq 820
        $script:GesherUiLanguage = $language
        $flowDirection = if ($language -eq 'he') { 'RightToLeft' } else { 'LeftToRight' }
        if ($SourceRef) {
            . ([scriptblock]::Create($assignment[0].Extent.Text))
            $window = [Windows.Markup.XamlReader]::Load([Xml.XmlNodeReader]::new($xaml))
        } else {
            $window = New-PanelView 'dashboard' @{ PanelFlowDirection = [Windows.FlowDirection]$flowDirection }
        }
        try {
            $window.ShowInTaskbar = $false; $window.WindowStartupLocation = 'Manual'; $window.Left = -12000
            $window.Width = 800; $window.Height = $height
            $panelScroll = $window.FindName('PanelScroll'); $panelLayout = $window.FindName('PanelLayout')
            $appsList = $window.FindName('AppsList')
            $script:MeasuredList = $appsList
            $script:PeakContainers = 0
            $appsList.ItemContainerGenerator.add_StatusChanged({
                if ($script:MeasuredList.ItemContainerGenerator.Status -eq [Windows.Controls.Primitives.GeneratorStatus]::ContainersGenerated) {
                    $count = 0
                    for ($i = 0; $i -lt $script:MeasuredList.Items.Count; $i++) {
                        if ($null -ne $script:MeasuredList.ItemContainerGenerator.ContainerFromIndex($i)) { $count++ }
                    }
                    $script:PeakContainers = [Math]::Max($script:PeakContainers, $count)
                }
            })
            foreach ($name in 'BtnEnableMicrog', 'BtnInstallStore') { $window.FindName($name).Visibility = 'Collapsed' }
            $env:GESHER_SANDBOX = if ($contained) { 'appcontainer-trusted' } else { $null }
            # Production detects the installed private bridge at this path.
            # Only its presence is under test; routed actions are captured below.
            $privateBridge = Join-Path $here 'gesher-app.exe'
            if ($contained) { [IO.File]::WriteAllBytes($privateBridge, [byte[]]@()) }
            elseif (Test-Path -LiteralPath $privateBridge) { Remove-Item -LiteralPath $privateBridge }
            if (-not $SourceRef) {
                $root = $here
                $script:PrivateDesktop = Test-Path -LiteralPath $privateBridge
                $appsSplitter = $window.FindName('AppsSplitter')
                $upperCardsRow = $window.FindName('UpperCardsRow')
                $upperCardsScroll = $window.FindName('UpperCardsScroll')
                $window.FindName('AndroidHomePage').Visibility = 'Collapsed'
                $window.FindName('AndroidSettingsPage').Visibility = 'Visible'
                $window.FindName('AndroidSettingsCategories').Visibility = 'Collapsed'
                $window.FindName('AndroidSettingsDetail').Visibility = 'Visible'
                Set-AndroidCategory 'apps'
            }
            . $handler
            # The routed test records the requested package at the menu boundary.
            function Show-AppIsolationMenu($button, [string] $pkg) { $script:IsolationEdited = $pkg }
            $script:IsolationEdited = $null
            $items = [Collections.Generic.List[object]]::new()
            for ($i = 0; $i -lt 1000; $i++) {
                $items.Add([pscustomobject]@{ Package = "fixture.app$i"; SeparateWindows = $false; Label = "App $i"; IconImage = $null; LaunchVisibility = 'Visible' })
            }
            $script:ViewState = @{ AppItems = $items }
            $appsList.ItemsSource = $items
            $window.Show(); Settle-Layout
            $panelLayout.Height = [Math]::Max(740, $panelScroll.ActualHeight - 48)
            Settle-Layout
            $viewport = $window.FindName('AppsViewport')
            if (-not $viewport) { $viewport = $appsList.Template.FindName('AppsViewport', $appsList) }
            $initial = Count-Containers
            "Panel containers: language=$language height=$height items=1000 realized=$initial startup_peak=$script:PeakContainers viewport=$($viewport.ViewportHeight) extent=$($viewport.ExtentHeight)"
            if (-not $Measure) { Assert-List ($initial -gt 0 -and $initial -lt 100) 'Offscreen rows were eagerly constructed' }
            if (-not $Measure) { Assert-List ($script:PeakContainers -lt 100) 'Startup built the complete row tree before constraining its viewport' }
            Assert-List ($viewport.ViewportHeight -ge 36) 'List has no usable viewport'
            Assert-List ($viewport.ExtentHeight -gt $viewport.ViewportHeight) 'List is not scrollable'
            $viewport.ScrollToEnd(); Settle-Layout
            $last = $appsList.ItemContainerGenerator.ContainerFromIndex(999)
            Assert-List ($null -ne $last) 'Last app cannot be reached'
            $buttons = @(Find-Visual $last ([Windows.Controls.Button]) | Where-Object Visibility -eq 'Visible')
            $expectedActions = if ($SourceRef) { 4 } else { 1 }
            $script:Launched = $script:Uninstalled = $script:Detailed = $script:ProxyEdited = $null
            if (-not $SourceRef) {
                # Drive the real App Info view while it is in its nested dispatcher frame.
                $script:AppInfoFailure = $null
                $script:BackTo = $null
                $probe = [Windows.Threading.DispatcherTimer]::new()
                $probe.Interval = [TimeSpan]::FromMilliseconds(80)
                $probe.Add_Tick({
                    $probe.Stop()
                    try {
                        $body = $window.FindName('AndroidInlineAppInfo').Content
                        $isolation = [Windows.LogicalTreeHelper]::FindLogicalNode($body, 'AppInfoIsolation')
                        $cache = [Windows.LogicalTreeHelper]::FindLogicalNode($body, 'AppInfoLocalStorage')
                        Assert-List (($isolation.Visibility -eq 'Visible') -eq $contained) 'Isolation support differs from runtime'
                        Assert-List (($cache.Visibility -eq 'Collapsed') -eq $contained) 'Local cache exposed for protected profile'
                        $actions = @('AppInfoLaunch','AppInfoProxy')
                        if ($contained) { $actions += 'AppInfoIsolation' }
                        foreach ($name in ($actions + 'AppInfoUninstall')) {
                            $action = [Windows.LogicalTreeHelper]::FindLogicalNode($body,$name)
                            Assert-List ($action -is [Windows.Controls.Button] -and $action.Visibility -eq 'Visible') "Missing action: $name"
                            $action.RaiseEvent([Windows.RoutedEventArgs]::new([Windows.Controls.Button]::ClickEvent,$action))
                        }
                    } catch { $script:AppInfoFailure = $_ }
                    finally { Close-AndroidInlineAppInfo }
                })
                $probe.Start()
            }
            Assert-List ($buttons.Count -eq $expectedActions) 'Unexpected visible row actions'
            foreach ($button in $buttons) {
                Assert-List ($button.Tag -ceq 'fixture.app999') 'Recycled button retained an old package'
                $button.RaiseEvent([Windows.RoutedEventArgs]::new([Windows.Controls.Button]::ClickEvent, $button))
            }
            if (-not $SourceRef) {
                $probe.Stop()
                if ($script:AppInfoFailure) { throw $script:AppInfoFailure }
                Assert-List ($script:BackTo -eq 'allapps') 'App Info returned to the wrong page'
            }
            Assert-List ($script:Launched -ceq 'fixture.app999' -and $script:Uninstalled -ceq 'fixture.app999' -and $script:Detailed -ceq 'fixture.app999' -and $script:ProxyEdited -ceq 'fixture.app999') 'Production routed actions used stale data'
            if ($contained) {
                Assert-List ($script:IsolationEdited -ceq 'fixture.app999') 'App isolation routed an old package'
            }
            if (-not $Measure) { Assert-List ((Count-Containers) -lt 100) 'Scrolling retained the entire row tree' }
            $viewport.ScrollToTop(); Settle-Layout
            Assert-List ($null -ne $appsList.ItemContainerGenerator.ContainerFromIndex(0)) 'First app cannot be reached after recycling'
            $window.Height = if ($height -eq 600) { 820 } else { 600 }
            Settle-Layout
            $panelLayout.Height = [Math]::Max(740, $panelScroll.ActualHeight - 48)
            Settle-Layout
            $viewport.ScrollToEnd(); Settle-Layout
            Assert-List ($null -ne $appsList.ItemContainerGenerator.ContainerFromIndex(999)) 'Resize lost the final app'
            if (-not $Measure) { Assert-List ((Count-Containers) -lt 100) 'Resize retained the entire row tree' }
            $viewport.ScrollToTop(); Settle-Layout
            $appsList.ItemsSource = @([pscustomobject]@{ Package = 'replacement'; Label = 'Replacement'; IconImage = $null; LaunchVisibility = 'Visible' })
            Settle-Layout
            $replacement = $appsList.ItemContainerGenerator.ContainerFromIndex(0)
            $buttons = @(Find-Visual $replacement ([Windows.Controls.Button]) | Where-Object Visibility -eq 'Visible')
            Assert-List ($buttons.Count -eq $expectedActions -and @($buttons | Where-Object { $_.Tag -cne 'replacement' }).Count -eq 0) 'Refresh retained a removed package'
            $appsList.ItemsSource = @(); Settle-Layout
            Assert-List ((Count-Containers) -eq 0) 'Empty list retained row containers'
        } finally { $env:GESHER_SANDBOX = $savedSandbox; $window.Close() }
    }
}
} finally {
    $env:GESHER_SANDBOX = $savedSandbox
    [IO.File]::Delete((Join-Path $here 'gesher-app.exe'))
    [IO.Directory]::Delete($here)
}
"PASS: control panel virtualization ($script:Checks checks)"
