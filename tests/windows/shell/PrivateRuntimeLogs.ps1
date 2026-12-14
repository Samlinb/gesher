# Privileged test-host observation of the actual installed private realm.
# This never exports logs through the production desktop or application APIs.
function Get-GesherPrivateRealmForTest([string]$Profile = $env:GESHER_PROFILE) {
    $principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Observing private runtime logs requires an elevated test host.'
    }
    $selected = if ($Profile) { $Profile.Replace('/', '\').ToLowerInvariant() } else { '' }
    while ($selected.Length -gt 3 -and $selected.EndsWith('\')) { $selected = $selected.Substring(0, $selected.Length - 1) }
    $standard = (Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) 'Gesher').ToLowerInvariant()
    if ($selected -ceq $standard) { $selected = '' }
    $hash = [Security.Cryptography.SHA256]::Create()
    try { $digest = [BitConverter]::ToString($hash.ComputeHash([Text.Encoding]::Unicode.GetBytes($selected))).Replace('-', '').ToLowerInvariant() }
    finally { $hash.Dispose() }
    $sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    Join-Path ([Environment]::GetFolderPath('CommonApplicationData')) "Gesher Protected Android\$sid\desktop-$digest"
}

function Get-GesherPrivateAppLogForTest([string]$Package, [string]$Profile = $env:GESHER_PROFILE, [switch]$AllowMissing) {
    if ($Package -notmatch '^[A-Za-z_][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)+$') { throw 'Invalid test package name.' }
    $realm = Get-GesherPrivateRealmForTest $Profile
    $ownerPath = Join-Path $realm "data\system\package-enabled-owners\$Package"
    if ($AllowMissing -and -not (Test-Path -LiteralPath $ownerPath -PathType Leaf)) { return $null }
    $ownerFile = Get-Item -LiteralPath $ownerPath -Force -ErrorAction Stop
    if ($ownerFile.PSIsContainer -or $ownerFile.Length -ne 36 -or
        ($ownerFile.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { throw 'Invalid current installation owner marker.' }
    $owner = [IO.File]::ReadAllText($ownerPath, [Text.Encoding]::ASCII)
    if ($owner -notmatch '^[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}$' -or
        $owner -eq '00000000-0000-0000-0000-000000000000') { throw 'Invalid current installation owner.' }
    Join-Path $realm "logs\$Package.$owner.log"
}

function Write-GesherPrivateOperatorFailureForTest([string]$Profile = $env:GESHER_PROFILE) {
    $native = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'Gesher Raw USB Broker\protected-startup.log'
    if (Test-Path -LiteralPath $native -PathType Leaf) {
        Write-Host '--- privileged fixture native lifecycle evidence'
        Write-Host ("Native evidence last-write UTC: " + (Get-Item -LiteralPath $native).LastWriteTimeUtc.ToString('o') + "; observed UTC: " + [DateTime]::UtcNow.ToString('o'))
        Get-Content -LiteralPath $native -Tail 5 -ErrorAction SilentlyContinue | Write-Host
    }
    $logs = Join-Path (Get-GesherPrivateRealmForTest $Profile) 'logs'
    if (Test-Path -LiteralPath $logs -PathType Container) {
        Get-ChildItem -LiteralPath $logs -File -Filter 'operator.*.log' |
            Where-Object { $_.Name -match '^operator\.[0-9]+\.log$' } |
            Sort-Object LastWriteTimeUtc | Select-Object -Last 3 | ForEach-Object {
                Write-Host "--- privileged fixture operator evidence: $($_.Name)"
                Get-Content -LiteralPath $_.FullName -Tail 40 -ErrorAction SilentlyContinue | Write-Host
            }
        # A failed start need not publish a launch receipt, so the ordinary
        # receipt-based test reader cannot include the actual application's
        # failure. Inspect bounded service/application evidence here, only on
        # this elevated, isolated test host.
        Get-ChildItem -LiteralPath $logs -File |
            Where-Object { $_.Name -match '^(system_server|binderd|servicemanager)(\.[0-9]+)?\.log(cat)?$' -or
                $_.Name -match '^[A-Za-z_][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)+\.[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}\.log(cat)?$' } |
            Sort-Object LastWriteTimeUtc | Select-Object -Last 8 | ForEach-Object {
                Write-Host "--- privileged fixture process evidence: $($_.Name)"
                Get-Content -LiteralPath $_.FullName -Tail 80 -ErrorAction SilentlyContinue | Write-Host
            }
    }
}
