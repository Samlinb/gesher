# Contract test for the Windows WPF Android-inspired launcher shell.
# Does not require Gesher runtime, adb, installed apps or network access.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Add-Type -AssemblyName PresentationFramework,PresentationCore,WindowsBase

$root = Resolve-Path (Join-Path $PSScriptRoot '../../..')
# The production view loader merges the theme into the dashboard.
. (Join-Path $root 'tools/package/gesher-ui.ps1')
. (Join-Path $root 'tools/package/gesher-panel-view.ps1')
$window = New-PanelView 'dashboard' @{ PanelFlowDirection = [System.Windows.FlowDirection]::LeftToRight }

$source = Get-ControlCenterSource (Join-Path $root 'tools/package/gesher-control-panel.ps1')
$tokens = $null
$errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseInput($source, [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw 'Source script has syntax errors' }
# The menu must load from an installed/portable package, not only a source checkout.
$manifest = [IO.File]::ReadAllText((Join-Path $root 'tools/package/gesher.iss'))
$helper = Join-Path $root 'tools/package/gesher-app-context-menu.ps1'
if (-not (Test-Path -LiteralPath $helper) -or -not $manifest.Contains('Source: "gesher-app-context-menu.ps1"')) {
    throw 'App context menu helper is missing from the installer inventory.'
}
$helperTokens = $null
$helperErrors = $null
$null = [System.Management.Automation.Language.Parser]::ParseFile($helper, [ref]$helperTokens, [ref]$helperErrors)
if ($helperErrors.Count) { throw 'App context menu helper has syntax errors.' }
$loadMenu = $source.IndexOf(". (Join-Path " + '$here' + " 'gesher-app-context-menu.ps1')")
if ($loadMenu -lt 0 -or $loadMenu -lt $source.IndexOf('$script:OnAppDetails = {') -or
    $loadMenu -lt $source.IndexOf('$script:OnAppUninstall = {')) {
    throw 'App context menu must be loaded after the existing action handlers.'
}
foreach ($key in @('GesherAppContextMenu','GesherAppContextMenuItem')) {
    if ($window.TryFindResource($key) -isnot [System.Windows.Style]) { throw "Missing context menu style: $key" }
}
if (-not $window.FindName('AndroidHomeApps') -or -not $window.FindName('AppsList')) {
    throw 'App context menu requires both home and installed-app targets.'
}

$wanted = @('Update-AndroidHomeApps','Update-AndroidClock','Set-AndroidCategory','Show-AndroidScreen','Go-AndroidBack')
$definitions = $ast.FindAll({
    param($node)
    $node -is [System.Management.Automation.Language.FunctionDefinitionAst]
}, $true)
foreach ($name in $wanted) {
    $fn = @($definitions | Where-Object Name -eq $name | Select-Object -First 1)
    if ($fn.Count -ne 1) { throw "Missing Android function $name" }
    . ([scriptblock]::Create($fn[0].Extent.Text))
}

# The shell navigation tests do not query real host sensors.
function Update-AndroidHostIndicators([switch]$Force) { }
function Get-GesherText([string]$key) {
    if ($key -eq 'android_settings') { return 'Settings' }
    if ($key -eq 'android_apps_count_suffix') { return 'installed apps' }
    return $key
}

$script:ViewState = @{
    AppItems = @(
        [PSCustomObject]@{
            Label='Demo App'; Package='com.example.demo'; IconImage=$null
            LaunchVisibility=[System.Windows.Visibility]::Visible
        },
        [PSCustomObject]@{
            Label='Background Package'; Package='com.example.background'; IconImage=$null
            LaunchVisibility=[System.Windows.Visibility]::Collapsed
        }
    )
}
$isHe = $false
$homeApps = $window.FindName('AndroidHomeApps')
$homeEmpty = $window.FindName('AndroidNoApps')
$homeSearch = $window.FindName('AndroidHomeSearch')
$homeSearchHint = $window.FindName('AndroidHomeSearchHint')
$homeClearSearch = $window.FindName('AndroidHomeClearSearch')
$androidAppsCount = $window.FindName('AndroidAppsCount')
$homePage = $window.FindName('AndroidHomePage')
$settingsPage = $window.FindName('AndroidSettingsPage')
$categoryList = $window.FindName('AndroidSettingsCategories')
$detailHost = $window.FindName('AndroidSettingsDetail')
$appsOverview = $window.FindName('AndroidAppsOverview')
$panelScroll = $window.FindName('PanelScroll')
$pageTitle = $window.FindName('AndroidSettingsPageTitle')
$panelLayout = $window.FindName('PanelLayout')
$appsSplitter = $window.FindName('AppsSplitter')
$upperCardsRow = $window.FindName('UpperCardsRow')
$upperCardsScroll = $window.FindName('UpperCardsScroll')
$script:AndroidRoutes = @(
    @{ Key='apps'; Id='Apps'; Label='android_all_apps' }
)

Update-AndroidHomeApps
$items = @($homeApps.ItemsSource)
if ($items.Count -ne 2 -or $items[0].Package -ne '__gesher_settings__' -or
    $items[1].Package -ne 'com.example.demo') {
    throw 'Home must show Settings as a normal first icon, then launchable apps only.'
}
if ($homeEmpty.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'The Settings app must prevent a false empty-home state.'
}
if ($androidAppsCount.Text -notmatch '^2 installed apps') { throw 'Installed app count is incorrect.' }

$homeSearch.Text = 'demo'
Update-AndroidHomeApps
if ($homeClearSearch.Visibility -ne [System.Windows.Visibility]::Visible) {
    throw 'Search clear action must appear while home search is nonempty.'
}
if (@($homeApps.ItemsSource).Count -ne 1 -or
    @($homeApps.ItemsSource)[0].Package -ne 'com.example.demo') {
    throw 'Home search does not filter Android apps.'
}
$homeSearch.Text = 'settings'
Update-AndroidHomeApps
if (@($homeApps.ItemsSource).Count -ne 1 -or
    @($homeApps.ItemsSource)[0].Package -ne '__gesher_settings__') {
    throw 'Home search cannot find the Settings app.'
}
$homeSearch.Text = ''
Update-AndroidHomeApps
if ($homeClearSearch.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Search clear action must hide when search is empty.'
}

Show-AndroidScreen 'home'
if ($settingsPage.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Settings should not be visible on launcher home.'
}
Show-AndroidScreen 'settings'
if ($categoryList.Visibility -ne [System.Windows.Visibility]::Visible) {
    throw 'The Settings app did not open categories.'
}
Show-AndroidScreen 'apps'
if ($appsOverview.Visibility -ne [System.Windows.Visibility]::Visible -or
    $panelScroll.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Settings > Apps must show its own overview, not the installed-apps list.'
}
Show-AndroidScreen 'battery'
if ($window.FindName('AndroidBatteryPage').Visibility -ne [System.Windows.Visibility]::Visible -or
    $panelScroll.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Battery settings must use their own child screen.'
}
Show-AndroidScreen 'bluetooth'
if ($window.FindName('AndroidBluetoothPage').Visibility -ne [System.Windows.Visibility]::Visible -or
    $window.FindName('AndroidBatteryPage').Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Bluetooth settings must have a separate child screen.'
}
# Settings > Storage (#719) is its own screen; this check does not read the PC's drives.
function Update-PcStorageView { }
Show-AndroidScreen 'storage'
if ($window.FindName('AndroidStoragePage').Visibility -ne [System.Windows.Visibility]::Visible -or
    $panelScroll.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Settings > Storage must show the PC storage page on its own.'
}
Show-AndroidScreen 'camera'
if ($window.FindName('AndroidStoragePage').Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Settings > Camera must not show the PC storage page.'
}
Show-AndroidScreen 'apps'
Show-AndroidScreen 'allapps'
if ($appsOverview.Visibility -ne [System.Windows.Visibility]::Collapsed -or
    $panelScroll.Visibility -ne [System.Windows.Visibility]::Visible) {
    throw 'See all apps must open the installed-apps list.'
}
Go-AndroidBack
if ($script:AndroidPage -ne 'apps') { throw 'Back from all apps must open Apps settings.' }
Go-AndroidBack
if ($script:AndroidPage -ne 'settings') { throw 'Back from Apps must open Settings.' }
Go-AndroidBack
if ($script:AndroidPage -ne 'home') { throw 'Back from Settings must return to launcher.' }
$window.Close()
Write-Host 'PASS Android home icon, search, nested Apps and navigation contracts'

# 0.4.0 publishes package metadata in public-shell. Exercise that path
# without accessing real app data, registry settings or the runtime.
foreach ($name in 'Get-InstalledApps','Get-FileStamp','Get-PublicAppStamp','ConvertFrom-PropertiesEscapes') {
    $fn = @($definitions | Where-Object Name -eq $name)
    if ($fn.Count -ne 1) { throw "Missing production function $name" }
    . ([scriptblock]::Create($fn[0].Extent.Text))
}
$fixture = Join-Path ([IO.Path]::GetTempPath()) ('gesher-public-ui-' + [Guid]::NewGuid().ToString('N'))
$script:PublicShellRoot = Join-Path $fixture 'public-shell'
try {
    $desktop = Join-Path $script:PublicShellRoot 'desktop'
    $app = Join-Path $script:PublicShellRoot 'com.example.entry'
    $service = Join-Path $script:PublicShellRoot 'com.example.background'
    foreach ($folder in $desktop, $app, $service) { [void][IO.Directory]::CreateDirectory($folder) }
    $meta = Join-Path $app 'metadata.properties'
    $label = ([string][char]0x05d2) + [char]0x05e9 + [char]0x05e8
    [IO.File]::WriteAllLines($meta, [string[]]@("label=$label",'launcher=true'))
    [IO.File]::WriteAllLines((Join-Path $service 'metadata.properties'),
        [string[]]@('label=\u05d0\u05d1','launcher=false'))
    [IO.File]::WriteAllText((Join-Path $desktop 'metadata.properties'), 'launcher=true')
    $before = Get-PublicAppStamp
    $stamps = @{}
    $apps = @(Get-InstalledApps $stamps)
    $visible = @($apps | Where-Object Launchable)
    $hidden = @($apps | Where-Object { -not $_.Launchable })
    if ($apps.Count -ne 2 -or $visible.Count -ne 1 -or $hidden.Count -ne 1 -or
        $visible[0].Label -cne $label -or $visible[0].ShellDir -ne $app -or
        $hidden[0].Label -cne (([string][char]0x05d0) + [char]0x05d1) -or
        -not $stamps.ContainsKey($meta) -or -not $stamps.ContainsKey((Join-Path $app 'icon.ico'))) {
        throw 'Public-shell metadata, labels, launcher flag, or refresh paths were lost'
    }
    [IO.File]::AppendAllText($meta, 'version=2')
    if ($before -ceq (Get-PublicAppStamp)) { throw 'Public-shell update was not detected' }
} finally {
    if ([IO.Directory]::Exists($fixture)) { [IO.Directory]::Delete($fixture, $true) }
}
Write-Host 'PASS: private runtime public metadata, launcher visibility and change stamps'
