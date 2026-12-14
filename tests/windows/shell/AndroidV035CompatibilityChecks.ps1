# Gesher 0.3.5 Android-themed Control Center compatibility checks.
# Production PowerShell storage functions are loaded verbatim; no Android server is mocked.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$panelPath = Join-Path $root 'tools/package/gesher-control-panel.ps1'
$source = Get-ControlCenterSource $panelPath
foreach ($required in @('$script:PcStorageFile', 'Get-PcStorageSettings',
                       'Set-PcStorageSettings', 'Update-PcStorageView',
                       'Get-PanelUpdateRejectionKey', 'BtnSponsorHeader',
                       '$btnSponsorHeader.Add_Click', 'Set-PanelCameraImagePickerFallback',
                       'Show-AccountsDialog', 'Invoke-PanelAppInfoSafely',
                       "Key='storage'; Id='Storage'", 'AndroidStoragePage')) {
    if (-not $source.Contains($required)) { throw "0.3.5 UI regression: $required" }
}
Add-Type -AssemblyName PresentationFramework,PresentationCore,WindowsBase
# The production view loader merges the theme into the dashboard.
. (Join-Path $root 'tools/package/gesher-ui.ps1')
. (Join-Path $root 'tools/package/gesher-panel-view.ps1')
$window = New-PanelView 'dashboard' @{ PanelFlowDirection = [System.Windows.FlowDirection]::LeftToRight }
try {
    foreach ($name in @('PcStorageEnabled', 'PcStorageDrivesPanel', 'BtnSponsorHeader',
                        'SettingsNavStorage','AndroidStoragePage', 'AndroidHomePage',
                        'AndroidSettingsPage','AndroidInlineAppInfo','AndroidBatteryFill',
                        'AndroidRecentAppsPage', 'AndroidNotificationsPage')) {
        if (-not $window.FindName($name)) { throw "Missing 0.3.5 or Android control: $name" }
    }
    if (-not ($window.FindName('PcStorageEnabled') -is [System.Windows.Controls.CheckBox])) {
        throw 'Storage enable preference is not a CheckBox'
    }
    if (-not ($window.FindName('PcStorageDrivesPanel') -is [System.Windows.Controls.WrapPanel])) {
        throw 'Storage drives binding does not have its original WrapPanel'
    }
    if (($window.FindName('SettingsNavStorage')).Tag -ne 'storage') {
        throw 'Storage Settings route is unbound'
    }
    $strings = [IO.File]::ReadAllText(
        (Join-Path $root 'tools/package/ui-messages.json'),
        [Text.Encoding]::UTF8) | ConvertFrom-Json
    foreach ($key in @('cp_pc_storage_title','cp_pc_storage_desc','cp_pc_storage_enable',
                       'cp_pc_storage_drives','cp_pc_storage_blocked_note',
                       'cp_btn_sponsor_header','cp_update_rejected_digest',
                       'cp_update_rejected_signature','android_storage_summary')) {
        $entry = $strings.messages.PSObject.Properties[$key]
        if (-not $entry -or -not $entry.Value.en -or -not $entry.Value.he) {
            throw "0.3.5 translation unavailable: $key"
        }
    }
} finally { $window.Close() }

# Extract only the original two pure file-backed storage operations, then call
# them exactly as the Control Center does. This also proves safe disk prefs.
$start = $source.IndexOf('function Get-PcStorageSettings', [StringComparison]::Ordinal)
$end = $source.IndexOf('# Packages whose tasks are windows', $start, [StringComparison]::Ordinal)
if ($start -lt 0 -or $end -lt $start) { throw 'Cannot locate 0.3.5 storage functions' }
. ([scriptblock]::Create($source.Substring($start, $end - $start)))
$script:PcStorageFile = Join-Path $env:RUNNER_TEMP 'gesher035-storage-test/subfolder/pc-storage.properties'
try {
    Set-PcStorageSettings $true @('D','E','D','C:\','x')
    $settings = Get-PcStorageSettings
    if (-not $settings.Enabled -or (@($settings.Drives) -join ',') -cne 'D,E,C,X') {
        throw "0.3.5 storage selection did not round trip: $($settings.Drives -join ',')"
    }
    Set-PcStorageSettings $false @()
    $settings = Get-PcStorageSettings
    if ($settings.Enabled -or @($settings.Drives).Count -ne 0) {
        throw '0.3.5 storage disable did not round trip'
    }
} finally {
    Remove-Item -LiteralPath (Split-Path -Parent $script:PcStorageFile) -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host 'PASS Gesher 0.3.5 PC storage, update/rejection, account controls and preserved Android navigation'
