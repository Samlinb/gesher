# Regression: actually create and show an App Info window through the same
# PowerShell function used by clicking Settings > Apps > installed app.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Add-Type -AssemblyName PresentationFramework,PresentationCore,WindowsBase
$here = (Resolve-Path (Join-Path $PSScriptRoot '../../../tools/package')).Path
$root = Join-Path $env:TEMP ('gesher-appinfo-test-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $root | Out-Null
$window = [System.Windows.Window]::new()
$window.Title = 'App Info test parent'
$window.Width = 150
$window.Height = 150
$window.Left = -2000
$window.Top = -2000
$flowDirection = [System.Windows.FlowDirection]::LeftToRight
$script:IsBusy = $false
$script:ViewState = @{ AppItems = @(
    [pscustomobject]@{
        Package='com.example.one'; Label='Test One'
        IconImage=$null; LaunchVisibility=[System.Windows.Visibility]::Visible
        SeparateWindows=$false
    },
    [pscustomobject]@{
        Package='com.example.background'; Label='Test Background'
        IconImage=$null; LaunchVisibility=[System.Windows.Visibility]::Collapsed
        SeparateWindows=$true
    }
) }
$script:OnAppLaunch = { param($package) }
$script:OnAppProxy = { param($package) }
$script:OnAppUninstall = { param($package) }
function Set-AppSeparateWindows([string] $pkg, [bool] $value) { }
function Show-AppInfoDialog([string] $pkg, [switch] $FromList, [System.Windows.Window] $OwnerWindow) { }
function Show-ModernConfirmDialog { param([string] $Title,[string] $Message,[string] $ConfirmText,[string] $CancelText, [System.Windows.Window]$OwnerWindow) return $false }
function Refresh-Dashboard { throw 'Unexpected refresh in App Info test' }

. (Join-Path $here 'gesher-ui.ps1')
. (Join-Path $here 'gesher-panel-view.ps1')
. (Join-Path $here 'gesher-android-appinfo.ps1')

$script:Opened = $false
$script:AppInfoWindowError = $null
$script:RenderedNames = @()
$script:AutoCloseTick = [System.Windows.Threading.DispatcherTimer]::new()
$script:AutoCloseTick.Interval = [TimeSpan]::FromMilliseconds(200)
$script:AutoCloseTick.Add_Tick({
    foreach ($child in @($window.OwnedWindows)) {
        if (-not $child.IsVisible) { continue }
        $script:Opened = $true
        foreach ($name in @('AppInfoLabel','AppInfoPackage','AppInfoCacheSize',
                            'AppInfoClearCache','AppInfoSeparateWindows','AppInfoBack')) {
            if (-not $child.FindName($name)) { $script:AppInfoWindowError = "Missing $name" }
        }
        $script:RenderedNames += [string]$child.Title
        $child.Close()
    }
})
$window.Show()
try {
    foreach ($pkg in @('com.example.one','com.example.background')) {
        $script:Opened = $false
        $script:AutoCloseTick.Start()
        try { Show-AndroidAppInfoWindow $pkg }
        finally { $script:AutoCloseTick.Stop() }
        if (-not $script:Opened) { throw "App Info never opened for $pkg" }
        if ($script:AppInfoWindowError) { throw $script:AppInfoWindowError }
    }
    Write-Host 'PASS: real App Info windows opened and closed for launchable and background packages'

    # Fault isolation: a malformed or corrupt app record must not terminate the
    # Windows Control Center if its App Info view throws inside a routed click.
    $panelSource = Get-ControlCenterSource (Join-Path $here 'gesher-control-panel.ps1')
    $parseTokens = $null; $parseErrors = $null
    $panelAst = [Management.Automation.Language.Parser]::ParseInput($panelSource,[ref]$parseTokens,[ref]$parseErrors)
    $safeFunction = $panelAst.FindAll({
        param($node)
        $node -is [Management.Automation.Language.FunctionDefinitionAst] -and
        $node.Name -eq 'Invoke-PanelAppInfoSafely'
    },$true) | Select-Object -First 1
    if (-not $safeFunction) { throw 'App Info crash guard function is missing' }
    . ([scriptblock]::Create($safeFunction.Extent.Text))
    $script:ShowingAppInfo = $false
    $script:LoggedAppInfoErrors = [Collections.Generic.List[string]]::new()
    $script:DisplayedAppInfoErrors = [Collections.Generic.List[string]]::new()
    function Write-PanelLog([string]$message) { $script:LoggedAppInfoErrors.Add($message) }
    function Show-ModernMessageDialog { param([string]$Title,[string]$Message,[bool]$IsError) $script:DisplayedAppInfoErrors.Add($Message) }
    function Show-AndroidAppInfoWindow([string]$package) {
        throw ('Simulated corrupt app icon for ' + $package)
    }
    Invoke-PanelAppInfoSafely 'com.example.one'
    if ($script:ShowingAppInfo -or $script:LoggedAppInfoErrors.Count -ne 1 -or
        $script:DisplayedAppInfoErrors.Count -ne 1) {
        throw 'App Info fault was not caught, logged and shown without closing the panel'
    }
    Write-Host 'PASS: app-specific App Info exceptions do not terminate Gesher Control Center'
} finally {
    $script:AutoCloseTick.Stop()
    $window.Close()
    Remove-Item -LiteralPath $root -Force -Recurse -ErrorAction SilentlyContinue
}
