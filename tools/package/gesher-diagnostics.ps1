# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([ValidateSet('Open','Export')][string] $Action, [string] $ProfileRoot)
# This helper stays unelevated. Only the authenticated native export operation
# requests UAC; neither collection nor browsing needs a running Android device.
function Get-PanelLogsLocation([string] $Runtime, [string] $ProfileRoot) {
    $native = Join-Path $Runtime 'gesher-app.exe'
    if (-not [IO.File]::Exists($native)) { return Join-Path $ProfileRoot 'logs' }
    # Windows PowerShell 5.1 turns native stderr into ErrorRecords. Inspect
    # the real exit status even when a failed/cancelled native call writes one.
    $previousPreference = $ErrorActionPreference
    $global:LASTEXITCODE = $null
    $code = $null
    try {
        $ErrorActionPreference = 'Continue'
        $path = @(& $native logs-location 2>$null)
        $code = $LASTEXITCODE
    } finally { $ErrorActionPreference = $previousPreference }
    if ($code -eq 1223) { throw [OperationCanceledException]::new('UAC cancelled') }
    if ($null -eq $code -or $code -ne 0 -or $path.Count -ne 1 -or -not [IO.Path]::IsPathRooted([string]$path[0])) {
        throw 'Could not resolve the protected logs location. Check that the installed broker matches this runtime.'
    }
    return [string]$path[0]
}
function Open-PanelLogsFolder(
    [Parameter(Mandatory=$true)][string] $Runtime,
    [Parameter(Mandatory=$true)][string] $ProfileRoot,
    [Parameter(Mandatory=$true)][string] $Logs
) {
    # Explorer's Continue prompt can grant the desktop user access to protected
    # data and make the next runtime launch fail its ACL validation. Protected
    # logs always use the export path, including when this process can list them.
    if ([IO.File]::Exists((Join-Path $Runtime 'gesher-app.exe'))) { return $false }
    # Only the legacy profile folder may be browsed. If a native executable
    # disappears after location resolution, its protected path stays export-only.
    $legacy = [IO.Path]::GetFullPath((Join-Path $ProfileRoot 'logs'))
    if (-not [string]::Equals([IO.Path]::GetFullPath($Logs), $legacy, [StringComparison]::OrdinalIgnoreCase)) {
        return $false
    }
    # Enumeration checks actual list access, not only existence. Do not create
    # an obsolete folder when the protected runtime has not started yet.
    $null = Get-ChildItem -LiteralPath $Logs -Force -ErrorAction Stop
    Start-Process -FilePath (Join-Path $env:WINDIR 'explorer.exe') -ArgumentList ('"' + $Logs + '"')
    return $true
}
# A failed broker lookup must not prevent the user from collecting the
# desktop logs that are still available. Resolving a location never guesses
# a protected path, and a cancelled consent request remains a cancellation.
function Get-PanelLogsOpenMessage([string] $Runtime, [string] $ProfileRoot) {
    $logs = $null
    try {
        $logs = Get-PanelLogsLocation $Runtime $ProfileRoot
        if (Open-PanelLogsFolder $Runtime $ProfileRoot $logs) { return $null }
    } catch [OperationCanceledException] {
        throw
    } catch {
        # Unavailable locations and inaccessible folders both offer export.
    }
    if ($logs) { return Get-GesherText 'cp_logs_export_offer' @($logs) }
    return Get-GesherText 'cp_logs_unresolved_export_offer'
}
function Write-PanelDiagnosticsZip([string] $Source, [string] $Destination) {
    # Windows PowerShell targets an older .NET Framework whose ZipFile helper
    # can emit backslashes. ZIP names must use '/' on every supported host.
    $stream = [IO.File]::Open($Destination, 'CreateNew', 'Write', 'None')
    try {
        $archive = [IO.Compression.ZipArchive]::new($stream, [IO.Compression.ZipArchiveMode]::Create, $true)
        try {
            foreach ($file in Get-ChildItem -LiteralPath $Source -Recurse -File -Force) {
                $name = $file.FullName.Substring($Source.Length + 1).Replace('\', '/')
                $entry = $archive.CreateEntry($name, [IO.Compression.CompressionLevel]::Optimal)
                $reader = [IO.File]::OpenRead($file.FullName)
                try {
                    $writer = $entry.Open()
                    try { $reader.CopyTo($writer) } finally { $writer.Dispose() }
                } finally { $reader.Dispose() }
            }
        } finally { $archive.Dispose() }
    } finally { $stream.Dispose() }
}
function Export-PanelDiagnostics([string] $Runtime, [string] $ProfileRoot, [string] $Destination,
    [ValidateSet('Filtered','Full')][string] $Mode = 'Filtered') {
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    $staging = Join-Path ([IO.Path]::GetTempPath()) ('Gesher-diagnostics-' + [Guid]::NewGuid().ToString('N'))
    [void][IO.Directory]::CreateDirectory($staging)
    $filtered = $staging + '-filtered'
    $temporaryZip = $Destination + '.' + [Guid]::NewGuid().ToString('N') + '.tmp'
    $issues = [Collections.Generic.List[string]]::new()
    try {
        $native = Join-Path $Runtime 'gesher-app.exe'
        if ([IO.File]::Exists($native)) {
            $protected = Join-Path $staging 'protected'
            $process = Start-Process -FilePath $native -ArgumentList @('export-logs', ('"' + $protected + '"')) -WindowStyle Hidden -Wait -PassThru
            if ($process.ExitCode -eq 1223) { throw [OperationCanceledException]::new('UAC cancelled') }
            $report = Join-Path $protected 'collection.tsv'
            if ($process.ExitCode -ne 0) { $issues.Add("Protected collection exit code: $($process.ExitCode)") }
            if (-not [IO.File]::Exists($report)) { $issues.Add('The broker did not produce a collection report; protected diagnostics are missing.') }
        }
        # Panel/legacy logs still matter (including pre-migration history).
        $legacy = Join-Path $ProfileRoot 'logs'
        if ([IO.Directory]::Exists($legacy)) {
            $target = Join-Path $staging 'desktop'
            [void][IO.Directory]::CreateDirectory($target)
            foreach ($file in Get-ChildItem -LiteralPath $legacy -Force) {
                try {
                    if ($file.Attributes -band ([IO.FileAttributes]::ReparsePoint -bor [IO.FileAttributes]::Directory)) {
                        throw "Not a regular log file: $($file.Name)"
                    }
                    $input = [IO.File]::Open($file.FullName, 'Open', 'Read', 'ReadWrite')
                    try {
                        $output = [IO.File]::Open((Join-Path $target $file.Name), 'CreateNew', 'Write', 'None')
                        try {
                            $remaining = $input.Length
                            $buffer = New-Object byte[] 65536
                            while ($remaining -gt 0) {
                                $count = $input.Read($buffer, 0, [int][Math]::Min($remaining, $buffer.Length))
                                if ($count -eq 0) { throw 'Log truncated during collection' }
                                $output.Write($buffer, 0, $count)
                                $remaining -= $count
                            }
                        } finally { $output.Dispose() }
                    } finally { $input.Dispose() }
                } catch { $issues.Add("$($file.Name): $($_.Exception.Message)") }
            }
        } else { $issues.Add("Desktop logs folder missing: $legacy") }
        $summary = @("Collected UTC: $([DateTime]::UtcNow.ToString('o'))", "Profile: $ProfileRoot", "Runtime: $Runtime",
            'Live files were copied to their initial length; writers may append afterwards.', 'Errors (empty means collection completed):') + @($issues)
        [IO.File]::WriteAllLines((Join-Path $staging 'collection.txt'), [string[]]$summary, [Text.UTF8Encoding]::new($false))
        $archiveSource = $staging
        if ($Mode -eq 'Filtered') {
            . (Join-Path $PSScriptRoot 'gesher-diagnostics-filter.ps1')
            if (-not (Write-FilteredDiagnostics $staging $filtered ($issues.Count -eq 0))) {
                $issues.Add('Some files could not be filtered and were omitted.')
            }
            $archiveSource = $filtered
        }
        Write-PanelDiagnosticsZip $archiveSource $temporaryZip
        Move-Item -LiteralPath $temporaryZip -Destination $Destination -Force
        return $issues.Count -eq 0
    } finally {
        Remove-Item -LiteralPath $temporaryZip -Force -ErrorAction SilentlyContinue
        Remove-Item -LiteralPath $filtered -Recurse -Force -ErrorAction SilentlyContinue
        Remove-Item -LiteralPath $staging -Recurse -Force -ErrorAction SilentlyContinue
    }
}
if ($Action) {
    $ErrorActionPreference = 'Stop'
    Add-Type -AssemblyName PresentationFramework
    . (Join-Path $PSScriptRoot 'gesher-ui.ps1')
    try {
        if ($Action -eq 'Open') {
            $message = Get-PanelLogsOpenMessage $PSScriptRoot $ProfileRoot
            if ($null -eq $message) { exit 0 }
            $answer = [System.Windows.MessageBox]::Show($message,
                (Get-GesherText 'cp_title'), 'YesNo', 'Information')
            if ($answer -ne 'Yes') { exit 0 }
        }
        # Filtered is the default, including the Open fallback and error dialogs.
        # A full archive needs a separate explicit choice on every export.
        $mode = 'Filtered'
        $choice = [System.Windows.MessageBox]::Show((Get-GesherText 'cp_logs_choose_mode'),
            (Get-GesherText 'cp_title'), 'YesNoCancel', 'Question', 'Yes')
        if ($choice -eq 'Cancel') { exit 0 }
        if ($choice -eq 'No') { $mode = 'Full' }
        $picker = [Microsoft.Win32.SaveFileDialog]::new()
        $picker.Filter = 'ZIP (*.zip)|*.zip'
        $picker.FileName = ('Gesher-diagnostics-' + $mode.ToLowerInvariant() + '-') + (Get-Date -Format 'yyyyMMdd-HHmmss') + '.zip'
        if (-not $picker.ShowDialog()) { exit 0 }
        $complete = Export-PanelDiagnostics $PSScriptRoot $ProfileRoot $picker.FileName $mode
        if (-not $complete) {
            [void][System.Windows.MessageBox]::Show((Get-GesherText 'cp_logs_partial'), (Get-GesherText 'cp_title'), 'OK', 'Warning')
        }
        Start-Process -FilePath (Join-Path $env:WINDIR 'explorer.exe') -ArgumentList ('/select,"' + $picker.FileName + '"')
    } catch [OperationCanceledException] {
        # Explicit cancellation produces neither an archive nor a success notice.
        exit 0
    } catch {
        [void][System.Windows.MessageBox]::Show((Get-GesherText 'cp_open_logs_failed' @($_.Exception.Message)),
            (Get-GesherText 'cp_title'), 'OK', 'Error')
        exit 1
    }
}
