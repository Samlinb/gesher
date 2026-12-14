# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Settings > Camera and media: the image picker fallback switch.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

function Update-CameraView {
    if ($null -eq $cameraImagePickerFallback) { return }
    $script:UpdatingCameraView = $true
    try { $cameraImagePickerFallback.IsChecked = [bool](Get-CameraImagePickerEnabled) }
    finally { $script:UpdatingCameraView = $false }
}

function Set-PanelCameraImagePickerFallback([bool] $enabled) {
    if ($script:UpdatingCameraView) { return }
    try {
        Set-CameraImagePickerEnabled $enabled
        $statusMessage.Text = Get-GesherText 'cp_camera_image_picker_saved'
    } catch {
        Show-ModernMessageDialog -Title (Get-GesherText 'cp_title') -Message (Get-GesherText 'cp_camera_image_picker_failed' @($_.Exception.Message)) -IsError $true
        Update-CameraView
    }
}

$cameraImagePickerFallback.Add_Checked({ Set-PanelCameraImagePickerFallback $true })
$cameraImagePickerFallback.Add_Unchecked({ Set-PanelCameraImagePickerFallback $false })
