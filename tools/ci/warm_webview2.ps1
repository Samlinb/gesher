#Requires -Version 7
# Starts WebView2 on this runner before the test shards that use it, so that
# the runner's apparent first-start WebView2 cost is not charged to the first test.
#
# Since the 2026-12-13 GitHub-hosted Windows images (windows-2025-vs2026
# 20261213.340.1, windows-2022 20261213.394.1), the first WebView2 starts on a
# fresh runner can take over a minute while later ones take seconds, with the
# same WebView2 Runtime as before. Fresh processes with their own user data
# folders stay slow for a while and then are fast, which suggests that the cost
# belongs to the machine (files read or scanned for the first time) rather than
# to one profile; that is a hypothesis, which this step's timings test.
#
# The warm-up runs webview2_probe.exe (probes/webview: compat/webview's
# production host without Java, the same static loader as dalvikvm) with its
# own user data folder, as the runner user the tests run as, and waits for the
# environment and controller ("probe: ready") and the first finished
# navigation ("probe: page finished"), then stops the probe. It repeats the
# start until one start finishes its page within -WarmSeconds or -BudgetSeconds
# run out, and reports every start's time to the log and the step summary.
#
# It checks nothing about the product and changes no test: the probe's own
# checks are tests/windows/tracks/37-webview.ps1's. It stops its own processes,
# removes its folder in RUNNER_TEMP (one still locked after 10 s is reported and
# left there) and sets no environment variables; machine-level caches (the OS
# file cache, any scan or prefetch caches, DNS) stay warm, which is the point.
# It never fails the step: a warm-up that does not get WebView2 warm (missing,
# broken or still slow) is a warning annotation, and a broken WebView2 still
# fails the tests that need it. A warm one is reported in the log and the step
# summary only.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Dir,
    [string] $Label = '',
    [ValidateRange(30, 600)][int] $BudgetSeconds = 180,
    [ValidateRange(1, 120)][int] $WarmSeconds = 15,
    [ValidateRange(1, 20)][int] $MaxStarts = 6
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3

$clock = [Diagnostics.Stopwatch]::StartNew()
$deadline = [TimeSpan]::FromSeconds($BudgetSeconds)
$rows = [Collections.Generic.List[string]]::new()
$image = "$env:ImageOS $env:ImageVersion".Trim()

function Remaining { $deadline - $clock.Elapsed }
function Seconds([TimeSpan] $span) { $span.TotalSeconds.ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) }
function Row([string] $phase, [string] $result, [string] $seconds) {
    Write-Host "WEBVIEW2_WARMUP phase=`"$phase`" result=`"$result`" seconds=$seconds"
    $rows.Add("| $phase | $result | $seconds |")
}

function Get-WebView2Runtime {
    # Same registration tests/windows/webview/Runtime.ps1 reads; nothing is installed here.
    $id = '{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}'
    foreach ($key in "HKLM:\SOFTWARE\WOW6432Node\Microsoft\EdgeUpdate\Clients\$id",
                     "HKLM:\SOFTWARE\Microsoft\EdgeUpdate\Clients\$id",
                     "HKCU:\Software\Microsoft\EdgeUpdate\Clients\$id") {
        $item = Get-ItemProperty -Path $key -ErrorAction SilentlyContinue
        if (-not $item -or -not ($item.PSObject.Properties.Name -contains 'pv') -or
            -not $item.pv -or $item.pv -eq '0.0.0.0') { continue }
        $location = if ($item.PSObject.Properties.Name -contains 'location') { $item.location } else { $null }
        if (-not $location) { $location = Join-Path ${env:ProgramFiles(x86)} 'Microsoft\EdgeWebView\Application' }
        return [pscustomobject]@{ Version = $item.pv; Directory = Join-Path $location $item.pv }
    }
    return $null
}

