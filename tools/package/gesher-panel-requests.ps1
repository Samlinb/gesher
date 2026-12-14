# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Requests from Android to show App Info (ADR 0087): the request queue, the dialog and its results.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# Takes the system server's request (one line: a package, or empty for the panel itself).
# Moving it aside first means one panel shows it once, even with two panels open (the
# old and new one around "Reopen").
function Read-PanelRequest {
    $file = $script:PanelRequestFile
    if (-not (Test-Path -LiteralPath $file)) { return $null }
    # Reopen can briefly leave two consumers. Each owns its taken file, so a newer
    # request cannot overwrite one that the other panel has moved but not yet read.
    $taken = "$file.$([guid]::NewGuid().ToString('N')).taken"
    try { Move-Item -LiteralPath $file -Destination $taken -ErrorAction Stop } catch { return $null }
    try { $text = [System.IO.File]::ReadAllText($taken) } catch { $text = $null }
    Remove-Item -LiteralPath $taken -Force -ErrorAction SilentlyContinue
    if ($null -eq $text) { return $null }
    return $text.Trim()
}

# The package and result token are one immutable record (ControlCenter.publishRequest).
# A legacy single-line record has no embedded token; its old result files are taken
# only after its details become the owned visit.
function ConvertFrom-QueuedPanelRequest([string] $text) {
    if ($null -eq $text -or $text.Length -gt 1024) { return $null }
    $lines = @($text -split "`r?`n")
    while ($lines.Count -gt 1 -and $lines[-1] -eq '') { $lines = @($lines[0..($lines.Count - 2)]) }
    if ($lines.Count -gt 2) { return $null }
    $package = ConvertFrom-PanelRequest $lines[0]
    $token = if ($lines.Count -eq 2) { $lines[1] } else { '' }
    if ($token -and ($token -cnotmatch '^[0-9a-f]{32}$' -or -not $package)) { return $null }
    return [PSCustomObject]@{
        Package = $(if ($package) { $package.Package } else { $null })
        Tokens = [string[]]$(if ($token) { @($token) } else { @() })
    }
}

