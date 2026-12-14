# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The installed apps: the catalog read from the runtime data, their icons, and the Apps list and its filter.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# A stamp of the apps the installed private runtime publishes for the desktop.
function Get-PublicAppStamp {
    if (-not (Test-Path -LiteralPath $script:PublicShellRoot -PathType Container)) { return '-' }
    return (@(Get-ChildItem -LiteralPath $script:PublicShellRoot -Directory | Sort-Object Name | ForEach-Object {
        $metadata = Join-Path $_.FullName 'metadata.properties'
        if (Test-Path -LiteralPath $metadata -PathType Leaf) { $_.Name + ':' + (Get-FileStamp $metadata) }
    }) -join '|')
}
# Helper to read installed applications
function Get-InstalledApps([hashtable] $ReadStamps = $null) {
    $apps = [System.Collections.Generic.List[PSObject]]::new()
    if (Test-Path -LiteralPath $script:PublicShellRoot -PathType Container) {
        foreach ($directory in Get-ChildItem -LiteralPath $script:PublicShellRoot -Directory) {
            if ($directory.Name -cnotmatch '\A[A-Za-z_][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)+\z') { continue }
            $metadata = Join-Path $directory.FullName 'metadata.properties'
            if (-not (Test-Path -LiteralPath $metadata -PathType Leaf)) { continue }
            $properties = @{}
            foreach ($line in Get-Content -LiteralPath $metadata -Encoding UTF8) {
                if ($line -match '^([a-z_]+)=(.*)$') { $properties[$Matches[1]] = ConvertFrom-PropertiesEscapes $Matches[2] }
            }
            $icon = Join-Path $directory.FullName 'icon.ico'
            if ($null -ne $ReadStamps) {
                $null = Get-FileStamp $metadata $ReadStamps
                $null = Get-FileStamp $icon $ReadStamps
                $null = Get-FileStamp (Join-Path $directory.FullName 'shortcut.properties') $ReadStamps
                $null = Get-FileStamp (Join-Path $directory.FullName 'no-launcher-activity') $ReadStamps
            }
            $apps.Add([PSCustomObject]@{
                Package = $directory.Name; Label = $(if ($properties.label) { $properties.label } else { $directory.Name })
                IconPath = $(if (Test-Path -LiteralPath $icon) { $icon } else { $null })
                Launchable = $properties.launcher -ceq 'true'; IconCandidates = @($metadata, $icon); ShellDir = $directory.FullName
            })
        }
        if ($apps.Count) { return $apps }
    }
    $packagesFile = Join-Path $root 'data/system/packages.list'
    if (-not (Test-Path -LiteralPath $packagesFile)) { return $apps }

    $lines = Get-Content -LiteralPath $packagesFile
    foreach ($line in $lines) {
        if ([string]::IsNullOrWhiteSpace($line) -or $line.StartsWith('#')) { continue }
        $parts = $line -split "`t"
        if ($parts.Count -lt 1) { continue }
        $pkg = $parts[0].Trim()
        if ([string]::IsNullOrEmpty($pkg)) { continue }

        $label = $pkg
        $iconPath = $null
        # Keep declarations even when unavailable: a later icon creation must
        # trigger observation/recovery without another shortcut rewrite.
        $iconCandidates = [System.Collections.Generic.List[string]]::new()
        $propFile = Join-Path $root "data/data/$pkg/gesher-shell/shortcut.properties"
        $candidate = Join-Path $root "data/data/$pkg/gesher-shell/icon.ico"
        $launchMarker = Join-Path $root "data/data/$pkg/gesher-shell/no-launcher-activity"
        if ($null -ne $ReadStamps) {
            $null = Get-FileStamp $propFile $ReadStamps
            $null = Get-FileStamp $candidate $ReadStamps
            $null = Get-FileStamp $launchMarker $ReadStamps
        }
        if (Test-Path -LiteralPath $propFile) {
            foreach ($propLine in Get-Content -LiteralPath $propFile) {
                if ($propLine -match '^\s*label\s*=\s*(.*)$') {
                    $raw = $Matches[1].Trim()
                    $label = [regex]::Replace($raw, '\\u([0-9a-fA-F]{4})', { param($m) [char][int]"0x$($m.Groups[1].Value)" })
                }
                if ($propLine -match '^\s*icon\s*=\s*(.*)$') {
                    $iconCandidate = $Matches[1].Trim() -replace '\\\\', '\' -replace '\\:', ':'
                    if (-not [string]::IsNullOrWhiteSpace($iconCandidate)) {
                        $iconCandidates.Add($iconCandidate)
                        if ($null -ne $ReadStamps) { $null = Get-FileStamp $iconCandidate $ReadStamps }
                        if (Test-Path -LiteralPath $iconCandidate) { $iconPath = $iconCandidate }
                    }
                }
            }
        }
        if (-not $iconPath) {
            if (Test-Path -LiteralPath $candidate) { $iconPath = $candidate }
        }

        # As a launcher's app list, "Launch" only for a package with a MAIN/LAUNCHER activity:
        # AppShell records one without (com.gesher.camera's capture activity, for example).
        $launchable = -not (Test-Path -LiteralPath $launchMarker)

        $apps.Add([PSCustomObject]@{
            Package = $pkg
            Label = $label
            IconPath = $iconPath
            Launchable = $launchable
            IconCandidates = $iconCandidates.ToArray()
        })
    }
    return $apps
}

