# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'))
$ErrorActionPreference = 'Stop'
$package = Split-Path ([IO.Path]::GetFullPath($PanelPath))
. (Join-Path $package 'gesher-diagnostics.ps1')
$script:Started = [Collections.Generic.List[object]]::new()
function Start-Process([string] $FilePath, [string[]] $ArgumentList) {
    $script:Started.Add([pscustomobject]@{ FilePath = $FilePath; ArgumentList = $ArgumentList })
}
$scratch = Join-Path ([IO.Path]::GetTempPath()) ('gesher panel logs ' + [Guid]::NewGuid().ToString('N'))
try {
    $runtime = Join-Path $scratch 'runtime'
    $profile = Join-Path $scratch 'profile with spaces'
    [void][IO.Directory]::CreateDirectory($runtime)
    $logs = Join-Path $profile 'logs'
    if ((Get-PanelLogsLocation $runtime $profile) -cne $logs) { throw 'Legacy profile resolution changed' }
    $failed = $false
    try { Open-PanelLogsFolder $runtime $profile $logs } catch { $failed = $true }
    if (-not $failed -or [IO.Directory]::Exists($logs) -or $script:Started.Count) {
        throw 'Missing active folder must fail, not create/open an obsolete folder'
    }
    [void][IO.Directory]::CreateDirectory($logs)
    [IO.File]::WriteAllText((Join-Path $logs 'system_server.log'), 'kept')
    if (-not (Open-PanelLogsFolder $runtime $profile $logs)) { throw 'Readable legacy logs must remain browsable' }
    $start = $script:Started[0]
    if ($start.FilePath -ne (Join-Path $env:WINDIR 'explorer.exe') -or
        $start.ArgumentList.Count -ne 1 -or $start.ArgumentList[0] -cne ('"' + $logs + '"')) {
        throw 'Explorer must receive the exact active folder as one quoted argument'
    }
    # The protected directory is readable even without elevation in this fixture.
    # Native mode must still route to export, never Explorer's permission prompt.
    $protectedLogs = Join-Path $scratch 'protected logs'
    [void][IO.Directory]::CreateDirectory($protectedLogs)
    [IO.File]::WriteAllText((Join-Path $protectedLogs 'system_server.log'), 'protected fixture')
    if (@(Get-ChildItem -LiteralPath $protectedLogs).Count -ne 1) { throw 'Protected-mode fixture must actually be readable' }
    $native = Join-Path $runtime 'gesher-app.exe'
    [IO.File]::WriteAllBytes($native, [byte[]]@())
    if ((Open-PanelLogsFolder $runtime $profile $protectedLogs) -or
        (Open-PanelLogsFolder $runtime $profile $logs) -or $script:Started.Count -ne 1) {
        throw 'Native mode must offer export even when its logs can be listed'
    }
    Remove-Item -LiteralPath $native
    if ((Open-PanelLogsFolder $runtime $profile $protectedLogs) -or $script:Started.Count -ne 1) {
        throw 'A resolved protected location must not become browsable when the native executable disappears'
    }
    $zip = Join-Path $scratch 'diagnostics.zip'
    if (-not (Export-PanelDiagnostics $runtime $profile $zip)) { throw 'Legacy collection failed' }
    $archive = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        foreach ($item in $archive.Entries) {
            if ($item.FullName.Contains('\')) { throw 'ZIP entry names must use forward slashes' }
        }
        $entry = $archive.GetEntry('desktop/system_server.log')
        if (-not $entry) { throw 'Actual log missing from ZIP' }
        $reader = [IO.StreamReader]::new($entry.Open())
        try { if ($reader.ReadToEnd() -cne 'kept') { throw 'Exported log bytes changed' } } finally { $reader.Dispose() }
        if (-not $archive.GetEntry('collection.txt')) { throw 'Collection metadata missing' }
    } finally { $archive.Dispose() }
    # No silent full-success result when a log is unavailable.
    $locked = [IO.File]::Open((Join-Path $logs 'locked.log'), 'CreateNew', 'Write', 'None')
    try {
        if (Export-PanelDiagnostics $runtime $profile (Join-Path $scratch 'partial.zip')) { throw 'Partial export reported full success' }
    } finally { $locked.Dispose() }
    if ([IO.File]::ReadAllText((Join-Path $logs 'system_server.log')) -cne 'kept') { throw 'Source log modified' }
} finally { Remove-Item -LiteralPath $scratch -Recurse -Force -ErrorAction SilentlyContinue }
Write-Host 'PASS: protected logs export-only, legacy browsing, full ZIP, partial results and unchanged source logs'