# Imports the old server's one-file protocol without a peek/take split. The renamed
# file is now immutable and belongs to the queue even when a different app is shown.
function Import-LegacyPanelRequest {
    if (-not (Test-Path -LiteralPath $script:PanelRequestFile)) { return }
    if (-not (Test-Path -LiteralPath $script:PanelRequestsDir)) {
        [void](New-Item -ItemType Directory -Path $script:PanelRequestsDir -Force)
    }
    if (@(Get-ChildItem -LiteralPath $script:PanelRequestsDir -Filter '*.request' -File).Count -ge 32) { return }
    $name = '{0:D19}-legacy-{1}.request' -f [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds(), [guid]::NewGuid().ToString('N')
    $owned = Join-Path $script:PanelRequestsDir $name
    try { Move-Item -LiteralPath $script:PanelRequestFile -Destination $owned -ErrorAction Stop } catch { }
}

# Claims one complete request; filtering reads an immutable filename, so another
# publisher cannot replace the inspected package with a different package's token.
# Reopen can briefly create two consumers: only the successful rename owns a visit.
function Receive-PanelRequest([string] $Package = '') {
    Import-LegacyPanelRequest
    if (-not (Test-Path -LiteralPath $script:PanelRequestsDir)) { return $null }
    foreach ($file in @(Get-ChildItem -LiteralPath $script:PanelRequestsDir -Filter '*.request' -File | Sort-Object Name)) {
        try { $request = ConvertFrom-QueuedPanelRequest ([IO.File]::ReadAllText($file.FullName)) } catch { continue }
        if ($Package -and (-not $request -or $request.Package -cne $Package)) { continue }
        $taken = "$($file.FullName).$([guid]::NewGuid().ToString('N')).taken"
        try { Move-Item -LiteralPath $file.FullName -Destination $taken -ErrorAction Stop } catch { continue }
        if ($script:PrivateDesktop) {
            try { $null = Invoke-PrivateDesktopCommand @('desktop-state', 'claim', $file.Name) }
            catch { Move-Item -LiteralPath $taken -Destination $file.FullName -ErrorAction SilentlyContinue; throw }
        }
        # The selected record is immutable. The successful rename owns the parsed
        # value too; a second read adds I/O and can lose the visit on a transient error.
        Remove-Item -LiteralPath $taken -Force -ErrorAction SilentlyContinue
        # Malformed legacy records still raise the main panel, as the old protocol did.
        if (-not $request) { $request = [PSCustomObject]@{ Package = $null; Tokens = [string[]]@() } }
        return $request
    }
    return $null
}

# packages.list's install and update times (milliseconds since 1970, UTC), as local dates.
function Get-AppInstallTimes([string] $pkg) {
    if ($script:PrivateDesktop) { return $null }
    $packagesFile = Join-Path $root 'data/system/packages.list'
    if (-not (Test-Path -LiteralPath $packagesFile)) { return $null }
    foreach ($line in Get-Content -LiteralPath $packagesFile) {
        $parts = $line -split "`t"
        if ($parts.Count -lt 4 -or $parts[0].Trim() -ne $pkg) { continue }
        $times = @()
        foreach ($value in $parts[2], $parts[3]) {
            $ms = 0L
            if ([long]::TryParse($value.Trim(), [ref] $ms) -and $ms -gt 0) {
                $times += [DateTimeOffset]::FromUnixTimeMilliseconds($ms).LocalDateTime.ToString('g')
            } else { $times += $null }
        }
        return $times
    }
    return $null
}

# A visit belongs to one exact Control Center process, even if Windows reuses its PID.
function Get-PanelVisitIdentity {
    $process = [Diagnostics.Process]::GetCurrentProcess()
    try { return "$($process.Id)", "$($process.StartTime.ToFileTimeUtc())" }
    finally { $process.Dispose() }
}

function Send-PanelSettingsShown([string[]] $tokens) {
    if (-not $tokens.Count) { return }
    $script:PanelVisitReports.Enqueue(@{
        Command = 'settings-shown'; Arguments = @(Get-PanelVisitIdentity) + $tokens
        Mutations = @(); Worker = $null; RetryAfter = [DateTime]::MinValue
    })
}

function Send-PanelSettingsClosed([string[]] $tokens, [object[]] $mutations = @()) {
    if (-not $tokens.Count) { return }
    $script:PanelVisitReports.Enqueue(@{
        Command = 'settings-closed'; Arguments = @(Get-PanelVisitIdentity) + $tokens
        Mutations = $mutations; Worker = $null; RetryAfter = [DateTime]::MinValue
    })
}

# Keep reports ordered and retry transport failures while the host is alive. A
# visit's close is sent only after every settings write from that dialog returned.
function Update-PanelVisitReports {
    $report = $script:PanelVisitReports.Peek()
    if ($report.Worker) {
        if (-not (Test-PanelSpecialAccessDone $report.Worker)) { return }
        $result = Receive-PanelSpecialAccess $report.Worker
        $report.Worker = $null
        # An absent device has no waiting request. An older server has no shown API.
        if ($result.ExitCode -in 0, 3, 4) {
            $null = $script:PanelVisitReports.Dequeue()
            return
        }
        Write-PanelLog "$($report.Command): delivery failed ($($result.ExitCode))"
        $report.RetryAfter = [DateTime]::UtcNow.AddSeconds(1)
    }
    if ($report.RetryAfter -gt [DateTime]::UtcNow) { return }
    foreach ($mutation in $report.Mutations) {
        if (-not (Test-PanelSpecialAccessDone $mutation)) { return }
    }
    $report.Worker = Start-PanelSpecialAccess $report.Arguments $report.Command
}

# The panel window is already closed; give a committed choice its terminal report
# before the host process exits. A failed device cannot leave this process waiting.
function Complete-PanelVisitReportsOnExit([int] $timeoutMs = (2 * $script:SpecialAccessTimeoutMs + 1000)) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    while ($script:PanelVisitReports.Count -gt 0 -and $watch.ElapsedMilliseconds -lt $timeoutMs) {
        try { Update-PanelVisitReports } catch { Write-PanelLog "closing Settings visit: $($_.Exception.Message)" }
        if ($script:PanelVisitReports.Count) { Start-Sleep -Milliseconds 50 }
    }
}

