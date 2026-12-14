# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Gesher updates: checking, downloading, installing and the System update screen.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# Updates have their own state so a slow check or download does not suspend the
# dashboard or its application controls. Only the installer takes the action guard.
function New-PanelUpdateState($currentVersion, $preferences) {
    return @{
        Closed = $false; Phase = 'Idle'; CurrentVersion = $currentVersion
        Preferences = $preferences; ChangingPreference = $false
        Release = $null; Download = $null; Worker = $null; Installer = $null
        PromptPending = $false; StatusKey = 'cp_update_ready'; StatusValues = @(); Detail = ''
    }
}

function Set-PanelUpdateStatus([string] $key, [object[]] $values = @(), [string] $detail = '') {
    $script:UpdateState.StatusKey = $key
    $script:UpdateState.StatusValues = $values
    $script:UpdateState.Detail = $detail
}

function Update-PanelUpdateView {
    $state = $script:UpdateState
    if ($state.Closed) { return }
    $version = if ($state.CurrentVersion) { $state.CurrentVersion } else { Get-GesherText 'cp_update_unknown' }
    $updateVersionText.Text = Get-GesherText 'cp_update_installed' @($version)
    $updateStatusText.Text = Get-GesherText $state.StatusKey $state.StatusValues
    $updateStatusText.ToolTip = $state.Detail
    $working = $null -ne $state.Worker
    $installing = $state.Phase -in 'Confirming', 'Installing'
    $btnCheckUpdate.IsEnabled = -not ($working -or $installing -or $state.Phase -eq 'Completed')
    $btnInstallUpdate.Visibility = if ($state.Phase -in 'Available', 'Ready') { 'Visible' } else { 'Collapsed' }
    $btnInstallUpdate.IsEnabled = -not $script:IsBusy
    $btnInstallUpdate.Content = if ($state.Download) { Get-GesherText 'cp_update_install' } else { Get-GesherText 'cp_update_download_install' }
    $cancellable = $working -and $state.Worker.Operation -ne 'Install'
    $btnCancelUpdate.Visibility = if ($cancellable -or $state.Phase -eq 'Ready') { 'Visible' } else { 'Collapsed' }
    $btnCancelUpdate.IsEnabled = $state.Phase -ne 'Cancelling'
    $btnUpdateNotes.Visibility = if ($state.Release) { 'Visible' } else { 'Collapsed' }
    $btnReopenPanel.Visibility = if ($state.Phase -eq 'Completed') { 'Visible' } else { 'Collapsed' }
    $updateProgress.Visibility = if ($working -or $state.Phase -eq 'Installing') { 'Visible' } else { 'Collapsed' }
    $automaticUpdateChecks.IsEnabled = -not $installing
    $state.ChangingPreference = $true
    try { $automaticUpdateChecks.IsChecked = [bool]$state.Preferences.AutomaticChecks }
    finally { $state.ChangingPreference = $false }
}

function New-PanelUpdateWorker([string] $operation, $release, [bool] $automatic = $false) {
    $powerShell = [PowerShell]::Create()
    $cancellation = [Threading.CancellationTokenSource]::new()
    try {
        # AddArgument passes data, including paths and release metadata, without
        # interpreting it as PowerShell source. The runspace never sees WPF objects.
        $work = {
            param($helper, $operation, $installDirectory, $destination, $release, $token)
            $ErrorActionPreference = 'Stop'
            . $helper
            if ($operation -eq 'Check') {
                Get-GesherUpdate -InstallDirectory $installDirectory -CancellationToken $token
            } elseif ($operation -eq 'Download') {
                Receive-GesherUpdate -Release $release -DestinationDirectory $destination -CancellationToken $token
            } elseif ($operation -eq 'Install') {
                Start-GesherUpdateInstaller -Download $release -InstallDirectory $installDirectory -CancellationToken $token
            } else {
                throw 'Unknown update operation.'
            }
        }
        $null = $powerShell.AddScript($work.ToString()).AddArgument((Join-Path $here 'gesher-update.ps1')).
            AddArgument($operation).AddArgument($here).AddArgument((Join-Path $script:UpdateDirectory 'downloads')).
            AddArgument($release).AddArgument($cancellation.Token)
        $handle = $powerShell.BeginInvoke()
        return [PSCustomObject]@{
            PowerShell = $powerShell; Handle = $handle; Cancellation = $cancellation
            Operation = $operation; Automatic = $automatic; CancelRequested = $false; Disposed = $false
        }
    } catch {
        $powerShell.Dispose()
        $cancellation.Dispose()
        throw
    }
}

