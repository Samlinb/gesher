# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Special app access (SpecialAccess.java) read and set in the background for App Info.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# Android Settings' special app access switches the App info shows (SpecialAccess.java):
# the app-op's public name, or a settings: choice that is not an app-op (battery
# optimization), and its label. The device lists only those the app requests.
$script:SpecialAccessLabels = [ordered]@{
    'android:system_alert_window' = 'cp_access_overlay'
    'android:request_install_packages' = 'cp_access_install'
    'android:write_settings' = 'cp_access_write_settings'
    'android:get_usage_stats' = 'cp_access_usage'
    'android:manage_external_storage' = 'cp_access_all_files'
    'settings:ignore_battery_optimizations' = 'cp_access_battery'
}
$script:SpecialAccessTimeoutMs = 120000
# Background queries whose dialog closed before they answered; the live timer disposes them.
$script:OrphanSpecialAccessWorkers = [Collections.Generic.List[object]]::new()

# The device's answer (gesher-app special-access): "special-access<TAB>op<TAB>allowed|denied"
# lines, with "<TAB>fixed" when the switch cannot change it, among the launcher's other
# output. Unknown switches are left out.
function ConvertFrom-SpecialAccessOutput([string[]] $lines) {
    $switches = [Collections.Generic.List[object]]::new()
    foreach ($line in $lines) {
        if ($line -cmatch '^special-access\t((?:android|settings):[a-z_]+)\t(allowed|denied)(\tfixed)?\s*$' -and
                @($script:SpecialAccessLabels.Keys) -ccontains $Matches[1]) {
            $switches.Add([PSCustomObject]@{ Op = $Matches[1]; Allowed = ($Matches[2] -eq 'allowed'); Fixed = [bool]$Matches[3] })
        }
    }
    return $switches.ToArray()
}

# Runs gesher-app special-access in its own process (the script ends with exit), hidden;
# the device authenticates it as the host shell. Returns its exit code and output lines.
# Runs in a background runspace for the dialog (Start-PanelSpecialAccess): never on the UI thread.
function Invoke-PanelSpecialAccess([string[]] $arguments,
        [ValidateSet('special-access', 'device-admin', 'settings-shown', 'settings-closed')] [string] $command = 'special-access') {
    $appScript = Join-Path $here 'gesher-app.ps1'
    $system = [Environment]::GetFolderPath('System')
    $info = [System.Diagnostics.ProcessStartInfo]::new((Join-Path $system 'WindowsPowerShell\v1.0\powershell.exe'))
    # Every argument was checked against a fixed pattern: no quoting is needed.
    $info.Arguments = '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $appScript + '" ' + $command + ' ' + ($arguments -join ' ')
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    $process = [System.Diagnostics.Process]::Start($info)
    try {
        $output = $process.StandardOutput.ReadToEndAsync()
        $errors = $process.StandardError.ReadToEndAsync()
        if (-not $process.WaitForExit($script:SpecialAccessTimeoutMs)) {
            # The launcher's dalvikvm is a child of this PowerShell: end the whole tree.
            try {
                $kill = [System.Diagnostics.ProcessStartInfo]::new((Join-Path $system 'taskkill.exe'), "/PID $($process.Id) /T /F")
                $kill.UseShellExecute = $false; $kill.CreateNoWindow = $true
                $killer = [System.Diagnostics.Process]::Start($kill)
                $null = $killer.WaitForExit(10000); $killer.Dispose()
            } catch { }
            try { if (-not $process.HasExited) { $process.Kill() } } catch { }
            return [PSCustomObject]@{ ExitCode = -1; Lines = @() }
        }
        $process.WaitForExit()
        $null = $errors.Result
        # A separate elevated process returns only its exit code. Read the
        # resulting state once through the authenticated status operation.
        if ($command -eq 'device-admin' -and $arguments.Count -eq 2 -and $arguments[1] -ceq 'revoke' -and
                $process.ExitCode -eq 0 -and [string]::IsNullOrWhiteSpace($output.Result)) {
            return Invoke-PanelSpecialAccess @($arguments[0]) 'device-admin'
        }
        return [PSCustomObject]@{ ExitCode = $process.ExitCode; Lines = @($output.Result -split "`r?`n") }
    } finally { $process.Dispose() }
}

