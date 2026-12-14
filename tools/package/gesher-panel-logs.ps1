# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Control Center log (logs\control-panel.log) and the diagnostics helper (open or export logs).
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# A diagnostic line in logs\control-panel.log; never fails the caller.
function Write-PanelLog([string] $message) {
    try {
        $directory = Split-Path -Parent $script:PanelLogFile
        if (-not (Test-Path -LiteralPath $directory)) { [void](New-Item -ItemType Directory -Path $directory) }
        [IO.File]::AppendAllText($script:PanelLogFile,
            "$([DateTime]::Now.ToString('yyyy-MM-dd HH:mm:ss')) $message`r`n", [Text.UTF8Encoding]::new($false))
    } catch { }
}

# Run collection outside the dispatcher so UAC and large logs do not freeze
# heartbeat/close processing in the Control Center.
function Start-PanelDiagnostics([string] $Action) {
    $helper = Join-Path $here 'gesher-diagnostics.ps1'
    $env:GESHER_PANEL_UI_LANGUAGE = $script:GesherUiLanguage
    # Encode literal PowerShell arguments, including a drive-root profile's
    # trailing slash. Always use the installed Windows PowerShell WPF host,
    # even if the panel itself was launched from PowerShell 7.
    $command = "& '" + $helper.Replace("'", "''") + "' -Action '" + $Action +
        "' -ProfileRoot '" + $root.Replace("'", "''") + "'"
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($command))
    $hostPath = Join-Path ([Environment]::GetFolderPath('System')) 'WindowsPowerShell\v1.0\powershell.exe'
    Start-Process -FilePath $hostPath -WindowStyle Hidden -ArgumentList @(
        '-NoProfile', '-STA', '-ExecutionPolicy', 'Bypass', '-EncodedCommand', $encoded)
}