# Share frozen decoded images within the current view and across unchanged refreshes.
function Get-PanelAppIcon([string] $path, [string] $stamp, [hashtable] $icons) {
    if ($icons.ContainsKey($path)) { return $icons[$path].Image }
    $previous = $script:ViewState.Icons[$path]
    if ($previous -and $previous.Stamp -ceq $stamp) {
        $image = $previous.Image
    } else {
        $image = [System.Windows.Media.Imaging.BitmapImage]::new()
        $image.BeginInit()
        $image.UriSource = [System.Uri]::new($path)
        # WPF's process-wide URI cache can otherwise return the old icon even
        # after its write-time/length stamp changed. OnLoad releases the file.
        $image.CreateOptions = [System.Windows.Media.Imaging.BitmapCreateOptions]::IgnoreImageCache
        $image.CacheOption = [System.Windows.Media.Imaging.BitmapCacheOption]::OnLoad
        $image.EndInit()
        $image.Freeze()
    }
    $icons[$path] = @{ Stamp = $stamp; Image = $image }
    return $image
}

# Rebuild the list only when its contents change, keeping unchanged icons decoded.
function Update-AppsView($installed, [hashtable] $ReadStamps = $null) {
    $appFiles = [System.Collections.Generic.List[string]]::new()
    $watched = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $iconStamps = @{}
    $iconStamps[$icoFile] = Get-FileStamp $icoFile $ReadStamps
    $defaultIco = if (Test-Path -LiteralPath $icoFile) { $icoFile } else { $null }
    $appFiles.Add($icoFile)
    [void]$watched.Add($icoFile)
    $signature = @(foreach ($app in $installed) {
        $shell = if ($app.PSObject.Properties['ShellDir']) { $app.ShellDir } else { Join-Path $root "data/data/$($app.Package)/gesher-shell" }
        $paths = @((Join-Path $shell 'shortcut.properties'), (Join-Path $shell 'icon.ico'), (Join-Path $shell 'no-launcher-activity'), $app.IconPath)
        if ($app.PSObject.Properties['IconCandidates']) { $paths += @($app.IconCandidates) }
        foreach ($path in $paths) {
            if ($path -and $watched.Add([string]$path)) { $appFiles.Add([string]$path) }
        }
        if ($app.IconPath -and -not $iconStamps.ContainsKey($app.IconPath)) {
            $iconStamps[$app.IconPath] = Get-FileStamp $app.IconPath $ReadStamps
        }
        "$($app.Package)`t$($app.Label)`t$($app.IconPath)`t$(if ($app.IconPath) { $iconStamps[$app.IconPath] })`t$($app.Launchable)"
    }) -join "`n"
    $signature += "`n$($iconStamps[$icoFile])"
    $separateApps = Get-SeparateWindowApps
    $signature += "`n" + (@($separateApps | Sort-Object) -join ',')
    $proxySettings = Get-ProxySettings
    $signature += "`n" + (@($proxySettings.Keys | Sort-Object | ForEach-Object { "$_=$($proxySettings[$_])" }) -join ',')
    $script:ViewState.AppFiles = $appFiles.ToArray()
    if ($script:ViewState.AppsSignature -ceq $signature) { return }

    $items = [System.Collections.Generic.List[PSObject]]::new()
    $icons = @{}
    foreach ($app in $installed) {
        $imgSource = $null
        $resolvedIco = if ($app.IconPath -and (Test-Path -LiteralPath $app.IconPath)) { $app.IconPath } else { $defaultIco }
        if ($resolvedIco) {
            try {
                $imgSource = Get-PanelAppIcon $resolvedIco $iconStamps[$resolvedIco] $icons
            } catch { }
        }
        $appProxy = $null
        $proxyText = if ($proxySettings.TryGetValue("proxy.$($app.Package)", [ref] $appProxy)) {
            Get-GesherText 'cp_proxy_app_value' @((Get-ProxyDisplayText $appProxy))
        } else { '' }
        $items.Add([PSCustomObject]@{
            Package = $app.Package
            Label = $app.Label
            IconImage = $imgSource
            SeparateWindows = $separateApps.Contains([string]$app.Package)
            LaunchVisibility = if ($app.Launchable) { [System.Windows.Visibility]::Visible } else { [System.Windows.Visibility]::Collapsed }
            ProxyText = $proxyText
            ProxyVisibility = if ($proxyText) { [System.Windows.Visibility]::Visible } else { [System.Windows.Visibility]::Collapsed }
        })
    }
    $script:ViewState.AppItems = $items
    Update-AppsFilter
    # Retain only icons used by the current view; removed apps release their entries.
    $script:ViewState.Icons = $icons
    $script:ViewState.AppsSignature = $signature
}

