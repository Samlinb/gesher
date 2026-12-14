# The real launcher's shell, not a shell mock. Each case has an exact output
# and status assertion; pipelines exceed a pipe buffer, subshells preserve
# state without inheriting mutations, and serialized state exceeds 32 KiB.
Check 'exec3: binder startup waits for a protocol connection with bounded failure' {
  & "$Dir/exec3_binder_ready_probe.exe"
} @('exec3 binder readiness: 10 checks, 0 failed')

Check 'exec3: host property callbacks, cached refresh and structured log file lifetimes' {
  & "$Dir/exec3_property_host_probe.exe"
} @('exec3 property host: 13 checks, 0 failed')

Check 'exec3: local-exec FS rewrite preserves registers, flags, SIMD and thread isolation' {
  & "$Dir/exec3_tls_probe.exe"
} @('exec3 TLS probe: 0 failed')

Check 'exec3: executable ELF TLS at API29 (constructor, initialized data, tbss, alignment, integer/SSE, pthread)' {
  & "$Dir/gesher-exec.exe" --elf "$Dir/libexec3tls.so" 'libexec3tls.so'
} @('exec3 TLS executable: PASS constructor, initialized data, tbss, alignment, integer/SSE local-exec and pthread isolation')

$exec3ShellLog = & python "$PSScriptRoot/../../exec/shell-smoke.py" "$Dir/gesher-exec.exe" 2>&1
$exec3ShellCode = $LASTEXITCODE
$exec3ShellLog | ForEach-Object { Write-Host $_ }
if ($exec3ShellCode -ne 0) {
  Write-Host "FAIL  exec3: shell regression suite (exit $exec3ShellCode)"
  $failed++
} else {
  Write-Host 'PASS  exec3: shell regression suite through the real launcher'
}

Check 'exec3: ProcessBuilder shell with an open stdin (incremental output, read and multiline commands)' {
  & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -Xint '-Xusejit:false' -cp (NoDrive "$Dir/exec-test.dex") gesher.Exec3Test
} @('Exec3Test PASS incremental stdin, read, multiline loop, pipeline, substitution, EXIT trap and status')

Check 'exec3: Java process signals and binary tools (destroy, destroyForcibly, ps, kill, cat, sleep)' {
  & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -Xint '-Xusejit:false' -cp (NoDrive "$Dir/exec-test.dex") gesher.Exec3ProcessTest (NoDrive $Dir)
} @('Exec3ProcessTest PASS ProcessBuilder runs an API29 executable with local-exec TLS',
    'Exec3ProcessTest PASS destroy runs the native SIGTERM handler and ps lists its pid',
    'Exec3ProcessTest PASS destroyForcibly kills with status 137',
    'Exec3ProcessTest PASS kill sends SIGTERM through the native signal mailbox',
    'Exec3ProcessTest PASS cat preserves binary stdin and stdout',
    'Exec3ProcessTest PASS sleep delays for the requested duration',
    'Exec3ProcessTest PASS mailbox traps run while stdin is idle and interrupt the read builtin')

Check 'exec3: shared properties through Java, native ELF and tools (read-only, serials, persistence)' {
  & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcpApp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
    -Xint '-Xusejit:false' -cp (NoDrive "$Dir/exec-test.dex") gesher.Exec3PropertiesTest (NoDrive $Dir) --load-runtime
} @('Exec3PropertiesTest PASS Java, getprop/setprop and ELF bionic share live properties',
    'Exec3PropertiesTest PASS ProcessBuilder tools and ELF children retain the boot property root with scratch ANDROID_DATA',
    'Exec3PropertiesTest PASS cached ELF property callbacks and serials observe another process',
    'Exec3PropertiesTest PASS ro properties are write-once and invalid names fail',
    'Exec3PropertiesTest PASS ELF serial ABI, stable ro callbacks, long legacy values, foreach and cross-process wait/wait_any',
    'Exec3PropertiesTest PASS framework reportSyspropChanged invokes registered Java callbacks',
    'Exec3PropertiesTest PASS a new device boot clears volatile properties and loads persist properties')

