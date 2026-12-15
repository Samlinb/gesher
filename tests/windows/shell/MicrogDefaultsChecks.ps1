$ErrorActionPreference = 'Stop'
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../../..'))
$tokens = $null; $errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile((Join-Path $repoRoot 'tools/package/gesher-app-microg.ps1'), [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw ($errors | Out-String) }
$function = $ast.Find({ param($node) $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Initialize-MicrogDefaults' }, $true)
. ([scriptblock]::Create($function.Extent.Text))
$profile = Join-Path ([IO.Path]::GetTempPath()) ('gesher-defaults-test-' + [guid]::NewGuid())
try {
    Initialize-MicrogDefaults $profile
    # Exercise the panel's real state reader with isolated desktop replies.
    & {
        $root = $profile
        $here = Join-Path $repoRoot 'tools/package'
        . (Join-Path $here 'gesher-panel-private-desktop.ps1')
        . (Join-Path $here 'gesher-panel-runtime.ps1')
        $script:PrivateDesktop = $true
        $script:DesktopCache = Join-Path $root 'desktop'
        $script:PanelRequestsDir = Join-Path $script:DesktopCache 'requests'
        $base = Join-Path $root 'system/priv-app/com.google.android.gms/base.apk'
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($base))
        [IO.File]::WriteAllText($base, 'fixture')
        [IO.File]::WriteAllText((Join-Path $root 'microg.enabled'), 'official-microg-v1')
        function Get-PrivateDeviceStatus { return $deviceStatus }
        function Invoke-PrivateDesktopCommand { return $reply }
        function Write-PanelLog($text) { throw $text }
        $deviceStatus = 'ready'
        foreach ($case in @(@("microg`tMA==", 'inactive'), @("microg`tMQ==", 'active'), @('', 'inactive'))) {
            $reply = $case[0]
            Sync-PrivateDesktopState
            if ((Get-MicrogStatus) -cne $case[1]) { throw "Incorrect private addon state for '$reply'" }
        }
        $deviceStatus = 'stopped'
        Sync-PrivateDesktopState
        if ((Get-MicrogStatus) -cne 'staged') { throw 'Stopped device reported a running addon' }
    }
    # Check-in and Cloud Messaging remain microG's own opt-in settings.
    $prefsDir = Join-Path $profile 'data/data/com.google.android.gms/shared_prefs'
    if (Test-Path -LiteralPath $prefsDir) { throw 'microG preferences must not be written by setup' }

    $permFile = Join-Path $profile 'data/system/runtime-permissions'
    $lines = @(Get-Content $permFile)
    if ($lines.Count -ne 3) { throw 'Expected three default grants' }
    foreach ($line in $lines) {
        if ($line -notmatch '^com\.google\.android\.gms\\:[a-f0-9]{64}\\:android\.permission\.[A-Z_]+=granted$') { throw "Invalid Java Properties key: $line" }
    }
    # A second setup must retain user preferences and permission denials.
    New-Item -ItemType Directory -Force -Path $prefsDir | Out-Null
    $prefs = Join-Path $prefsDir 'com.google.android.gms_preferences.xml'
    $existing = '<map><boolean name="checkin_enable_service" value="false" /><string name="token">keep</string></map>'
    [IO.File]::WriteAllText($prefs, $existing, [Text.UTF8Encoding]::new($false))
    $lines[0] = $lines[0].Replace('=granted', '=denied')
    $lines += 'other.package\:signer\:permission=denied'
    Set-Content $permFile $lines -Encoding ASCII
    Initialize-MicrogDefaults $profile
    if ([IO.File]::ReadAllText($prefs, [Text.UTF8Encoding]::new($false)) -cne $existing) { throw 'Existing microG preferences changed' }
    if (@(Get-ChildItem -LiteralPath $prefsDir -Force).Count -ne 1) { throw 'Setup added microG preference files' }
    if ((@(Get-Content $permFile) -join "`n") -cne ($lines -join "`n")) { throw 'Existing permission decisions overwritten or duplicated' }
    'PASS: microG defaults use escaped property keys, leave microG settings untouched and preserve denials'
} finally {
    # This path is created exclusively for this test beneath the temp directory.
    $full = [IO.Path]::GetFullPath($profile)
    if ((Split-Path $full) -ne [IO.Path]::GetTempPath().TrimEnd('\', '/')) { throw 'Unexpected test cleanup path' }
    if (Test-Path -LiteralPath $full) { Remove-Item -LiteralPath $full -Recurse -Force }
}
