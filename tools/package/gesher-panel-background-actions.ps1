# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Runtime actions (start/stop, install, uninstall, microG, store) run off the WPF dispatcher.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

. (Join-Path $here 'gesher-panel-actions.ps1')

function Start-PanelAction([string] $operation, $request, [string] $message = '') {
    $state = $script:ActionState
    # A confirmed close waits for no new operation.
    if ($state.Closed -or $state.CloseRequested -or $state.Worker -or $state.Completing -or $script:IsBusy -or
        $script:UpdateState.Phase -in 'Confirming', 'Installing') { return $false }
    Set-Busy $true $message
    $state.Message = $statusMessage.Text
    try {
        $state.Worker = New-PanelActionWorker $operation $request
        return $true
    } catch {
        try { Show-ModernMessageDialog -Title (Get-GesherText 'cp_title') -Message $_.Exception.Message -IsError $true }
        finally { Complete-DashboardAction }
        return $false
    }
}

function Complete-PanelAction {
    $state = $script:ActionState
    $worker = $state.Worker
    if (-not $worker -or -not $worker.Handle.IsCompleted -or $state.Completing) { return }
    $state.Completing = $true
    $failures = [Collections.Generic.List[string]]::new()
    $cancelled = $false
    try {
        try {
            $results = @($worker.PowerShell.EndInvoke($worker.Handle))
            foreach ($result in $results) {
                if ($result.Cancelled) { $cancelled = $true }
                foreach ($failure in $result.Errors) {
                    if ($failure) { $failures.Add([string]$failure) }
                }
            }
            # A terminating runspace error can complete without producing the
            # structured result; don't acknowledge an unobserved action as success.
            if ($results.Count -ne 1) { throw 'Dashboard operation did not return a result.' }
        } catch { $failures.Add($_.Exception.Message) }
        finally {
            try { $worker.PowerShell.Dispose() }
            catch { $failures.Add($_.Exception.Message) }
            finally {
                if ($worker.Cancel) { $worker.Cancel.Dispose() }
                $worker.Disposed = $true; $state.Worker = $null
            }
        }
        if ($failures.Count) {
            Show-ModernMessageDialog -Title (Get-GesherText 'cp_title') -Message ($failures -join "`n`n") -IsError $true
        }
    } finally {
        try { Complete-DashboardAction } finally {
            $state.Completing = $false
            # The refreshed dashboard shows what the stopped operation left done.
            if ($cancelled) { $statusMessage.Text = Get-GesherText 'cp_action_stopped' }
        }
    }
}

# Asks the running operation to stop: the worker ends its helper processes and
# then completes as usual. False when there is no operation left to stop.
function Request-PanelActionStop {
    $worker = $script:ActionState.Worker
    if (-not $worker -or $worker.Handle.IsCompleted -or -not $worker.Cancel) { return $false }
    [void]$worker.Cancel.Set()
    $statusMessage.Text = Get-GesherText 'cp_action_stopping'
    return $true
}

# Closing the window while an operation runs: the user may stop it, and the
# window closes once it has stopped (Complete-PanelActionClose), or keep waiting.
function Confirm-PanelActionStop {
    $state = $script:ActionState
    if ($state.CloseRequested) { $statusMessage.Text = Get-GesherText 'cp_action_stopping'; return }
    $confirmed = Show-ModernConfirmDialog -Title (Get-GesherText 'cp_action_stop_title') `
        -Message (Get-GesherText 'cp_action_stop_message') -Detail $state.Message `
        -ConfirmText (Get-GesherText 'cp_action_stop') -CancelText (Get-GesherText 'cp_action_keep') -IsWarning -CancelIsDefault
    if (-not $confirmed) {
        if ($state.Worker) { $statusMessage.Text = $state.Message }
        return
    }
    # The operation may have finished while the question was open; close then too.
    $state.CloseRequested = $true
    [void](Request-PanelActionStop)
}

# On the heartbeat (never inside Closing): close a window whose stop has finished.
function Complete-PanelActionClose {
    $state = $script:ActionState
    if (-not $state.CloseRequested -or $state.Closed -or $state.Worker -or $state.Completing) { return }
    $state.CloseRequested = $false
    $window.Close()
}

function Test-PanelActionClose {
    # Completion releases ownership even if the dashboard's subsequent refresh
    # needs a retry. A transient read failure must not trap an otherwise idle UI.
    try { Complete-PanelAction } catch { }
    if ($script:ActionState.Worker -or $script:ActionState.Completing) {
        $statusMessage.Text = Get-GesherText 'cp_action_finish'
        return $false
    }
    return $true
}