# Starts Invoke-PanelSpecialAccess in a background runspace; poll it with
# Test-PanelSpecialAccessDone and take its answer with Receive-PanelSpecialAccess.
function Start-PanelSpecialAccess([string[]] $arguments, [string] $command = 'special-access') {
    $powerShell = [PowerShell]::Create()
    try {
        $body = "param(`$here, `$timeout, `$arguments, `$command)`n`$script:SpecialAccessTimeoutMs = `$timeout`n" +
            "function Invoke-PanelSpecialAccess {`n$((Get-Command Invoke-PanelSpecialAccess).Definition)`n}`n" +
            "Invoke-PanelSpecialAccess `$arguments `$command"
        $null = $powerShell.AddScript($body).AddArgument($here).AddArgument($script:SpecialAccessTimeoutMs).AddArgument([string[]]$arguments).AddArgument($command)
        return [PSCustomObject]@{ PowerShell = $powerShell; Handle = $powerShell.BeginInvoke() }
    } catch {
        $powerShell.Dispose()
        throw
    }
}

function Test-PanelSpecialAccessDone($worker) {
    return [bool]$worker.Handle.IsCompleted
}

function Receive-PanelSpecialAccess($worker) {
    try {
        $results = @($worker.PowerShell.EndInvoke($worker.Handle))
        foreach ($failure in @($worker.PowerShell.Streams.Error)) { Write-PanelLog "special access: $failure" }
        $last = if ($results.Count) { $results[-1] } else { $null }
        if ($last -and $last.PSObject.Properties['ExitCode']) { return $last }
        Write-PanelLog 'special access: the background query returned no result'
    } catch { Write-PanelLog "special access: $($_.Exception.Message)" }
    finally { try { $worker.PowerShell.Dispose() } catch { } }
    return [PSCustomObject]@{ ExitCode = -1; Lines = @() }
}

# Disposes background queries of closed dialogs once they have finished.
function Clear-PanelSpecialAccessWorkers {
    foreach ($worker in @($script:OrphanSpecialAccessWorkers)) {
        if (Test-PanelSpecialAccessDone $worker) {
            $null = Receive-PanelSpecialAccess $worker
            [void]$script:OrphanSpecialAccessWorkers.Remove($worker)
        }
    }
    if ($script:PanelVisitReports -and $script:PanelVisitReports.Count) { Update-PanelVisitReports }
}

function Test-PanelPackageName([string] $pkg) {
    return $pkg -cmatch '^[A-Za-z][A-Za-z0-9_]*(\.[A-Za-z][A-Za-z0-9_]*)+$' -and $pkg.Length -le 255
}

function Test-PanelSpecialAccessOp([string] $op) {
    # The ordered table's lookup ignores case; the device's op names do not.
    return @($script:SpecialAccessLabels.Keys) -ccontains $op
}

# A query's answer: the switches (one array, possibly empty: an app requesting none), or
# $null when the device could not answer.
function Read-AppSpecialAccessResult($result) {
    if ($null -eq $result -or $result.ExitCode -ne 0) { return $null }
    return ,@(ConvertFrom-SpecialAccessOutput $result.Lines)
}

# A change's answer: the switch's state afterwards, or $null on failure.
function Read-SetSpecialAccessResult($result, [string] $op) {
    if ($null -eq $result -or $result.ExitCode -ne 0) { return $null }
    $answer = @(ConvertFrom-SpecialAccessOutput $result.Lines) | Where-Object { $_.Op -ceq $op } | Select-Object -First 1
    if (-not $answer) { return $null }
    return [bool]$answer.Allowed
}

# Synchronous forms (diagnostics and tests; the dialog uses the background worker).
function Get-AppSpecialAccess([string] $pkg) {
    if (-not (Test-PanelPackageName $pkg)) { return $null }
    return Read-AppSpecialAccessResult (Invoke-PanelSpecialAccess @($pkg))
}

function Set-AppSpecialAccess([string] $pkg, [string] $op, [bool] $allow) {
    if (-not (Test-PanelPackageName $pkg) -or -not (Test-PanelSpecialAccessOp $op)) { return $null }
    return Read-SetSpecialAccessResult (Invoke-PanelSpecialAccess @($pkg, $op, $(if ($allow) { 'allow' } else { 'deny' }))) $op
}
