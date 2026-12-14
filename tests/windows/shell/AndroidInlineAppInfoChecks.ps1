# Regression: App Info is hosted inside the existing Android Settings window.
# It must not create another visible top-level window or lose the working actions.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName PresentationFramework,PresentationCore,WindowsBase
$here = (Resolve-Path (Join-Path $PSScriptRoot '../../../tools/package')).Path
$root = Join-Path $env:TEMP ('gesher-inline-appinfo-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $root | Out-Null
$flowDirection = [System.Windows.FlowDirection]::LeftToRight
$script:IsBusy = $false
$script:AndroidPage = 'allapps'
$script:PrivateDesktop = $false
$script:IsolationTarget = $null
function Show-AppIsolationMenu($button,[string]$pkg) { $script:IsolationTarget = $pkg }
$script:InlineAppInfoState = $null
$script:ViewState = @{ AppItems = @(
    [pscustomobject]@{
        Package='com.example.inline'; Label='Inline Test'
        IconImage=$null; LaunchVisibility=[System.Windows.Visibility]::Visible
        SeparateWindows=$false
    }
) }
$script:OnAppLaunch = { param($package) }
$script:OnAppProxy = { param($package) }
$script:OnAppUninstall = { param($package) }
$script:ResultPage = ''
function Show-AndroidScreen([string]$page) { $script:ResultPage = $page }
function Set-AppSeparateWindows([string]$package,[bool]$enabled) { }
function Show-AppInfoDialog { param([string]$package,[switch]$FromList,[System.Windows.Window]$OwnerWindow) }
function Show-ModernConfirmDialog { param([string]$Title,[string]$Message,[string]$ConfirmText,[string]$CancelText,[System.Windows.Window]$OwnerWindow) return $false }
function Refresh-Dashboard { throw 'Unexpected dashboard refresh' }
. (Join-Path $here 'gesher-ui.ps1')
. (Join-Path $here 'gesher-panel-view.ps1')
. (Join-Path $here 'gesher-android-appinfo.ps1')
$window = New-PanelView 'dashboard' @{ PanelFlowDirection = $flowDirection }
$window.ShowInTaskbar = $false
$window.ShowActivated = $false
$window.Left = -2500
$window.Top = -2500
$script:Observed = $false
$script:Failure = ''
$script:Ticks = 0
$timer = [System.Windows.Threading.DispatcherTimer]::new()
$timer.Interval = [TimeSpan]::FromMilliseconds(75)
$timer.Add_Tick({
    $script:Ticks++
    $inlineHost = $window.FindName('AndroidInlineAppInfo')
    if ($inlineHost.Visibility -ne [System.Windows.Visibility]::Visible -or -not $inlineHost.Content) {
        if ($script:Ticks -gt 100) {
            $script:Failure = 'App Info content was never hosted in the existing window'
            if ($script:InlineAppInfoState) { Close-AndroidInlineAppInfo }
        }
        return
    }
    if ($script:Observed) { return }
    $script:Observed = $true
    if (@($window.OwnedWindows | Where-Object IsVisible).Count -ne 0) {
        $script:Failure = 'Inline App Info opened an additional visible window'
    }
    $body = $inlineHost.Content
    foreach ($name in @('AppInfoLabel','AppInfoPackage','AppInfoCacheSize',
                        'AppInfoClearCache','AppInfoSeparateWindows','AppInfoBack',
                        'AppInfoLaunch','AppInfoUninstall','AppInfoPermissions')) {
        if (-not [System.Windows.LogicalTreeHelper]::FindLogicalNode($body,$name)) {
            $script:Failure = "Missing App Info control: $name"
        }
    }
    try {
        $isolation = [System.Windows.LogicalTreeHelper]::FindLogicalNode($body,'AppInfoIsolation')
        $storage = [System.Windows.LogicalTreeHelper]::FindLogicalNode($body,'AppInfoLocalStorage')
        if (($isolation.Visibility -eq 'Visible') -ne $script:PrivateDesktop -or
            ($storage.Visibility -eq 'Collapsed') -ne $script:PrivateDesktop) {
            throw 'Wrong profile isolation or local cache visibility'
        }
        if ($script:PrivateDesktop) {
            $isolation.RaiseEvent([Windows.RoutedEventArgs]::new([Windows.Controls.Button]::ClickEvent,$isolation))
        }
    } catch { $script:Failure = $_.Exception.Message }
    finally { Close-AndroidInlineAppInfo }
})
$window.Show()
try {
    $timer.Start()
    Show-AndroidAppInfoWindow 'com.example.inline' -Inline
    $timer.Stop()
    if ($script:Failure) { throw $script:Failure }
    if (-not $script:Observed) { throw 'Inline App Info was not displayed' }
    $inlineHost = $window.FindName('AndroidInlineAppInfo')
    if ($inlineHost.Visibility -ne [System.Windows.Visibility]::Collapsed -or $inlineHost.Content) {
        throw 'Inline App Info leaked its content after Back'
    }
    if ($script:InlineAppInfoState -or $script:ResultPage -ne 'allapps') {
        throw 'Inline App Info failed to return to the installed-apps Settings screen'
    }
    $script:AndroidPage = 'home'
    $script:PrivateDesktop = $true
    $script:Observed = $false
    $script:Ticks = 0
    $script:ResultPage = $null
    function Get-GesherAppProfileDirectory { throw 'Private app info attempted to read local data' }
    $timer.Start()
    Show-AndroidAppInfoWindow 'com.example.inline' -Inline
    $timer.Stop()
    if ($script:Failure) { throw $script:Failure }
    if (-not $script:Observed -or $script:ResultPage -ne 'home' -or $script:IsolationTarget -cne 'com.example.inline' -or
        $script:InlineAppInfoState -or $inlineHost.Content) { throw 'Private launcher App Info routing failed' }
    Write-Host 'PASS: functional App Info opens and closes inside the existing Settings window'
} finally {
    $timer.Stop()
    $window.Close()
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
