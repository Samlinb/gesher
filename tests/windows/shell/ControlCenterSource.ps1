# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Dot-source to define Get-ControlCenterSource: the Control Center script as one
# text, each module that gesher-control-panel.ps1 dot-sources at top level inlined
# at its dot-source line. Checks that take production functions or top-level
# statements from the panel see them in the order the panel runs them. The shared
# helpers the panel loads (the view loader, the action worker and the native
# helpers) are separate files that checks read on their own, so they stay as they are.
$script:ControlCenterSharedHelpers = @('gesher-panel-view.ps1', 'gesher-panel-actions.ps1', 'gesher-panel-native.ps1')

function Get-ControlCenterSource([string] $PanelPath) {
    $panel = [IO.Path]::GetFullPath($PanelPath)
    $script:ControlCenterDirectory = Split-Path -Parent $panel
    $inline = [System.Text.RegularExpressions.MatchEvaluator] {
        param($match)
        $module = $match.Groups[1].Value
        if ($script:ControlCenterSharedHelpers -contains $module) { return $match.Value }
        return [IO.File]::ReadAllText((Join-Path $script:ControlCenterDirectory $module)).TrimEnd()
    }
    return [regex]::Replace([IO.File]::ReadAllText($panel),
        "(?m)^\. \(Join-Path \`$here '(gesher-panel-[a-z-]+\.ps1)'\)(?=\r?$)", $inline)
}