function Dispose-PanelUpdateWorker($worker) {
    try { $worker.PowerShell.Dispose() }
    finally { $worker.Cancellation.Dispose(); $worker.Disposed = $true }
}

function Remove-PanelUpdateDownload($download) {
    if (-not $download) { return }
    try {
        $directory = [IO.Path]::GetFullPath([string]$download.Directory)
        $path = [IO.Path]::GetFullPath([string]$download.Path)
        $staging = [IO.Path]::GetFullPath((Join-Path $script:UpdateDirectory 'downloads'))
        if ([IO.Path]::GetDirectoryName($directory) -ne $staging -or
            [IO.Path]::GetDirectoryName($path) -ne $directory) { return }
        # Only the staged installer and its now-empty unique directory are removed.
        # Never recursively delete the update state, the profile, or another download.
        Remove-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue
        [IO.Directory]::Delete($directory, $false)
    } catch { }
}

function Start-PanelUpdateCheck([switch] $Automatic) {
    $state = $script:UpdateState
    if ($state.Closed -or $state.Worker -or $state.Installer -or $state.Phase -in 'Confirming', 'Installing', 'Completed') { return }
    $now = [DateTime]::UtcNow
    if ($Automatic -and -not (Test-GesherUpdateCheckDue -Preferences $state.Preferences -Now $now)) { return }
    try {
        $preferences = [PSCustomObject]@{
            AutomaticChecks = [bool]$state.Preferences.AutomaticChecks
            LastCheckUtc = $now.ToString('o')
        }
        # Record attempts before network work, including failed attempts. Manual
        # checks intentionally bypass the daily automatic-check interval.
        Save-GesherUpdatePreferences -StateDirectory $script:UpdateDirectory -Preferences $preferences
        $state.Preferences = $preferences
        Remove-PanelUpdateDownload $state.Download
        $state.Download = $null; $state.Release = $null; $state.PromptPending = $false
        $state.Worker = New-PanelUpdateWorker -operation Check -automatic ([bool]$Automatic)
        $state.Phase = 'Checking'
        Set-PanelUpdateStatus 'cp_update_checking'
    } catch {
        $state.Phase = 'Idle'
        Set-PanelUpdateStatus 'cp_update_check_failed' @() $_.Exception.Message
    }
    Update-PanelUpdateView
}

function Start-PanelUpdateDownload {
    $state = $script:UpdateState
    if ($state.Closed -or $state.Worker -or $state.Installer -or $state.Phase -ne 'Available' -or -not $state.Release) { return }
    try {
        $state.Worker = New-PanelUpdateWorker -operation Download -release $state.Release
        $state.Phase = 'Downloading'
        Set-PanelUpdateStatus 'cp_update_downloading' @($state.Release.Version)
    } catch {
        Set-PanelUpdateStatus 'cp_update_download_failed' @() $_.Exception.Message
    }
    Update-PanelUpdateView
}

function Request-PanelUpdateCancellation {
    $state = $script:UpdateState
    if ($state.Closed -or $state.Installer -or $state.Phase -in 'Confirming', 'Installing') { return }
    $state.PromptPending = $false
    if ($state.Worker) {
        $state.Worker.CancelRequested = $true
        $state.Worker.Cancellation.Cancel()
        $state.Phase = 'Cancelling'
        Set-PanelUpdateStatus 'cp_update_cancelling'
    } else {
        Remove-PanelUpdateDownload $state.Download
        $state.Download = $null
        $state.Phase = if ($state.Release) { 'Available' } else { 'Idle' }
        Set-PanelUpdateStatus 'cp_update_cancelled'
    }
    Update-PanelUpdateView
}

