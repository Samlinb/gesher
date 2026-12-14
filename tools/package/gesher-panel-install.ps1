# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Installing apps: Aurora Store, the APK picker and dropped files.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# Store Handlers
$btnInstallStore.Add_Click({
    [void](Start-PanelAction 'Store' @{} (Get-GesherText 'cp_downloading' @('Aurora Store')))
})

$btnOpenStore.Add_Click({
    if ($script:IsBusy) { return }
    Start-Process -FilePath (Join-Path $here 'gesher-launch.exe') -ArgumentList 'launch', 'com.aurora.store' -WindowStyle Hidden
})

# Every install requested through the launcher, Apps page, or drag-and-drop
# uses the same Android-style floating confirmation before touching app data.
function Invoke-AndroidInstallConfirmation([string[]] $files) {
    if ($script:IsBusy -or -not $files -or $files.Count -eq 0) { return }
    $firstFile = [IO.Path]::GetFileName($files[0])
    $caption = if ($files.Count -eq 1) { $firstFile } else { "$firstFile (+$($files.Count - 1))" }
    $confirmed = Show-ModernConfirmDialog -Title (Get-GesherText 'android_install_title') -Message $caption -Detail (Get-GesherText 'android_install_desc') -ConfirmText (Get-GesherText 'android_install_action') -CancelText (Get-GesherText 'android_cancel')
    if ($confirmed) {
        [void](Start-PanelAction 'Install' @{ Files = @($files) } (Get-GesherText 'cp_installing' @($firstFile)))
    }
}

# Install APK Button Handler
$btnInstallApk.Add_Click({
    if ($script:IsBusy) { return }
    $ofd = [Microsoft.Win32.OpenFileDialog]::new()
    $ofd.Filter = "Android Packages (*.apk;*.apks;*.xapk;*.apkm;*.apk+)|*.apk;*.apks;*.xapk;*.apkm;*.apk+|All Files (*.*)|*.*"
    if ($ofd.ShowDialog() -eq $true) {
        $file = $ofd.FileName
        $fileName = [System.IO.Path]::GetFileName($file)
        Invoke-AndroidInstallConfirmation @($file)
    }
})

# Drag & Drop Handler
function Invoke-PanelFileDrop($e) {
    if ($script:IsBusy) { return }
    if ($e.Data.GetDataPresent([System.Windows.DataFormats]::FileDrop)) {
        $files = $e.Data.GetData([System.Windows.DataFormats]::FileDrop)
        $packages = @($files | Where-Object { [IO.Path]::GetExtension($_).ToLowerInvariant() -in '.apk', '.apks', '.xapk', '.apkm', '.apk+' })
        if ($packages.Count) {
            Invoke-AndroidInstallConfirmation @($packages)
        }
    }
}
$window.Add_Drop({ param($sender, $e) Invoke-PanelFileDrop $e })
# A text box refuses dropped files on its own; files dropped on the search box
# install like anywhere else in the window, while dragged text still searches.
$searchFileDragOver = {
    param($sender, $e)
    if ($e.Data.GetDataPresent([System.Windows.DataFormats]::FileDrop)) {
        $e.Effects = if ($window.AllowDrop) { [System.Windows.DragDropEffects]::Copy } else { [System.Windows.DragDropEffects]::None }
        $e.Handled = $true
    }
}
$script:AppSearchView.Box.Add_PreviewDragEnter($searchFileDragOver)
$script:AppSearchView.Box.Add_PreviewDragOver($searchFileDragOver)
$script:AppSearchView.Box.Add_PreviewDrop({
    param($sender, $e)
    if ($e.Data.GetDataPresent([System.Windows.DataFormats]::FileDrop)) {
        $e.Handled = $true
        Invoke-PanelFileDrop $e
    }
})