function ReadShared([string] $path) {
    if (-not (Test-Path -LiteralPath $path)) { return '' }
    $stream = [IO.FileStream]::new($path, [IO.FileMode]::Open, [IO.FileAccess]::Read,
        [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)
    $reader = [IO.StreamReader]::new($stream, [Text.Encoding]::UTF8, $true)
    try { $reader.ReadToEnd() } finally { $reader.Dispose() }
}

# WebView2 browser processes of this warm-up only: never touch other browsers.
function Stop-WarmupBrowsers([string] $userData) {
    $needle = $userData.TrimEnd('\')
    foreach ($process in @(Get-CimInstance Win32_Process -Filter "Name = 'msedgewebview2.exe'" -ErrorAction SilentlyContinue)) {
        if ($process.CommandLine -and $process.CommandLine.IndexOf($needle, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
            Stop-Process -Id $process.ProcessId -Force -ErrorAction SilentlyContinue
        }
    }
}

function Remove-Folder([string] $path) {
    $until = [DateTime]::UtcNow.AddSeconds(10)
    while (Test-Path -LiteralPath $path) {
        try { Remove-Item -LiteralPath $path -Recurse -Force -ErrorAction Stop }
        catch {
            if ([DateTime]::UtcNow -ge $until) { Write-Host "INFO  warm-up folder left behind: $path"; return }
            Start-Sleep -Milliseconds 200
        }
    }
}

# The probe's own line when its wait for the first page (60 s, Wait(60000, ...)
# in probes/webview/webview2_probe.cc) runs out: a slow start, not a WebView2
# error ("probe: failed:" is one).
$probeGaveUp = 'FAIL  webview2: the page did not load'

# One WebView2 start: the probe process until its first page finished. The probe
# is stopped as soon as it reports that page, without waiting for its later
# checks (one of them fetches https://example.com): they are the tests', the
# start is all the warm-up needs, and its user data folder is discarded.
function Start-Once([string] $probe, [string] $root, [int] $number) {
    $userData = Join-Path $root "start-$number"
    $log = Join-Path $root "start-$number.log"
    $err = "$log.err"
    $started = $clock.Elapsed
    $process = Start-Process -FilePath $probe -ArgumentList ('"' + $userData + '"') -NoNewWindow -PassThru `
        -RedirectStandardOutput $log -RedirectStandardError $err
    $null = $process.Handle  # keeps the exit code readable after the process ends
    $ready = $null; $page = $null; $outOfBudget = $false; $killed = $false
    try {
        while ($true) {
            if ((Remaining) -le [TimeSpan]::Zero) { $outOfBudget = $true; break }
            $text = ReadShared $log
            if (-not $ready -and $text.Contains('probe: ready, runtime')) { $ready = $clock.Elapsed - $started }
            if ($text.Contains('probe: page finished:')) { $page = $clock.Elapsed - $started; break }
            if ($text.Contains('probe: failed:') -or $text.Contains($probeGaveUp)) { break }
            if ($process.HasExited) { break }
            Start-Sleep -Milliseconds 100
        }
    } finally {
        if (-not $process.HasExited) {
            $killed = $true
            try { $process.Kill($true) } catch { }
            $null = $process.WaitForExit(10000)
        }
        Stop-WarmupBrowsers $userData
    }
    $total = $clock.Elapsed - $started
    # Classified from the whole log after the probe ended: its last lines may
    # reach the file only as it exits.
    $out = ReadShared $log
    $text = $out + (ReadShared $err)
    $exitCode = if ($process.HasExited) { $process.ExitCode } else { $null }
    if ($page) { $result = "controller $(if ($ready) { Seconds $ready } else { '?' }) s, first page $(Seconds $page) s" }
    elseif ($out.Contains('probe: failed:')) { $result = 'WebView2 reported a failure (probe: failed)' }
    elseif ($out.Contains($probeGaveUp)) { $result = 'probe gave up after 60 s without a page' }
    elseif ($outOfBudget -and $killed) { $result = 'no page within the budget' }
    elseif ($killed) { $result = 'stopped by the warm-up before a page' }
    else { $result = "probe exited $exitCode before a page" }
    $detail = @($text -split "`r?`n" | Where-Object { $_ -match '^(probe: (ready|failed|page finished)|FAIL )' } |
        ForEach-Object { $_.Trim() }) -join '; '
    Write-Host "INFO  WebView2 warm-up start $number`: $detail"
    [pscustomobject]@{
        Number = $number
        Page = $page
        Result = $result
        # The probe's own exit code; $null when the warm-up stopped it.
        ExitCode = if ($killed) { $null } else { $exitCode }
        Total = $total
    }
}

$warn = $true
$message = ''
$root = $null
try {
    $probe = Join-Path $Dir 'webview2_probe.exe'
    if (-not (Test-Path -LiteralPath $probe -PathType Leaf)) { throw "webview2_probe.exe is missing from $Dir" }
    $runtime = Get-WebView2Runtime
    if (-not $runtime) { throw 'no WebView2 Runtime is registered on this runner' }
    Row 'runtime' ("$($runtime.Version) $image".Trim()) ''

    # The runtime's own files once, read through: separates first reads from the start itself.
    if (Test-Path -LiteralPath $runtime.Directory -PathType Container) {
        $readClock = [Diagnostics.Stopwatch]::StartNew()
        $files = 0; $bytes = [long]0; $complete = $true
        $buffer = [byte[]]::new(1MB)
        try {
            foreach ($file in [IO.Directory]::EnumerateFiles($runtime.Directory, '*', [IO.SearchOption]::AllDirectories)) {
                # At most half the budget: the starts below are the warm-up that matters.
                if ((Remaining).TotalSeconds -lt $BudgetSeconds / 2) { $complete = $false; break }
                try {
                    $stream = [IO.FileStream]::new($file, [IO.FileMode]::Open, [IO.FileAccess]::Read,
                        [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete, 1MB)
                    try { while (($count = $stream.Read($buffer, 0, $buffer.Length)) -gt 0) { $bytes += $count } }
                    finally { $stream.Dispose() }
                    $files++
                } catch { }
            }
        } catch { $complete = $false }
        $mb = [Math]::Round($bytes / 1MB)
        Row 'read the runtime files' "$files files, $mb MB$(if (-not $complete) { ', stopped at half the budget' })" (Seconds $readClock.Elapsed)
    } else {
        Row 'read the runtime files' "no directory $($runtime.Directory)" ''
    }

    $root = Join-Path ([IO.Path]::GetFullPath($(if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [IO.Path]::GetTempPath() }))) `
        ('webview2-warmup-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $root -Force | Out-Null
    $starts = @()
    $warm = $null
    for ($number = 1; $number -le $MaxStarts -and (Remaining).TotalSeconds -ge 5; $number++) {
        $start = Start-Once $probe $root $number
        $starts += $start
        Row "start $number" $start.Result (Seconds $start.Total)
        if ($start.ExitCode -eq 2) { break }  # the probe found no runtime
        if ($start.Page -and $start.Page.TotalSeconds -le $WarmSeconds) { $warm = $start; break }
    }
    $loaded = @($starts | Where-Object { $_.Page })
    if ($warm) {
        $warn = $false
        $first = $starts[0]
        $firstText = if ($first.Page) { "$(Seconds $first.Page) s" } else { "no page in $(Seconds $first.Total) s" }
        $message = "WebView2 warm after $($starts.Count) start(s): first start $firstText, last start $(Seconds $warm.Page) s"
    } elseif ($loaded.Count) {
        $message = "WebView2 started $($loaded.Count) time(s) but no start finished its page within $WarmSeconds s; the tests may meet a slow WebView2"
    } else {
        $message = "WebView2 did not finish a page in $($starts.Count) start(s) within $BudgetSeconds s; the WebView tests will show the failure"
    }
} catch {
    $message = "WebView2 warm-up could not run: $_"
} finally {
    if ($root) {
        try { Remove-Folder $root } catch { Write-Host "INFO  warm-up folder not removed: $_" }
    }
}

# Reporting is best effort too: a log line or step summary that cannot be
# written is no reason to fail the step.
try {
    $total = Seconds $clock.Elapsed
    $annotation = ($message -replace '[\r\n]+', ' ').Trim()
    $title = "WebView2 warm-up$(if ($Label) { " ($Label)" })"
    # Only a warm-up that did not get WebView2 warm is an annotation.
    if ($warn) { Write-Host "::warning title=${title}::${annotation} (warm-up $total s)" }
    else { Write-Host "INFO  ${title}: ${annotation} (warm-up $total s)" }
    if ($env:GITHUB_STEP_SUMMARY) {
        $summary = @("### WebView2 warm-up$(if ($Label) { " - $Label" })", '', '| Phase | Result | Seconds |', '| --- | --- | --- |') +
            $rows + @('', "$annotation. Warm-up total: $total s. Tests and their timeouts are unchanged.", '')
        $summary | Out-File -FilePath $env:GITHUB_STEP_SUMMARY -Append -Encoding utf8
    }
} catch {
    try { Write-Host "INFO  WebView2 warm-up report not written: $_" } catch { }
}
# Never a test result: a warm-up problem is the warning above, not a failed step.
exit 0