# A provenance rejection (gesher-update.ps1) names why the update was refused;
# the installed version is untouched in every case.
function Get-PanelUpdateRejectionKey([string] $reason) {
    switch ($reason) {
        'Digest' { 'cp_update_rejected_digest' }
        'Signature' { 'cp_update_rejected_signature' }
        'Revocation' { 'cp_update_rejected_revocation' }
        'Publisher' { 'cp_update_rejected_publisher' }
        'Unsigned' { 'cp_update_rejected_unsigned' }
        default { 'cp_update_download_failed' }
    }
}

function Complete-PanelUpdateWorker([switch] $Wait) {
    $state = $script:UpdateState
    $worker = $state.Worker
    if (-not $worker -or (-not $Wait -and -not $worker.Handle.IsCompleted)) { return }
    $result = @(); $failure = $null; $failureRecord = $null
    try {
        $result = @($worker.PowerShell.EndInvoke($worker.Handle))
        if ($worker.PowerShell.HadErrors) {
            $failureRecord = $worker.PowerShell.Streams.Error[0]
            $failure = [string]$failureRecord
        }
    } catch { $failureRecord = $_; $failure = $_.Exception.Message }
    finally {
        $cancelled = $worker.CancelRequested -or $worker.Cancellation.IsCancellationRequested
        Dispose-PanelUpdateWorker $worker
        $state.Worker = $null
    }
    # The rejection reason is the exception's structured data, never message text,
    # which can contain server-supplied strings such as a certificate subject.
    $rejection = if ($null -eq $failureRecord) { $null } else { Get-GesherUpdateProvenanceException $failureRecord }
    $rejected = if ($rejection) { [string]$rejection.Data['GesherUpdateProvenance'] } else { $null }
    if ($worker.Operation -eq 'Install') {
        if (-not $failure -and $result.Count -eq 1 -and $result[0] -is [Diagnostics.Process]) {
            # A process returned after cancellation has already been explicitly
            # approved and started. Never kill setup or delete its running image.
            $state.Installer = $result[0]
            $state.Phase = 'Installing'
            Set-PanelUpdateStatus 'cp_update_installing'
        } else {
            if ($cancelled) { $rejected = $null }
            # An unknown revocation status keeps the digest-verified download, so
            # that a retry re-verifies it (including revocation) without downloading
            # again. Every other provenance rejection discards it.
            $discard = $rejected -and $rejected -cne 'Revocation'
            if ($state.Closed -or $cancelled -or $discard) {
                Remove-PanelUpdateDownload $state.Download
                $state.Download = $null
                $state.Phase = 'Available'
            } else { $state.Phase = 'Ready' }
            Set-PanelInstallationBusy $false
            if ($cancelled) { Set-PanelUpdateStatus 'cp_update_cancelled' }
            elseif ($rejected) { Set-PanelUpdateStatus (Get-PanelUpdateRejectionKey $rejected) @() ([string]$failure) }
            else { Set-PanelUpdateStatus 'cp_update_install_failed' @() ([string]$failure) }
        }
        Update-PanelUpdateView
        return
    }
    if ($state.Closed -or $cancelled -or $failure -or $result.Count -ne 1) {
        $staged = if ($rejection -and $worker.Operation -eq 'Download') { $rejection.Data['GesherUpdateDownload'] } else { $null }
        if ($staged -and $rejected -ceq 'Revocation' -and -not $state.Closed -and -not $cancelled -and $result.Count -eq 0) {
            # Digest, checksum list and version were verified; only the revocation
            # status was unavailable. Keep the staged file for a retry; installing
            # it re-runs every check, revocation included. No prompt is raised.
            $state.Download = $staged
            $state.Phase = 'Ready'
            Set-PanelUpdateStatus 'cp_update_rejected_revocation' @() ([string]$failure)
            Update-PanelUpdateView
            return
        }
        if ($worker.Operation -eq 'Download') {
            foreach ($download in $result) { Remove-PanelUpdateDownload $download }
            if ($staged) { Remove-PanelUpdateDownload $staged }
        }
        $state.Phase = if ($state.Release) { 'Available' } else { 'Idle' }
        if ($cancelled -or $state.Closed) { Set-PanelUpdateStatus 'cp_update_cancelled' }
        else {
            $key = if ($worker.Operation -eq 'Check') { 'cp_update_check_failed' } else { 'cp_update_download_failed' }
            if ($worker.Operation -ne 'Download') { $rejected = $null }
            if ($rejected) { $key = Get-PanelUpdateRejectionKey $rejected }
            Set-PanelUpdateStatus $key @() ([string]$failure)
        }
        Update-PanelUpdateView
        return
    }
    if ($worker.Operation -eq 'Check') {
        $check = $result[0]
        $state.CurrentVersion = $check.CurrentVersion
        $state.Release = $check.Release
        switch ($check.Status) {
            'Available' {
                if (-not $state.Release) {
                    $state.Phase = 'Idle'; Set-PanelUpdateStatus 'cp_update_check_failed'
                } else {
                    $state.Phase = 'Available'; Set-PanelUpdateStatus 'cp_update_available' @($state.Release.Version)
                }
            }
            'Current' { $state.Phase = 'Current'; Set-PanelUpdateStatus 'cp_update_current' }
            'NoRelease' { $state.Phase = 'Idle'; Set-PanelUpdateStatus 'cp_update_no_release' }
            'UnknownVersion' { $state.Phase = 'Idle'; Set-PanelUpdateStatus 'cp_update_unknown_version' }
            default { $state.Phase = 'Idle'; $state.Release = $null; Set-PanelUpdateStatus 'cp_update_check_failed' }
        }
    } else {
        $download = $result[0]
        if (-not $download.Path -or -not (Test-Path -LiteralPath $download.Path -PathType Leaf)) {
            Remove-PanelUpdateDownload $download
            $state.Phase = 'Available'; Set-PanelUpdateStatus 'cp_update_download_failed'
        } else {
            $state.Download = $download
            $state.Phase = 'Ready'; $state.PromptPending = $true
            Set-PanelUpdateStatus 'cp_update_download_ready' @($state.Release.Version)
        }
    }
    Update-PanelUpdateView
}

