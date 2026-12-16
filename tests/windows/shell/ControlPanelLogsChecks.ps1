# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'))
$ErrorActionPreference = 'Stop'
$package = Split-Path ([IO.Path]::GetFullPath($PanelPath))
. (Join-Path $package 'gesher-diagnostics.ps1')
$script:Started = [Collections.Generic.List[object]]::new()
$script:NativeExportExit = 0
function Start-Process([string] $FilePath, [string[]] $ArgumentList, [string] $WindowStyle, [switch] $Wait, [switch] $PassThru) {
    if ($ArgumentList[0] -eq 'export-logs') {
        if ($script:NativeExportExit -ne 1223) {
            $target = $ArgumentList[1].Trim('"')
            [void][IO.Directory]::CreateDirectory($target)
            [IO.File]::WriteAllText((Join-Path $target 'SAFE_MARKER protected.log'), 'protected win32=87 password=SAFE_MARKER')
            [IO.File]::WriteAllText((Join-Path $target 'collection.tsv'), 'SAFE_MARKER private source path')
            [IO.File]::WriteAllText((Join-Path $target 'root-security.txt'), 'SAFE_MARKER private SID')
        }
        return [pscustomobject]@{ ExitCode = $script:NativeExportExit }
    }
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
    # Exercise the real location reader and Open preflight. Only the native
    # boundary is replaced; Windows runs actual cmd stderr/exit codes so the
    # 5.1 Stop/ErrorRecord behavior is covered in its existing CI host.
    function Get-GesherText([string] $Key, [object[]] $Arguments = @()) {
        return $Key + '|' + ($Arguments -join '|')
    }
    $native = Join-Path $runtime 'gesher-app.exe'
    [IO.File]::WriteAllBytes($native, [byte[]]@())
    function Invoke-FixtureLogsLocation {
        if ($script:LookupNoStatus) { return $script:LookupPath }
        if ($script:LookupCode -eq 0) {
            $global:LASTEXITCODE = 0
            return $script:LookupPath
        }
        if ($env:OS -eq 'Windows_NT') {
            & (Join-Path $env:WINDIR 'System32/cmd.exe') /d /c ("echo fixture native stderr 1>&2 & exit /b " + $script:LookupCode)
        } else {
            # Linux truncates exit statuses to 8 bits. Model the 5.1 stderr
            # ErrorRecord while retaining the Windows status for local checks.
            Write-Error 'fixture native stderr'
            $global:LASTEXITCODE = $script:LookupCode
        }
    }
    Set-Alias -Name $native -Value Invoke-FixtureLogsLocation
    try {
        # Positive control: this exact nested native boundary must expose the
        # PowerShell 5.1 stderr/Stop trap that the production reader handles.
        if ($env:OS -eq 'Windows_NT' -and $PSVersionTable.PSVersion.Major -eq 5) {
            $script:LookupCode = 1223
            $nativeStderrStopped = $false
            try { & $native logs-location 2>$null | Out-Null } catch { $nativeStderrStopped = $true }
            if (-not $nativeStderrStopped) { throw 'The Windows 5.1 native-stderr positive control did not exercise Stop' }
        }
        # A previous command's successful status cannot authenticate a path
        # from a boundary that did not publish its own status.
        $script:LookupPath = $logs
        $script:LookupNoStatus = $true
        $global:LASTEXITCODE = 0
        $offer = Get-PanelLogsOpenMessage $runtime $profile
        $script:LookupNoStatus = $false
        if ($offer -cne 'cp_logs_unresolved_export_offer|' -or $script:Started.Count -ne 1) {
            throw 'A stale successful exit status must not make an unconfirmed location valid'
        }
        $script:LookupCode = 1060
        $offer = Get-PanelLogsOpenMessage $runtime $profile
        if ($offer -cne 'cp_logs_unresolved_export_offer|' -or $script:Started.Count -ne 1 -or $ErrorActionPreference -ne 'Stop') {
            throw 'Failed location lookup must offer available diagnostics without opening or guessing a directory, and restore Stop'
        }
        $script:LookupCode = 1223
        $cancelled = $false
        try { Get-PanelLogsOpenMessage $runtime $profile } catch [OperationCanceledException] { $cancelled = $true }
        if (-not $cancelled -or $script:Started.Count -ne 1 -or $ErrorActionPreference -ne 'Stop') {
            throw 'Cancelled location lookup must not offer a second consent request, and must restore Stop'
        }
        $script:LookupCode = 0
        $script:LookupPath = $logs
        $offer = Get-PanelLogsOpenMessage $runtime $profile
        if ($offer -cne ('cp_logs_export_offer|' + $logs) -or $script:Started.Count -ne 1) {
            throw 'Known protected location must offer export with the actual location'
        }
    } finally {
        Remove-Item -LiteralPath ('Microsoft.PowerShell.Core\Alias::' + $native)
        Remove-Item -LiteralPath $native
    }
    if ($null -ne (Get-PanelLogsOpenMessage $runtime $profile) -or $script:Started.Count -ne 2) {
        throw 'Readable legacy logs must still open directly without an export question'
    }
    # Keep the existing export-only assertions below independent of that open.
    $script:Started.RemoveAt(1)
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
    if (-not (Export-PanelDiagnostics $runtime $profile $zip 'Full')) { throw 'Legacy collection failed' }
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
        if (Export-PanelDiagnostics $runtime $profile (Join-Path $scratch 'partial.zip') 'Full') { throw 'Partial export reported full success' }
    } finally { $locked.Dispose() }
    if ([IO.File]::ReadAllText((Join-Path $logs 'system_server.log')) -cne 'kept') { throw 'Source log modified' }
    # Exercise default export through real collection, filtering and ZIP writing.
    $beforeUser = $env:USERNAME
    $env:USERNAME = 'User'
    try {
        $fixture = @'
2026-12-15 10:20:30.405 win32=87 status=0xc0000005 java.lang.ExceptionInInitializerError
Gesher protected startup: stage=data.desktop-owner-root.validate win32=5 private_directory_reason=ace_desktop_user
Caused by: java.nio.file.AccessDeniedException: C:\Users\SAFE_MARKER\secret document.txt
    at com.gesher.server.Installer.install(Installer.java:432)
user=SAFE_MARKER
User@SAFE_MARKER.example
X-Goog-Api-Key: SAFE_MARKER
Cookie: SAFE_MARKER
account64 TYPE U0FGRV9NQVJLRVI=
http://example.test/?q=SAFE_MARKER
mailto:person@example.test?subject=SAFE_MARKER
file C:%5cUsers%5cSAFE_MARKER%5cprivate
file \Device\HarddiskVolume3\Users\SAFE_MARKER\secret.log
secret=first%0ASAFE_MARKER
password=first\u000ASAFE_MARKER
phone: +972-50-123-4567
IPv4 192.0.2.42 IPv6 fe80::42 MAC 12:34:56:78:9a:bc
O:S-1-12-1-123456789-123456789-123456789-123456789G:SY
'@
        $personal = Join-Path $logs 'SAFE_MARKER document.log'
        [IO.File]::WriteAllText($personal, $fixture, [Text.UTF8Encoding]::new($false))
        [IO.File]::WriteAllBytes((Join-Path $logs 'SAFE_MARKER.logcat'), [Text.Encoding]::UTF8.GetBytes('GOLG SAFE_MARKER'))
        [IO.File]::WriteAllBytes((Join-Path $logs 'invalid.log'), [byte[]]@(255,254,0,65))
        [IO.File]::WriteAllText((Join-Path $logs 'oversized.log'), ('x' * 65537))
        [IO.File]::WriteAllText((Join-Path $logs 'embedded-nul.log'), "before`0SAFE_MARKER")
        $filteredZip = Join-Path $scratch 'filtered.zip'
        if (Export-PanelDiagnostics $runtime $profile $filteredZip) { throw 'Unsupported text must produce a partial result' }
        $archive = [IO.Compression.ZipFile]::OpenRead($filteredZip)
        $combined = ''
        try {
            foreach ($entry in $archive.Entries) {
                if ($entry.FullName -notmatch '^(collection|log-[0-9]{4})\.txt$') { throw 'Original or binary filename reached filtered ZIP' }
                $reader = [IO.StreamReader]::new($entry.Open())
                try { $combined += $reader.ReadToEnd() } finally { $reader.Dispose() }
            }
        } finally { $archive.Dispose() }
        foreach ($private in @('SAFE_MARKER','U0FGRV9NQVJLRVI=','person@example.test','972-50-123-4567','192.0.2.42','fe80::42','12:34:56:78:9a:bc','S-1-12-1-', $profile, $runtime)) {
            if ($combined.Contains($private)) { throw "Private fixture survived filtering: $private" }
        }
        foreach ($technical in @('2026-12-15 10:20:30.405','win32=87','0xc0000005','java.lang.ExceptionInInitializerError','Caused by: java.nio.file.AccessDeniedException','Installer.java:432','Files omitted after filtering failure: 3','stage=data.desktop-owner-root.validate','private_directory_reason=ace_desktop_user')) {
            if (-not $combined.Contains($technical)) { throw "Useful diagnostics lost: $technical" }
        }
        if ([IO.File]::ReadAllText($personal) -cne $fixture) { throw 'Filtering changed source bytes' }
        # Every ambiguous physical multiline credential omits its whole copy.
        . (Join-Path $package 'gesher-diagnostics-filter.ps1')
        $cases = @(
            "Authorization: Bearer`n  SAFE_MARKER",
            "Authorization: Basic`n SAFE_MARKER",
            "Bearer`nSAFE_MARKER",
            "--password `"first`nSAFE_MARKER`"",
            "Cookie: a=123;`n  b=SAFE_MARKER",
            "{`"user`":`"test`",`"password`":`"first`nSAFE_MARKER`"}",
            "password:`nSAFE_MARKER",
            "account64`nSAFE_MARKER",
            ('{"password": "begin\"quote' + "`nSAFE_MARKER`"}"),
            ('{"password": "begin\"' + "`nSAFE_MARKER`"}"),
            ('{"password": "begin\", test' + "`nSAFE_MARKER`"}"),
            ("password='foo\'" + "`nSAFE_MARKER'"),
            "-----BEGIN RSA PRIVATE KEY-----`nSAFE_MARKER"
        )
        $caseSource = Join-Path $scratch 'cases'
        [void][IO.Directory]::CreateDirectory($caseSource)
        $caseNumber = 0
        foreach ($case in $cases) {
            $caseNumber++
            [IO.File]::WriteAllText((Join-Path $caseSource ('case-{0}.log' -f $caseNumber)), $case)
        }
        $caseTarget = Join-Path $scratch 'case-filtered'
        if (Write-FilteredDiagnostics $caseSource $caseTarget $true) { throw 'Ambiguous physical continuations accepted' }
        if (@(Get-ChildItem -LiteralPath $caseTarget).Count -ne 1) { throw 'Ambiguous file contents leaked' }
        # Exercise the protected collector boundary too; the ZIP and filtering
        # are production code. Actual UAC/native authentication runs in Windows.
        [IO.File]::WriteAllBytes($native, [byte[]]@())
        $protectedZip = Join-Path $scratch 'protected-filtered.zip'
        [void](Export-PanelDiagnostics $runtime $profile $protectedZip)
        $archive = [IO.Compression.ZipFile]::OpenRead($protectedZip)
        $protectedText = ''
        try {
            foreach ($entry in $archive.Entries) {
                if ($entry.FullName -notmatch '^(collection|log-[0-9]{4})\.txt$') { throw 'Protected raw filename reached ZIP' }
                $reader = [IO.StreamReader]::new($entry.Open())
                try { $protectedText += $reader.ReadToEnd() } finally { $reader.Dispose() }
            }
        } finally { $archive.Dispose() }
        if ($protectedText.Contains('SAFE_MARKER') -or -not $protectedText.Contains('protected win32=87')) {
            throw 'Protected collector output bypassed filtering or was lost'
        }
        $script:NativeExportExit = 1223
        $cancelledZip = Join-Path $scratch 'cancelled.zip'
        [IO.File]::WriteAllText($cancelledZip, 'unchanged')
        $cancelled = $false
        try { Export-PanelDiagnostics $runtime $profile $cancelledZip } catch [OperationCanceledException] { $cancelled = $true }
        if (-not $cancelled -or [IO.File]::ReadAllText($cancelledZip) -cne 'unchanged') { throw 'UAC cancellation replaced destination' }
        Remove-Item -LiteralPath $native
        # A filter initialization/execution failure cannot silently export raw.
        $missingHelper = Join-Path $scratch 'missing-filter'
        [void][IO.Directory]::CreateDirectory($missingHelper)
        $copiedDiagnostics = Join-Path $missingHelper 'gesher-diagnostics.ps1'
        Copy-Item -LiteralPath (Join-Path $package 'gesher-diagnostics.ps1') -Destination $copiedDiagnostics
        . $copiedDiagnostics
        $existing = Join-Path $scratch 'existing.zip'
        [IO.File]::WriteAllText($existing, 'keep existing archive')
        $failed = $false
        try { Export-PanelDiagnostics $runtime $profile $existing } catch { $failed = $true }
        if (-not $failed -or [IO.File]::ReadAllText($existing) -cne 'keep existing archive') { throw 'Filter failure overwrote destination or fell back to raw' }
    } finally { $env:USERNAME = $beforeUser }

} finally { Remove-Item -LiteralPath $scratch -Recurse -Force -ErrorAction SilentlyContinue }
Write-Host 'PASS: full and default filtered ZIPs, credential/privacy patterns, multiline and binary omission, preserved diagnostics, fail-closed export and unchanged source logs'