# A request from the system server: one package name. $null for anything else.
function ConvertFrom-PanelRequest([string] $text) {
    if ($null -eq $text) { return $null }
    if ($text -cmatch '^([A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+)$' -and $Matches[1].Length -le 255) {
        return [PSCustomObject]@{ Package = $Matches[1] }
    }
    return $null
}

# Takes the result tokens of the requests waiting for this package's details: each a file
# named by its token, holding the package. Taken files are removed (reported on close).
function Receive-PanelResultTokens([string] $pkg) {
    $tokens = [Collections.Generic.List[string]]::new()
    if (-not $pkg -or -not (Test-Path -LiteralPath $script:PanelResultsDir)) { return $tokens.ToArray() }
    foreach ($file in @(Get-ChildItem -LiteralPath $script:PanelResultsDir -File -ErrorAction SilentlyContinue)) {
        if ($file.Name -cnotmatch '^[0-9a-f]{32}$') { continue }
        try { $owner = [IO.File]::ReadAllText($file.FullName).Trim() } catch { continue }
        if ($owner -cne $pkg) { continue }
        # The device may be reading the file: retry briefly. A token is reported even if its
        # file stays; the device answers each token once and removes its file then.
        foreach ($attempt in 1..5) {
            try { [IO.File]::Delete($file.FullName); break } catch { Start-Sleep -Milliseconds 20 }
        }
        $tokens.Add($file.Name)
    }
    return $tokens.ToArray()
}

# Records the package whose details are shown for a request ($null: none), for
# ControlCenter.publishRequest. Written before the request is taken.
function Set-PanelShowing([string] $pkg) {
    try {
        if ($pkg) { [IO.File]::WriteAllText($script:PanelShowingFile, $pkg) }
        elseif (Test-Path -LiteralPath $script:PanelShowingFile) { [IO.File]::Delete($script:PanelShowingFile) }
    } catch { Write-PanelLog "showing marker: $($_.Exception.Message)" }
}

# Adds result tokens to the details shown, once each.
function Add-PanelShowingTokens([string[]] $tokens) {
    $added = [Collections.Generic.List[string]]::new()
    foreach ($token in $tokens) {
        if ($token -and -not $script:ShowingTokens.Contains($token)) {
            $script:ShowingTokens.Add($token)
            $added.Add($token)
        }
    }
    if ($script:SettingsVisitVisible) { Send-PanelSettingsShown $added.ToArray() }
}