function Set-PanelInstallationBusy([bool] $busy) {
    $btnToggleDevice.IsEnabled = -not $busy
    $servicesCards.IsEnabled = -not $busy
    $applicationsSection.IsEnabled = -not $busy
    $window.AllowDrop = -not $busy
    if ($busy) { Set-Busy $true (Get-GesherText 'cp_update_installing') }
    else { Set-Busy $false }
}

function Confirm-PanelUpdateInstallation {
    return Show-ModernConfirmDialog `
        -Title (Get-GesherText 'cp_update_title') `
        -Message (Get-GesherText 'cp_update_confirm' @($script:UpdateState.Release.Version)) `
        -ConfirmText (Get-GesherText 'cp_update_install') `
        -CancelText (Get-GesherText 'cp_update_cancel') `
        -IsWarning
}

function Start-PanelUpdateInstallation {
    $state = $script:UpdateState
    if ($state.Closed -or $script:IsBusy -or $state.Worker -or $state.Installer -or
        $state.Phase -ne 'Ready' -or -not $state.Download) { return }
    $state.PromptPending = $false
    $state.Phase = 'Confirming'
    Update-PanelUpdateView
    try {
        if (-not (Confirm-PanelUpdateInstallation) -or $state.Closed) {
            $state.Phase = 'Ready'
            Update-PanelUpdateView
            return
        }
        $state.Phase = 'Installing'
        Set-PanelInstallationBusy $true
        Set-PanelUpdateStatus 'cp_update_installing'
        # Revalidating a large downloaded installer can take time on slow disks.
        # Validation and process creation run off the dispatcher as well.
        $state.Worker = New-PanelUpdateWorker -operation Install -release $state.Download
    } catch {
        $state.Phase = 'Ready'
        Set-PanelInstallationBusy $false
        Set-PanelUpdateStatus 'cp_update_install_failed' @() $_.Exception.Message
    }
    Update-PanelUpdateView
}

function Complete-PanelUpdateInstallation {
    $state = $script:UpdateState
    if (-not $state.Installer -or -not $state.Installer.HasExited) { return }
    $exitCode = $state.Installer.ExitCode
    $state.Installer.Dispose()
    $state.Installer = $null
    try {
        $state.CurrentVersion = Get-GesherInstalledVersion -InstallDirectory $here
        if ($exitCode -eq 0 -and $state.CurrentVersion -ceq $state.Release.Version) {
            $state.Phase = 'Completed'
            Set-PanelUpdateStatus 'cp_update_installed_success' @($state.CurrentVersion)
        } elseif ($exitCode -in 2, 5) {
            $state.Phase = 'Available'
            Set-PanelUpdateStatus 'cp_update_setup_cancelled'
        } elseif ($exitCode -eq 0) {
            $state.Phase = 'Available'
            Set-PanelUpdateStatus 'cp_update_unverified'
        } else {
            $state.Phase = 'Available'
            Set-PanelUpdateStatus 'cp_update_install_failed' @() (Get-GesherText 'cp_update_exit_code' @($exitCode))
        }
    } catch {
        $state.Phase = 'Available'
        Set-PanelUpdateStatus 'cp_update_unverified' @() $_.Exception.Message
    } finally {
        Remove-PanelUpdateDownload $state.Download
        $state.Download = $null
        Set-PanelInstallationBusy $false
        try { Refresh-Dashboard } catch { }
    }
    Update-PanelUpdateView
}

function Invoke-PanelUpdateTick {
    $state = $script:UpdateState
    if ($state.Closed) { return }
    Complete-PanelUpdateWorker
    Complete-PanelUpdateInstallation
    # File pickers and existing confirmation dialogs run nested dispatcher loops
    # before some dashboard actions take IsBusy. Their inactive owner must not
    # start setup; it may resume an application operation after the dialog closes.
    if ($state.PromptPending -and -not $script:IsBusy -and $window.IsActive) { Start-PanelUpdateInstallation }
}

function Set-PanelAutomaticUpdateChecks([bool] $enabled) {
    $state = $script:UpdateState
    if ($state.Closed -or $state.ChangingPreference) { return }
    try {
        $preferences = [PSCustomObject]@{
            AutomaticChecks = $enabled; LastCheckUtc = $state.Preferences.LastCheckUtc
        }
        Save-GesherUpdatePreferences -StateDirectory $script:UpdateDirectory -Preferences $preferences
        $state.Preferences = $preferences
        if (-not $enabled -and $state.Worker -and $state.Worker.Automatic) { Request-PanelUpdateCancellation }
        elseif ($enabled) { Start-PanelUpdateCheck -Automatic }
    } catch { Set-PanelUpdateStatus 'cp_update_preferences_failed' @() $_.Exception.Message }
    Update-PanelUpdateView
}

function Close-PanelUpdates {
    $state = $script:UpdateState
    if ($state.Closed) { return }
    $state.Closed = $true
    $state.PromptPending = $false
    if ($state.Worker) {
        $state.Worker.CancelRequested = $true
        $state.Worker.Cancellation.Cancel()
    }
    if (-not $state.Installer -and -not $state.Worker) {
        Remove-PanelUpdateDownload $state.Download
        $state.Download = $null
    }
}

$script:UpdateState = New-PanelUpdateState (Get-GesherInstalledVersion -InstallDirectory $here) `
    (Get-GesherUpdatePreferences -StateDirectory $script:UpdateDirectory)
Update-PanelUpdateView
$btnCheckUpdate.Add_Click({ Start-PanelUpdateCheck })
$btnInstallUpdate.Add_Click({
    if ($script:UpdateState.Download) { Start-PanelUpdateInstallation }
    else { Start-PanelUpdateDownload }
})
$btnCancelUpdate.Add_Click({ Request-PanelUpdateCancellation })
$automaticUpdateChecks.Add_Checked({ Set-PanelAutomaticUpdateChecks $true })
$automaticUpdateChecks.Add_Unchecked({ Set-PanelAutomaticUpdateChecks $false })