# Shows the installed applications whose name or package contains the search text.
function Update-AppsFilter {
    $all = $script:ViewState.AppItems
    if ($null -eq $all) { $all = @() }
    $view = Get-Variable -Name AppSearchView -Scope Script -ValueOnly -ErrorAction Ignore
    $query = if ($view -and $view.Box) { ([string]$view.Box.Text).Trim() } else { '' }
    if (-not $query) {
        $shown = $all
    } else {
        $shown = [System.Collections.Generic.List[PSObject]]::new()
        foreach ($item in $all) {
            if (([string]$item.Label).IndexOf($query, [StringComparison]::CurrentCultureIgnoreCase) -ge 0 -or
                ([string]$item.Package).IndexOf($query, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
                $shown.Add($item)
            }
        }
    }
    if (-not [Object]::ReferenceEquals($appsList.ItemsSource, $shown)) { $appsList.ItemsSource = $shown }
    if (Get-Command Update-AndroidHomeApps -ErrorAction SilentlyContinue) { Update-AndroidHomeApps }
    if ($view -and $view.Box) {
        $hasText = [bool]$view.Box.Text
        $view.Placeholder.Visibility = if ($hasText) { [System.Windows.Visibility]::Collapsed } else { [System.Windows.Visibility]::Visible }
        $view.Clear.Visibility = if ($hasText) { [System.Windows.Visibility]::Visible } else { [System.Windows.Visibility]::Collapsed }
        $view.NoMatches.Visibility = if ($query -and @($all).Count -gt 0 -and $shown.Count -eq 0) {
            [System.Windows.Visibility]::Visible
        } else { [System.Windows.Visibility]::Collapsed }
    }
}
