param([Parameter(Mandatory)][string]$Dir)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$Dir = (Resolve-Path -LiteralPath $Dir).Path
$receipt = Get-Content -LiteralPath (Join-Path $Dir 'receipt.json') -Raw | ConvertFrom-Json
$head = (git rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0 -or $receipt.schema -ne 1 -or $receipt.dirty -or
    $receipt.head -cne $head -or $head -cne $env:GITHUB_SHA -or
    $receipt.run_id -cne $env:GITHUB_RUN_ID -or $receipt.run_attempt -cne $env:GITHUB_RUN_ATTEMPT) {
    throw 'Component artifact does not identify this clean workflow commit and attempt'
}
foreach ($entry in $receipt.sources.PSObject.Properties) {
    $hash = (Get-FileHash -LiteralPath $entry.Name -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($hash -cne $entry.Value) { throw "Source changed after component build: $($entry.Name)" }
}
foreach ($entry in $receipt.binaries.PSObject.Properties) {
    $hash = (Get-FileHash -LiteralPath (Join-Path $Dir $entry.Name) -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($hash -cne $entry.Value) { throw "Component executable hash mismatch: $($entry.Name)" }
}
$runner = Join-Path $Dir 'unix_rights_job_runner.exe'
$logs = Join-Path $PWD 'component-logs'
[void][IO.Directory]::CreateDirectory($logs)
$pwsh = (Get-Command pwsh).Source
function Run-Owned([string]$Name, [int]$Timeout, [string]$Executable, [string[]]$Arguments, [int]$Expected, [string]$Marker) {
    $log = Join-Path $logs ($Name + '.log')
    $controller = & $runner ([string]$Timeout) $log $Executable @Arguments 2>&1
    $code = $LASTEXITCODE
    $controllerText = $controller -join "`n"
    [IO.File]::WriteAllText((Join-Path $logs ($Name + '.controller.log')), $controllerText)
    Write-Host $controllerText
    $text = Get-Content -LiteralPath $log -Raw
    Write-Host $text
    if ($code -ne $Expected -or $controllerText -notmatch 'empty=1' -or $text -notmatch $Marker) {
        $failure = [InvalidOperationException]::new("Owned fixture failed: $Name exit=$code expected=$Expected")
        $failure.Data['OwnedTreeEmpty'] = ($controllerText -match 'empty=1')
        throw $failure
    }
    return $controllerText
}
# Positive, nonzero, and real descendant timeout controls qualify cleanup
# before it is relied on for the production fixtures.
$positiveProgram = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes("Write-Output 'CONTROL positive'; exit 0"))
$nonzeroProgram = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes("Write-Output 'CONTROL nonzero'; exit 23"))
[void](Run-Owned 'controller-positive' 10000 $pwsh @('-NoProfile', '-EncodedCommand', $positiveProgram) 0 'CONTROL positive')
[void](Run-Owned 'controller-nonzero' 10000 $pwsh @('-NoProfile', '-EncodedCommand', $nonzeroProgram) 23 'CONTROL nonzero')
$childProgram = 'Start-Sleep -Seconds 30'
$encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($childProgram))
$parentProgram = '$child = Start-Process -PassThru -FilePath ''' + $pwsh.Replace("'", "''") +
    ''' -ArgumentList @(''-NoProfile'', ''-EncodedCommand'', ''' + $encoded +
    '''); Write-Output (''CONTROL descendant='' + $child.Id); Start-Sleep -Seconds 30'
$control = Run-Owned 'controller-timeout' 5000 $pwsh @('-NoProfile', '-Command', $parentProgram) 124 'CONTROL descendant=[0-9]+'
if ($control -notmatch 'terminated=1 active_before_cleanup=[2-9]') { throw 'Actual descendant cleanup was not observed' }
# A zero exit from the root cannot hide a descendant that remains alive after
# the bounded natural-retirement interval. The owner must reject and reap it.
$orphanProgram = '$child = Start-Process -PassThru -FilePath ''' + $pwsh.Replace("'", "''") +
    ''' -ArgumentList @(''-NoProfile'', ''-EncodedCommand'', ''' + $encoded +
    '''); Write-Output (''CONTROL live-descendant='' + $child.Id); exit 0'
$orphanEncoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($orphanProgram))
$orphanControl = Run-Owned 'controller-live-descendant' 10000 $pwsh @('-NoProfile', '-EncodedCommand', $orphanEncoded) 125 'CONTROL live-descendant=[0-9]+'
if ($orphanControl -notmatch 'root_exit=0 result=125 empty=1 terminated=1 active_before_cleanup=[1-9]') {
    throw 'Successful-root live descendant was not rejected and cleaned'
}
# Each invocation owns a fresh broker, all fixture descendants, and a private
# writable directory. One attempt only; a failure cannot be replaced by a retry.
# A failed fixture with confirmed process-tree cleanup does not hide the other
# independent contracts. Every failure is retained and fails the final result.
$fixtureFailures = [Collections.Generic.List[string]]::new()
function Run-Fixture([string]$Name, [int]$Timeout, [string]$Executable, [string[]]$Arguments, [string]$Marker) {
    try {
        [void](Run-Owned $Name $Timeout $Executable $Arguments 0 $Marker)
    } catch {
        # Continue only after the supervisor proved that the owned tree ended.
        # A controller/logging failure cannot qualify the next fixture's run.
        if ($_.Exception.Data['OwnedTreeEmpty'] -ne $true) { throw }
        $fixtureFailures.Add("${Name}: $($_.Exception.Message)")
        Write-Host "UNIX_RIGHTS_FIXTURE_FAILURE name=$Name error=$($_.Exception.Message)"
    }
}
$invoke = (Resolve-Path -LiteralPath 'tools/unix-rights-retirement/invoke.ps1').Path
# Bound-client control and private-connect cancellation use the actual
# bind/connect owner. Require its real shutdown/abort capabilities after
# handle churn, with live application aliases and working native receive.
Run-Fixture 'native-unix-abort-characterization' 45000 $pwsh @('-NoProfile', '-File', $invoke, '-Dir', $Dir, '-Name', 'native_unix_abort_probe', '-WithoutBroker') 'native_required_bound_owner_capabilities=1\b[^\r\n]*owner_control=1\b[^\r\n]*owner_abort=1\b[^\r\n]*original_stream_receive=1\b[^\r\n]*survivor_stream_receive=1\b'
foreach ($name in @('last_close', 'transferred_close', 'socket_identity', 'linger_contract', 'path_contract')) {
    Run-Fixture $name 45000 $pwsh @('-NoProfile', '-File', $invoke, '-Dir', $Dir, '-Name', $name) ('UNIX_RIGHTS_FIXTURE_SUCCESS name=' + $name)
}
Run-Fixture 'rights-processes' 240000 $pwsh @('-NoProfile', '-File', $invoke, '-Dir', $Dir, '-Name', 'unix_rights_process_test') 'unix rights processes: [1-9][0-9]* checks, 0 failures'
Run-Fixture 'rights-public-native' 90000 $pwsh @('-NoProfile', '-File', $invoke, '-Dir', $Dir, '-Name', 'unix_rights_guest_contract') 'unix_rights: all passed'
Run-Fixture 'seqpacket-public-native' 90000 $pwsh @('-NoProfile', '-File', $invoke, '-Dir', $Dir, '-Name', 'unix_seqpacket_guest_contract') 'unix_seqpacket: all passed \(with a broker\)'
Run-Fixture 'seqpacket-without-broker' 90000 $pwsh @('-NoProfile', '-File', $invoke, '-Dir', $Dir, '-Name', 'unix_seqpacket_guest_contract', '-WithoutBroker') 'unix_seqpacket: all passed \(without a broker\)'
Run-Fixture 'rights-without-broker' 45000 $pwsh @('-NoProfile', '-File', $invoke, '-Dir', $Dir, '-Name', 'unix_rights_guest_contract', '-WithoutBroker') 'unix_rights: all passed \(without a broker\)'
# This explicit native-fallback invocation retains every linger, alias and
# byte assertion; native Winsock names its peer by the renamed connect target.
# Managed invocations and the Linux oracle still require the original bind name.
Run-Fixture 'linger-without-broker' 45000 $pwsh @('-NoProfile', '-File', $invoke, '-Dir', $Dir, '-Name', 'linger_contract', '-WithoutBroker', '-NativePeerName') 'linger contracts: [1-9][0-9]* checks, 0 failures'
Run-Fixture 'binder-sockets' 120000 (Join-Path $Dir 'binder_probe.exe') @() 'binder probe: all passed'
if ($fixtureFailures.Count) {
    throw ("Unix socket component failed in $($fixtureFailures.Count) fixture(s):`n" + ($fixtureFailures -join "`n"))
}
Write-Host "UNIX_RIGHTS_COMPONENT_SUCCESS source=$head windows=$([Environment]::OSVersion.VersionString)"
