# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Gesher's saved settings the Control Center edits: the camera image picker, PC storage and separate app windows.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# Camera image-picker fallback setting (data/system/camera.properties).
function Get-CameraImagePickerEnabled {
    if ([string]::IsNullOrEmpty($script:CameraFile) -or -not (Test-Path -LiteralPath $script:CameraFile)) { return $false }
    $enabled = $false
    try {
        foreach ($line in Get-Content -LiteralPath $script:CameraFile) {
            if ($line -match '^\s*image_picker_fallback\s*[=:]\s*(.+?)\s*$') {
                $enabled = ($Matches[1].Trim().ToLowerInvariant() -eq 'true')
            }
        }
    } catch { return $false }
    return $enabled
}

function Set-CameraImagePickerEnabled([bool] $enabled) {
    if ($script:PrivateDesktop) {
        $null = Invoke-PrivateDesktopCommand @('desktop-settings', 'camera', $enabled.ToString().ToLowerInvariant())
        Sync-PrivateDesktopState; return
    }
    $lines = [System.Collections.Generic.List[string]]::new()
    if (Test-Path -LiteralPath $script:CameraFile) {
        foreach ($line in Get-Content -LiteralPath $script:CameraFile) {
            if ($line -match '^\s*image_picker_fallback\s*[=:]') { continue }
            $lines.Add($line)
        }
    } else {
        $lines.Add('#Gesher camera settings')
    }
    if ($enabled) { $lines.Add('image_picker_fallback=true') }
    $directory = Split-Path -Parent $script:CameraFile
    if (-not (Test-Path -LiteralPath $directory)) { [void](New-Item -ItemType Directory -Path $directory) }
    # The system server reads the file at any time: write a sibling, then move it into place.
    $temporary = $script:CameraFile + '.tmp'
    [IO.File]::WriteAllLines($temporary, $lines, [Text.UTF8Encoding]::new($false))
    Move-Item -LiteralPath $temporary -Destination $script:CameraFile -Force
}

# PC non-system storage settings (data/system/pc-storage.properties).
function Get-PcStorageSettings {
    $result = @{ Enabled = $false; Drives = [string[]]@() }
    if ([string]::IsNullOrEmpty($script:PcStorageFile) -or -not (Test-Path -LiteralPath $script:PcStorageFile)) { return $result }
    try {
        foreach ($line in Get-Content -LiteralPath $script:PcStorageFile) {
            if ($line -match '^\s*pc_storage_enabled\s*[=:]\s*(.+?)\s*$') {
                $result.Enabled = ($Matches[1].Trim().ToLowerInvariant() -eq 'true')
            } elseif ($line -match '^\s*pc_drives\s*[=:]\s*(.*?)\s*$') {
                $drivesList = [System.Collections.Generic.List[string]]::new()
                $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
                foreach ($part in ($Matches[1] -split ',')) {
                    $letter = $part.Trim().TrimEnd('\', ':').ToUpperInvariant()
                    if ($letter -match '\A[A-Z]\z' -and $seen.Add($letter)) {
                        $drivesList.Add($letter)
                    }
                }
                $result.Drives = $drivesList.ToArray()
            }
        }
    } catch { return @{ Enabled = $false; Drives = [string[]]@() } }
    return $result
}

function Set-PcStorageSettings([bool] $enabled, [string[]] $drives) {
    if ($script:PrivateDesktop) {
        $clean = @($drives | ForEach-Object { $_.Trim().TrimEnd('\', ':').ToUpperInvariant() } | Where-Object { $_ -cmatch '\A[A-Z]\z' } | Select-Object -Unique) -join ','
        if (-not $clean) { $clean = '-' }
        $null = Invoke-PrivateDesktopCommand @('desktop-settings', 'storage', $enabled.ToString().ToLowerInvariant(), $clean)
        Sync-PrivateDesktopState; return
    }
    $lines = [System.Collections.Generic.List[string]]::new()
    if (Test-Path -LiteralPath $script:PcStorageFile) {
        foreach ($line in Get-Content -LiteralPath $script:PcStorageFile) {
            if ($line -match '^\s*(pc_storage_enabled|pc_drives)\s*[=:]') { continue }
            $lines.Add($line)
        }
    } else {
        $lines.Add('#Gesher PC non-system storage settings')
    }
    $lines.Add('pc_storage_enabled=' + $(if ($enabled) { 'true' } else { 'false' }))
    $cleanDrives = [System.Collections.Generic.List[string]]::new()
    $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    if ($null -ne $drives) {
        foreach ($drive in $drives) {
            if ([string]::IsNullOrWhiteSpace($drive)) { continue }
            $letter = $drive.Trim().TrimEnd('\', ':').ToUpperInvariant()
            if ($letter -match '\A[A-Z]\z' -and $seen.Add($letter)) {
                $cleanDrives.Add($letter)
            }
        }
    }
    $lines.Add('pc_drives=' + ($cleanDrives -join ','))
    $directory = Split-Path -Parent $script:PcStorageFile
    if (-not (Test-Path -LiteralPath $directory)) { [void](New-Item -ItemType Directory -Path $directory) }
    # The system server reads the file at any time: write a sibling, then move it into place.
    $temporary = $script:PcStorageFile + '.tmp'
    [IO.File]::WriteAllLines($temporary, $lines, [Text.UTF8Encoding]::new($false))
    Move-Item -LiteralPath $temporary -Destination $script:PcStorageFile -Force
}

# Packages whose tasks are windows of their own (AppWindows.java's file).
function Get-SeparateWindowApps {
    $set = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    if (-not (Test-Path -LiteralPath $script:AppWindowsFile)) { return ,$set }
    foreach ($line in Get-Content -LiteralPath $script:AppWindowsFile) {
        if ($line -match '^\s*separate\.([A-Za-z0-9_.]+)\s*[=:]\s*true\s*$') { [void]$set.Add($Matches[1]) }
    }
    return ,$set
}

# Saves whether an app's tasks are windows of their own (from its next start).
function Set-AppSeparateWindows([string] $pkg, [bool] $separate) {
    if ($script:PrivateDesktop) {
        $mode = if ($separate) { 'separate' } else { 'shared' }
        $null = Invoke-PrivateDesktopCommand @('windows', $pkg, $mode)
        Sync-PrivateDesktopState; return
    }
    if ($pkg -cnotmatch '\A[A-Za-z0-9_.]+\z') { return }
    $lines = [System.Collections.Generic.List[string]]::new()
    if (Test-Path -LiteralPath $script:AppWindowsFile) {
        foreach ($line in Get-Content -LiteralPath $script:AppWindowsFile) {
            if ($line -match ('^\s*separate\.' + [regex]::Escape($pkg) + '\s*[=:]')) { continue }
            $lines.Add($line)
        }
    } else {
        $lines.Add('#Gesher''s app windows: gesher-app windows PACKAGE separate|shared')
    }
    if ($separate) { $lines.Add("separate.$pkg=true") }
    $directory = Split-Path -Parent $script:AppWindowsFile
    if (-not (Test-Path -LiteralPath $directory)) { [void](New-Item -ItemType Directory -Path $directory) }
    [IO.File]::WriteAllLines($script:AppWindowsFile, $lines, [Text.UTF8Encoding]::new($false))
}