$exec3SavedLogFile = $env:GESHER_LOG_FILE
$env:GESHER_LOG_FILE = "$root/exec3-standalone.logcat"
try {
  Check 'exec3: Java/NDK logcat records, filters, formats, clear and follow' {
    $exec3LogText = & "$Dir/dalvikvm.exe" "-Xbootclasspath:$bcpApp" "-Ximage:$(NoDrive "$root/system")/framework/boot.art" `
      -Xint '-Xusejit:false' -cp (NoDrive "$Dir/exec-test.dex") gesher.Exec3LogTest (NoDrive $Dir) --load-runtime 2>&1 | Out-String
    $exec3LogText
    # The process's stderr (Java and native log echo) and its logcat file hold no credential.
    $exec3LogFile = [IO.File]::ReadAllText("$root/exec3-standalone.logcat")
    if ($exec3LogText.Contains('SYNTHETIC') -or $exec3LogFile.Contains('SYNTHETIC')) { 'exec3: a credential reached a log' }
    else { 'exec3: no credential in stderr or the logcat file' }
  } @('Exec3LogTest PASS actual Java/NDK records, tags, priority filters, nine formats and live loggability properties',
      'Exec3LogTest PASS credentials are redacted in the logcat file and stderr for Java, split native arguments, multi-line and non-ASCII text',
      'Exec3LogTest PASS clear removes old records and a live follower observes new records after clear',
      'exec3: no credential in stderr or the logcat file')
} finally {
  if ($null -eq $exec3SavedLogFile) { Remove-Item Env:GESHER_LOG_FILE -ErrorAction SilentlyContinue }
  else { $env:GESHER_LOG_FILE = $exec3SavedLogFile }
}

# Run those same native and Java operations from an installed APK attached to
# the real system server. This does not substitute a host-only dalvikvm for an
# app process: the APK's Activity launches binaries extracted in nativeLibraryDir.
function InvokeExec3Timed([string[]] $Arguments, [int] $Seconds = 240, [switch] $Trace, [hashtable] $Environment = @{}) {
  $info = [Diagnostics.ProcessStartInfo]::new("$Dir/dalvikvm.exe")
  foreach ($argument in $Arguments) { $info.ArgumentList.Add($argument) }
  $info.UseShellExecute = $false
  $info.CreateNoWindow = $true
  $info.RedirectStandardOutput = $true
  $info.RedirectStandardError = $true
  foreach ($entry in $Environment.GetEnumerator()) { $info.Environment[$entry.Key] = [string]$entry.Value }
  if ($Trace) {
    # Only this own test process and its children get the bounded pre-handler
    # sentinel record. Signal disposition, process exit and assertions are kept.
    $info.Environment['GESHER_TRACE_INVALID_SENTINEL'] = '1'
    $info.Environment['GESHER_TRACE_EXEC_PHASES'] = '1'
  }
  $process = [Diagnostics.Process]::Start($info)
  $stdout = $process.StandardOutput.ReadToEndAsync()
  $stderr = $process.StandardError.ReadToEndAsync()
  $timedOut = -not $process.WaitForExit($Seconds * 1000)
  if ($timedOut) { $process.Kill($true); $process.WaitForExit() }
  $text = ''
  if ($stdout.Wait(10000)) { $text += $stdout.Result } else { $timedOut = $true; $text += '(stdout did not close)' }
  if ($stderr.Wait(10000)) { $text += $stderr.Result } else { $timedOut = $true; $text += '(stderr did not close)' }
  if ($timedOut) { $text += "`n(exec3 app timed out after $Seconds seconds)" }
  if ($Trace) {
    if ($text.Contains('invalid sentinel before signal handler')) {
      $symbolizer = Join-Path $PSScriptRoot '../../../tools/symbolize.py'
      if ((Test-Path "$Dir/dalvikvm.map") -and (Test-Path -LiteralPath $symbolizer)) {
        $resolved = @($text | python $symbolizer "$Dir/dalvikvm.map")
        if ($LASTEXITCODE -eq 0) { $text = $resolved -join "`n" }
      }
    }
    ($text -split "`n" | Where-Object { $_ -match '^gesher-signal:|^exec4-phase:' } |
      Select-Object -First 112) | ForEach-Object { Write-Host $_ }
  }
  return @{ Code = $(if ($timedOut) { -1 } else { $process.ExitCode }); Text = $text }
}

if (-not (Test-Path "$Dir/exec3.apk")) {
  Write-Host 'FAIL  exec3: the on-device process APK is missing'
  $failed++
} else {
  Copy-Item "$Dir/build.prop" (Join-Path $root 'system') -Force
  Check 'exec3: native processes and Java suites from a single-process APK' {
    $result = InvokeExec3Timed -Arguments @("-Xbootclasspath:$bcpApp",
      "-Ximage:$(NoDrive "$root/system")/framework/boot.art", '-Xint', '-Xusejit:false',
      'com.gesher.app.Main', (NoDrive "$Dir/exec3.apk")) -Trace
    $global:LASTEXITCODE = $result.Code
    $result.Text
    # Its stdout/stderr (Main's redacting System.out/err and the log echo) hold no credential.
    if ($result.Text.Contains('SYNTHETIC')) { 'exec3: a credential reached the app output' }
    else { 'exec3: no credential in the app output' }
  } @('exec2: SUMMARY pass=18 fail=0',
      'exec2: PASS non-restarting signal interrupts a live child wait',
      'exec2: PASS restarting signals leave both child waits active',
      'exec2: PASS competing waiters collect one child once and both retire',
      'exec2: PASS any-child wait retains fast-exit identities and statuses',
      'exec2: PASS ignored SIGCHLD wakes a blocking waiter without a zombie',
      'Exec4DeviceTest PASS host environment changes reach native environ and spawned children',
      'Exec3DeviceTest PASS native exec, spawn, popen, system, signals and waitpid in an app',
      'Exec3DeviceTest PASS shell, Java process signals, tools and shared properties on the device',
      'Exec3LogTest PASS credentials are redacted in the logcat file and stderr for Java, split native arguments, multi-line and non-ASCII text',
      'Exec3LogTest PASS clear removes old records and a live follower observes new records after clear',
      'exec3: no credential in the app output')
  $exec3SavedEnvironment = @{}
  foreach ($exec3Name in 'ANDROID_DATA', 'GESHER_BINDER', 'GESHER_LOGS', 'GESHER_SHORTCUTS') {
    $exec3SavedEnvironment[$exec3Name] = [Environment]::GetEnvironmentVariable($exec3Name)
  }
  $exec3Logs = Join-Path $root 'exec3-device-logs'
  New-Item -ItemType Directory -Force $exec3Logs | Out-Null
  $env:ANDROID_DATA = NoDrive "$root/data-exec3"
  $env:GESHER_LOGS = NoDrive $exec3Logs
  $env:GESHER_SHORTCUTS = '0'
  Remove-Item Env:GESHER_BINDER -ErrorAction SilentlyContinue
  New-Item -ItemType Directory -Force "$root/data-exec3" | Out-Null
  $exec3DeviceVm = @("-Xbootclasspath:$bcpApp", "-Ximage:$(NoDrive "$root/system")/framework/boot.art",
    '-Xint', '-Xusejit:false')
  $exec3Operator = $null
  try {
    # Launcher installs and extracts the APK before starting its real app process.
    $exec3Target = InvokeExec3Timed ($exec3DeviceVm + 'com.gesher.app.Launcher', 'install', (NoDrive "$Dir/exec3target.apk"))
    if ($exec3Target.Code -ne 0) { throw "exec3 target install failed: $($exec3Target.Text)" }
    $exec3Mode = InvokeExec3Timed -Arguments ($exec3DeviceVm + @('-cp', (NoDrive "$Dir/exec-test.dex"),
      'gesher.Exec3AppPropertiesTest', '--probe')) -Environment @{ GESHER_UID='2000'; GESHER_BINDER_UID='2000' }
    if ($exec3Mode.Code -ne 0 -or $exec3Mode.Text -notmatch 'Exec3PropertyMode protected=(true|false)') {
      throw "Live device property mode probe failed: $($exec3Mode.Text)"
    }
    $exec3Protected = $exec3Mode.Text.Contains('Exec3PropertyMode protected=true')
    $exec3Operator = $null
    $exec3OperatorOut = $null
    $exec3OperatorErr = $null
    $exec3Extra = @()
    if ($exec3Protected) {
      $exec3Run = [Guid]::NewGuid().ToString('N')
      $exec3Phase = NoDrive "$root/data-exec3/data/com.gesher.exec3/files/exec3-operator"
      $exec3Info = [Diagnostics.ProcessStartInfo]::new("$Dir/dalvikvm.exe")
      foreach ($argument in ($exec3DeviceVm + @('-cp', (NoDrive "$Dir/exec-test.dex"),
          'gesher.Exec3AppPropertiesTest', '--operator', $exec3Phase, $exec3Run, (NoDrive "$Dir/libexec2child.so")))) {
        $exec3Info.ArgumentList.Add($argument)
      }
      $exec3Info.UseShellExecute = $false; $exec3Info.CreateNoWindow = $true
      $exec3Info.RedirectStandardOutput = $true; $exec3Info.RedirectStandardError = $true
      $exec3Info.Environment['GESHER_UID'] = '2000'; $exec3Info.Environment['GESHER_BINDER_UID'] = '2000'
      $exec3Operator = [Diagnostics.Process]::Start($exec3Info)
      $exec3OperatorOut = $exec3Operator.StandardOutput.ReadToEndAsync()
      $exec3OperatorErr = $exec3Operator.StandardError.ReadToEndAsync()
      $exec3OperatorDeadline = [DateTime]::UtcNow.AddSeconds(20)
      while ([DateTime]::UtcNow -lt $exec3OperatorDeadline -and -not $exec3Operator.HasExited -and
          (Get-Content -LiteralPath "$exec3Phase.run" -Raw -ErrorAction SilentlyContinue) -ne $exec3Run) { Start-Sleep -Milliseconds 50 }
      if ($exec3Operator.HasExited -or (Get-Content -LiteralPath "$exec3Phase.run" -Raw -ErrorAction SilentlyContinue) -ne $exec3Run) {
        throw 'Authenticated property operator did not become ready'
      }
      $exec3Extra = @('--ez', 'exec3.operator', 'true')
    }
    $exec3App = InvokeExec3Timed -Arguments ($exec3DeviceVm + @('com.gesher.app.Launcher', 'launch', (NoDrive "$Dir/exec3.apk"), '--headless', '--ez', 'exec3.commands', 'true') + $exec3Extra) -Trace
    if ($exec3Operator) {
      if ($exec3App.Code -ne 0 -or $exec3App.Text.Contains('Exec3DeviceTest FAIL')) {
        throw "Installed app failed before completing operator phases: $($exec3App.Text)"
      }
      if (-not $exec3Operator.WaitForExit(10000)) { $exec3Operator.Kill($true); throw 'Property operator did not complete' }
      $exec3OperatorText = $exec3OperatorOut.Result + $exec3OperatorErr.Result
      if ($exec3Operator.ExitCode -ne 0 -or -not $exec3OperatorText.Contains('Exec3AppPropertiesTest operator completed actual phases')) {
        throw "Actual property operator failed: $exec3OperatorText"
      }
      # The actual shell owns privileged pm/am lifecycle operations; the APK
      # separately proves its own-package query and foreign-force-stop denial.
      $exec3App.Text += "`n" + $exec3OperatorText
      foreach ($marker in @('Java, tool and ELF read real admitted operator writes',
          'Java, tool and ELF writes denied despite child UID overrides', 'real app ELF waiter observes external operator update',
          'app commands query own package and deny foreign force-stop')) {
        if (-not $exec3App.Text.Contains("Exec3AppPropertiesTest PASS $marker")) { throw "Missing app property assertion: $marker" }
      }
    }
    $exec3Wanted = @(
      'exec2: SUMMARY pass=18 fail=0',
      'exec2: PASS non-restarting signal interrupts a live child wait',
      'exec2: PASS restarting signals leave both child waits active',
      'exec2: PASS competing waiters collect one child once and both retire',
      'exec2: PASS any-child wait retains fast-exit identities and statuses',
      'exec2: PASS ignored SIGCHLD wakes a blocking waiter without a zombie',
      'Exec4DeviceTest PASS host environment changes reach native environ and spawned children',
      'gesher-app: app process for com.gesher.exec3',
      'Exec3DeviceTest PASS native exec, spawn, popen, system, signals and waitpid in an app',
      'Exec3LogTest PASS credentials are redacted in the logcat file and stderr for Java, split native arguments, multi-line and non-ASCII text',
      'Exec3LogTest PASS clear removes old records and a live follower observes new records after clear',
      'Exec3CommandsTest PASS pm list packages and path query the actual device package manager',
      'Exec3CommandsTest PASS am start resumes a separate app and broadcast reaches its real receiver',
      'Exec3CommandsTest PASS am force-stop terminates the target app process',
      'Exec3DeviceTest PASS shell, Java process signals, tools and shared properties on the device')
    $exec3Missing = @($exec3Wanted | Where-Object { -not $exec3App.Text.Contains($_) })
    # The device's persisted logs (package .log/.logcat, system_server.log) hold no credential.
    # The device is still running: its processes hold their logs open for writing.
    $exec3Leaks = @(Get-ChildItem -LiteralPath $exec3Logs -File -Recurse | Where-Object {
      $exec3Stream = [IO.File]::Open($_.FullName, 'Open', 'Read', 'ReadWrite, Delete')
      try { (New-Object IO.StreamReader($exec3Stream)).ReadToEnd().Contains('SYNTHETIC') }
      finally { $exec3Stream.Dispose() } } | ForEach-Object { $_.Name })
    if ($exec3App.Text.Contains('SYNTHETIC')) { $exec3Leaks += 'launcher output' }
    if ($exec3Leaks) { $exec3Missing += "no credential in the device logs (found in: $($exec3Leaks -join ', '))" }
    if ($exec3App.Code -eq 0 -and -not $exec3Missing -and -not $exec3App.Text.Contains('Exec3DeviceTest FAIL')) {
      Write-Host 'PASS  exec3: native processes, shell, signals, tools and shared properties from an APK on the device'
    } else {
      Write-Host "FAIL  exec3: on-device process suite (exit $($exec3App.Code); missing: $($exec3Missing -join ', '))"
      Write-Host $exec3App.Text
      Get-ChildItem -LiteralPath $exec3Logs -Filter '*.log' | ForEach-Object {
        Get-Content -LiteralPath $_.FullName -Tail 100 -ErrorAction SilentlyContinue | Out-Host
      }
      $failed++
    }
  } catch {
    Write-Host "FAIL  exec3: installed-device test could not complete: $_"
    $failed++
  } finally {
    if ($exec3Operator -and -not $exec3Operator.HasExited) { $exec3Operator.Kill($true); $exec3Operator.WaitForExit() }
    if ($exec3Operator) { $exec3Operator.Dispose() }
    $exec3Shutdown = InvokeExec3Timed ($exec3DeviceVm + 'com.gesher.app.Launcher', 'shutdown') 60
    if ($exec3Shutdown.Code -ne 0) { Write-Host "INFO  exec3: device shutdown: $($exec3Shutdown.Text)" }
    foreach ($exec3Name in $exec3SavedEnvironment.Keys) {
      if ($null -eq $exec3SavedEnvironment[$exec3Name]) { Remove-Item "Env:$exec3Name" -ErrorAction SilentlyContinue }
      else { Set-Item "Env:$exec3Name" $exec3SavedEnvironment[$exec3Name] }
    }
  }
}
