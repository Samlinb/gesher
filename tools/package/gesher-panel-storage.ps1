# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Settings > Storage: PC storage and its drives.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

function Get-AvailablePcDrives {
    try {
        return @([System.IO.DriveInfo]::GetDrives() | Where-Object { $_.DriveType -in 'Fixed', 'Removable' } | Sort-Object Name)
    } catch {
        return @()
    }
}

function Save-PanelPcStorageSettings {
    if ($script:UpdatingPcStorageView) { return }
    try {
        $enabled = ($null -ne $pcStorageEnabled -and [bool]$pcStorageEnabled.IsChecked)
        $selectedDrives = @()
        $panelLetters = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        if ($null -ne $pcStorageDrivesPanel) {
            foreach ($child in $pcStorageDrivesPanel.Children) {
                if ($child -is [System.Windows.Controls.CheckBox]) {
                    $letter = [string]$child.Tag
                    [void]$panelLetters.Add($letter)
                    if ([bool]$child.IsChecked) {
                        $selectedDrives += $letter
                    }
                }
            }
        }
        foreach ($drive in @((Get-PcStorageSettings).Drives)) {
            $letter = [string]$drive
            if (-not [string]::IsNullOrWhiteSpace($letter) -and -not $panelLetters.Contains($letter)) {
                $selectedDrives += $letter
            }
        }
        Set-PcStorageSettings $enabled $selectedDrives
        $statusMessage.Text = Get-GesherText 'cp_pc_storage_saved'
    } catch {
        Show-ModernMessageDialog -Title (Get-GesherText 'cp_title') -Message (Get-GesherText 'cp_pc_storage_failed' @($_.Exception.Message)) -IsError $true
        Update-PcStorageView
    }
}

function Update-PcStorageView {
    if ($null -eq $pcStorageEnabled -or $null -eq $pcStorageDrivesPanel) { return }
    $script:UpdatingPcStorageView = $true
    try {
        $settings = Get-PcStorageSettings
        $pcStorageEnabled.IsChecked = [bool]$settings.Enabled
        $selectedSet = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach ($d in @($settings.Drives)) { [void]$selectedSet.Add([string]$d) }

        $drives = @(Get-AvailablePcDrives)
        $desiredLetters = @($drives | ForEach-Object { $_.Name.TrimEnd('\', ':').ToUpperInvariant() })
        $currentLetters = @(
            $pcStorageDrivesPanel.Children |
                Where-Object { $_ -is [System.Windows.Controls.CheckBox] } |
                ForEach-Object { [string]$_.Tag }
        )

        if (($desiredLetters -join ',') -ne ($currentLetters -join ',')) {
            $pcStorageDrivesPanel.Children.Clear()
            foreach ($drive in $drives) {
                $letter = $drive.Name.TrimEnd('\', ':').ToUpperInvariant()
                if ($letter -notmatch '\A[A-Z]\z') { continue }
                $label = if ($drive.IsReady -and -not [string]::IsNullOrWhiteSpace($drive.VolumeLabel)) {
                    "${letter}: ($($drive.VolumeLabel))"
                } else {
                    "${letter}:"
                }
                $box = [System.Windows.Controls.CheckBox]::new()
                $box.Content = $label
                $box.Tag = $letter
                $box.FontSize = 12
                $box.Foreground = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#475467')
                $box.Margin = [System.Windows.Thickness]::new(0, 2, 14, 2)
                $box.IsChecked = $selectedSet.Contains($letter)
                $box.Add_Checked({ Save-PanelPcStorageSettings })
                $box.Add_Unchecked({ Save-PanelPcStorageSettings })
                [void]$pcStorageDrivesPanel.Children.Add($box)
            }
        } else {
            foreach ($child in $pcStorageDrivesPanel.Children) {
                if ($child -is [System.Windows.Controls.CheckBox]) {
                    $child.IsChecked = $selectedSet.Contains([string]$child.Tag)
                }
            }
        }
    } finally {
        $script:UpdatingPcStorageView = $false
    }
}

$pcStorageEnabled.Add_Checked({ Save-PanelPcStorageSettings })
$pcStorageEnabled.Add_Unchecked({ Save-PanelPcStorageSettings })