# FromList: the user opened it from the app list, rather than an app from Settings' screens.
function Show-AppInfoDialog([string] $pkg, [switch] $FromList, [System.Windows.Window] $OwnerWindow = $null) {
    # A request for an app the search hides shows the whole list again.
    $search = Get-Variable -Name AppSearchView -Scope Script -ValueOnly -ErrorAction Ignore
    if ($search -and $search.Box -and $search.Box.Text -and
        -not ($appsList.ItemsSource | Where-Object { $_.Package -eq $pkg })) {
        $search.Box.Clear()
    }
    $item = $appsList.ItemsSource | Where-Object { $_.Package -eq $pkg } | Select-Object -First 1
    if (-not $item) {
        Refresh-Dashboard
        $item = $appsList.ItemsSource | Where-Object { $_.Package -eq $pkg } | Select-Object -First 1
    }
    if (-not $item) { return }
    if ($appsList) {
        if ($appsList.PSObject.Properties['SelectedItem']) { $appsList.SelectedItem = $item }
        if ($appsList.PSObject.Methods['ScrollIntoView']) { $appsList.ScrollIntoView($item) }
    }
    $label = if ($item.Label) { [string]$item.Label } else { $pkg }
    $lines = @()
    $times = Get-AppInstallTimes $pkg
    if ($times) {
        if ($times[0]) { $lines += Get-GesherText 'cp_app_info_installed' @($times[0]) }
        if ($times[1] -and $times[1] -ne $times[0]) { $lines += Get-GesherText 'cp_app_info_updated' @($times[1]) }
    }
    $message = if ($lines.Count -gt 0) { $lines -join "`n" } else { $label }
    # The dialog opens at once; the device's switches load in the background. From the
    # app list, a stopped device is not started for them (the dialog says so).
    $null = Show-ModernConfirmDialog `
        -Title $label `
        -SubTitle $pkg `
        -Message $message `
        -Detail (Get-GesherText $(if ($FromList) { 'cp_app_info_detail_list' } else { 'cp_app_info_detail' })) `
        -CancelText (Get-GesherText 'cp_app_info_close') `
        -IconImage $item.IconImage `
        -SpecialAccessPackage $pkg `
        -OwnerWindow $OwnerWindow `
        -CloseOnly
}

# Shows a pending request: brings the panel to the front and, for a package, its details.
# The details shown and the result tokens of the requests they answer: a request for the
# app already shown joins it instead of opening the details again after they close.
$script:ShowingAppInfo = $false
$script:ShowingPackage = $null
$script:ShowingTokens = [Collections.Generic.List[string]]::new()
$script:SettingsVisitVisible = $false
$script:SettingsVisitMutations = @()
$script:PanelVisitReports = [Collections.Generic.Queue[hashtable]]::new()
function Invoke-PanelRequest {
    # Another start signalled: come to the front even while busy or showing a dialog.
    $raise = $false
    if ($script:PanelShowEvent) { try { $raise = $script:PanelShowEvent.WaitOne(0) } catch { } }
    # The dialog runs a nested message loop in which this timer keeps ticking.
    $request = $null
    if ($script:ShowingAppInfo -and $script:ShowingPackage -and -not $script:IsBusy) {
        # Only immutable records for this dialog join it; other packages stay queued.
        # Bound dispatcher work even if tokenless callers keep refilling the queue.
        for ($claimed = 0; $claimed -lt 32; $claimed++) {
            $joined = Receive-PanelRequest $script:ShowingPackage
            if (-not $joined) { break }
            Add-PanelShowingTokens $joined.Tokens
            $raise = $true
        }
        Add-PanelShowingTokens (Receive-PanelResultTokens $script:ShowingPackage)
    } elseif (-not $script:IsBusy -and -not $script:ShowingAppInfo) {
        $request = Receive-PanelRequest
    }
    if ($null -ne $request) { $raise = $true }
    if (-not $raise) { return }
    if ($window.WindowState -eq [System.Windows.WindowState]::Minimized) {
        $window.WindowState = [System.Windows.WindowState]::Normal
    }
    $window.Topmost = $true
    $window.Topmost = $false
    $null = $window.Activate()
    if ($request -and $request.Package) {
        $script:ShowingAppInfo = $true
        $script:ShowingPackage = $request.Package
        $script:ShowingTokens.Clear()
        # Only legacy publishers use this marker; queue ownership never depends on it.
        Set-PanelShowing $request.Package
        Add-PanelShowingTokens $request.Tokens
        Add-PanelShowingTokens (Receive-PanelResultTokens $request.Package)
        try { Show-AppInfoDialog $request.Package }
        finally {
            $tokens = $script:ShowingTokens.ToArray()
            $script:ShowingTokens.Clear()
            $script:ShowingPackage = $null
            $script:ShowingAppInfo = $false
            $script:SettingsVisitVisible = $false
            Set-PanelShowing $null
            if ($tokens.Count) { Send-PanelSettingsClosed $tokens $script:SettingsVisitMutations }
            $script:SettingsVisitMutations = @()
        }
    }
}
