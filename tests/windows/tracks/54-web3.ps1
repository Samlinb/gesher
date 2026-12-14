# The web3 track (ADR 0058, docs/webview.md, docs/network.md): androidx.webkit on
# Gesher's WebView, navigator.geolocation from LocationManager, accessibility (a WebView's
# AccessibilityNodeProvider from WebView2's UI Automation tree; Android's views for UI
# Automation clients, as Narrator reads them) and Windows' proxy settings,
# CONNECTIVITY_ACTION and PendingIntent network requests. web3app.apk (tests/apps/web3app)
# runs in gesher-app's single process and on the Gesher device; the test's servers
# (tests/windows/web3/Web3Servers.ps1) are a proxy that serves hosts nothing else resolves
# and a PAC script. Dot-sourced by run-tests.ps1: Check, NoDrive, $Dir, $root and $failed
# are its.
param([string] $Web3RuntimeExe = (Join-Path $Dir 'dalvikvm.exe'), [string] $Web3FixtureApk = '',
      [switch] $DefaultNetworkOnly)
# The teardown PID parser consumes English launcher diagnostics. Keep this
# synthetic track deterministic without changing the invoking user's UI locale.
$web3SavedUiLocale = $env:GESHER_LOCALES
$web3ExpectedNativeNetwork = $env:GESHER_COHOST_NATIVE_NETWORK -ceq '1'
if ($DefaultNetworkOnly -and $web3ExpectedNativeNetwork) {
  throw 'Default network regression requires the native-network operator setting to be absent'
}
try {
$env:GESHER_LOCALES = 'en-US'
$Web3RuntimeExe = (Resolve-Path -LiteralPath $Web3RuntimeExe -ErrorAction Stop).Path
. "$PSScriptRoot/../webview/Runtime.ps1"
. "$PSScriptRoot/../helpers/GtestProcess.ps1"
. "$PSScriptRoot/../web3/Web3Servers.ps1"
. "$PSScriptRoot/../web3/LocationConsent.ps1"
& "$PSScriptRoot/../web3/LocationConsentChecks.ps1"
. "$PSScriptRoot/../web3/NativeNetworkEvidence.ps1"
Initialize-Web3NativeNetworkEvidence
# Fixture inputs have already passed the suite's supplier receipt checks. Keep
# them immutable and derive a separately identified APK with its actual native
# test libraries as assets. The app extracts them into its own code cache.
if (-not $Web3FixtureApk) { $Web3FixtureApk = Join-Path $Dir 'web3app.apk' }
$Web3FixtureApk = (Resolve-Path -LiteralPath $Web3FixtureApk -ErrorAction Stop).Path
$web3NativeFixture = Join-Path $root ('web3-native-fixture-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $web3NativeFixture -ErrorAction Stop | Out-Null
$web3Apk = Join-Path $web3NativeFixture 'web3app-native.apk'
$web3NativeEvidence = Join-Path $web3NativeFixture 'native-assets.json'
python "$PSScriptRoot/../web3/package_native_assets.py" --apk $Web3FixtureApk `
  --x86 "$Dir/web3_network.so" --arm64 "$Dir/web3_network_arm64.so" `
  --output $web3Apk --evidence $web3NativeEvidence
if ($LASTEXITCODE -ne 0) { throw 'Web3 native fixture APK publication failed' }
$web3Publication = Get-Content -LiteralPath $web3NativeEvidence -Raw | ConvertFrom-Json
if ($web3Publication.publication -ne 'published') { throw 'Web3 native fixture APK was not published' }
Write-Host "INFO web3: distinct native fixture APK $web3Apk; evidence $web3NativeEvidence"
if (-not ('GesherWeb3Win32' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class GesherWeb3Win32 {
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr hwnd, uint msg, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool IsWindow(IntPtr hwnd);
  [DllImport("user32.dll")] static extern bool SystemParametersInfoW(uint action, uint param, IntPtr p, uint flags);
  // Windows' screen reader flag (SPI_SETSCREENREADER), as Narrator sets it.
  public static bool ScreenReader(bool on) { return SystemParametersInfoW(0x0047, on ? 1u : 0u, IntPtr.Zero, 2 /* SPIF_SENDCHANGE */); }
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr w, out uint p);
  [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenProcess(uint a, bool i, uint p);
  [DllImport("kernel32.dll")] static extern uint WaitForSingleObject(IntPtr h, uint ms);
  [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool GetProcessTimes(IntPtr p, out long created, out long exited, out long kernel, out long user);
  [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr h);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool OpenProcessToken(IntPtr p, uint a, out IntPtr t);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool GetTokenInformation(IntPtr t, int c, IntPtr b, int n, out int r);
  [DllImport("advapi32.dll")] static extern bool EqualSid(IntPtr a, IntPtr b);
  [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern bool ConvertStringSidToSidW(string text, out IntPtr sid);
  [DllImport("kernelbase.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern bool DeriveCapabilitySidsFromName(string n, out IntPtr g, out uint ng, out IntPtr c, out uint nc);
  static void FreeSids(IntPtr list, uint count) {
    if (list == IntPtr.Zero) return;
    for (uint i = 0; i < count; ++i) LocalFree(Marshal.ReadIntPtr(list, checked((int)i * IntPtr.Size)));
    LocalFree(list);
  }
  public static void RequireNetworkCapabilities(IntPtr window, bool nativeExpected) {
    uint pid; GetWindowThreadProcessId(window, out pid);
    IntPtr process = OpenProcess(0x101000, false, pid), token = IntPtr.Zero, data = IntPtr.Zero;
    try {
      if (process == IntPtr.Zero || WaitForSingleObject(process, 0) != 258 || !OpenProcessToken(process, 8, out token))
        throw new InvalidOperationException("Cannot inspect the actual live Web3 process token");
      long birth, exited, kernel, user;
      if (!GetProcessTimes(process, out birth, out exited, out kernel, out user))
        throw new InvalidOperationException("Cannot pin the actual Web3 process birth");
      int received; data = Marshal.AllocHGlobal(65536);
      if (!GetTokenInformation(token, 29, data, 65536, out received) || received != 4 || Marshal.ReadInt32(data) != 1)
        throw new InvalidOperationException("Web3 fixture process is not an actual AppContainer");
      if (!GetTokenInformation(token, 30, data, 65536, out received))
        throw new InvalidOperationException("Cannot inspect actual Web3 token capabilities");
      uint count = unchecked((uint)Marshal.ReadInt32(data)); int offset = IntPtr.Size, stride = IntPtr.Size == 8 ? 16 : 8;
      if (count > 256 || received < offset + count * stride) throw new InvalidOperationException("Invalid token capabilities");
      foreach (string name in new string[] { "gesherInternet", "gesherLan", "gesherHostLoopback" }) {
        IntPtr groups = IntPtr.Zero, capabilities = IntPtr.Zero; uint groupCount = 0, capabilityCount = 0;
        try {
          if (!DeriveCapabilitySidsFromName(name, out groups, out groupCount, out capabilities, out capabilityCount) || capabilityCount != 1)
            throw new InvalidOperationException("Cannot derive the actual network capability " + name);
          bool present = false;
          for (uint i = 0; i < count; ++i) {
            IntPtr entry = IntPtr.Add(data, offset + checked((int)i * stride));
            uint flags = unchecked((uint)Marshal.ReadInt32(entry, IntPtr.Size));
            if ((flags & 4) != 0 && (flags & 16) == 0 && EqualSid(Marshal.ReadIntPtr(entry), Marshal.ReadIntPtr(capabilities))) present = true;
          }
          if (!present) throw new InvalidOperationException("Actual Web3 token lacks explicit fixture consent: " + name);
        } finally { FreeSids(groups, groupCount); FreeSids(capabilities, capabilityCount); }
      }
      foreach (string text in new string[] { "S-1-15-3-1", "S-1-15-3-3" }) {
        IntPtr sid;
        if (!ConvertStringSidToSidW(text, out sid)) throw new InvalidOperationException("Cannot derive native network SID");
        try {
          bool enabled = false;
          for (uint i = 0; i < count; ++i) {
            IntPtr entry = IntPtr.Add(data, offset + checked((int)i * stride));
            uint flags = unchecked((uint)Marshal.ReadInt32(entry, IntPtr.Size));
            if ((flags & 4) != 0 && (flags & 16) == 0 && EqualSid(Marshal.ReadIntPtr(entry), sid)) enabled = true;
          }
          if (enabled != nativeExpected) throw new InvalidOperationException("Native network capability " + text + " did not match explicit operator mode " + nativeExpected);
        } finally { LocalFree(sid); }
      }
      uint current;
      if (GetWindowThreadProcessId(window, out current) == 0 || current != pid || WaitForSingleObject(process, 0) != 258)
        throw new InvalidOperationException("Web3 HWND/process generation retired during token inspection");
      Console.WriteLine("ACTUAL_WEB3_NETWORK_TOKEN pid=" + pid + " birth=" + birth + " appcontainer=1 customInternet=1 customLAN=1 customHost=1 nativeInternet=" + (nativeExpected ? "1" : "0") + " nativeLAN=" + (nativeExpected ? "1" : "0"));
    } finally { if (data != IntPtr.Zero) Marshal.FreeHGlobal(data); if (token != IntPtr.Zero) CloseHandle(token); if (process != IntPtr.Zero) CloseHandle(process); }
  }
}
'@
}

$web3FailedBefore = $failed
$bcpWeb3 = (('core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app') | ForEach-Object { NoDrive "$Dir/$_.jar" }) -join ':'
$dvmWeb3 = @("-Xbootclasspath:$bcpWeb3", "-Ximage:$(NoDrive "$root/system")/framework/boot.art", '-Xint', '-Xusejit:false')
$web3Ports = ([GesherWeb3Servers]::Start()) -split ' '
$web3Proxy = [int]$web3Ports[0]
$web3Http = [int]$web3Ports[1]
Write-Host "INFO  web3: test proxy on 127.0.0.1:$web3Proxy, HTTP server on 127.0.0.1:$web3Http"

# Runs dalvikvm with $Arguments until $Done is in its log (or $Seconds pass), runs $During
# with the window's HWND and the log reader once $Ready is in the log, closes what is left,
# and checks $Expect. $During returns problems (strings).
function Web3ProcessState([int] $LauncherId, [string] $Text) {
  $identifiers = @($LauncherId)
  $identifiers += @([regex]::Matches($Text, '(?:app process for [^:]+: pid |system server pid )(\d+)') |
    ForEach-Object { [int]$_.Groups[1].Value } | Select-Object -Unique -Last 3)
  foreach ($targetId in ($identifiers | Select-Object -Unique)) {
    try {
      $target = Get-Process -Id $targetId -ErrorAction Stop
      Write-Host "INFO  web3 teardown process: pid $targetId $($target.ProcessName), handles $($target.HandleCount), CPU $($target.CPU)"
      foreach ($thread in ($target.Threads | Select-Object -First 40)) {
        try {
          $state = $thread.ThreadState
          $reason = if ($state -eq [Diagnostics.ThreadState]::Wait) { $thread.WaitReason } else { '-' }
          Write-Host "INFO  web3 teardown thread: pid $targetId tid $($thread.Id), state $state, wait $reason"
        } catch { Write-Host "INFO  web3 teardown thread: pid $targetId unavailable: $($_.Exception.Message)" }
      }
      if (Get-Command Web3NativeProcessState -CommandType Function -ErrorAction SilentlyContinue) {
        Web3NativeProcessState $targetId
      }
    } catch { Write-Host "INFO  web3 teardown process: pid $targetId unavailable: $($_.Exception.Message)" }
  }
}

function Web3Run([string] $Name, [string[]] $Arguments, [string[]] $Expect, [string] $Done,
                 [string] $Ready = '', [scriptblock] $During = $null, [int] $Seconds = 400,
                 [string] $NativeLibrary = 'web3_network.so',
                 [ValidateSet('', 'Allow', 'Deny')] [string] $LocationConsent = '') {
  if (-not (Test-Path -LiteralPath $web3Apk)) {
    Write-Host "FAIL  web3: $Name (web3app.apk is missing)"
    $script:failed++
    return ''
  }
  $log = Join-Path $env:RUNNER_TEMP "web3-$(Get-Random).log"
  $quoted = (@($dvmWeb3) + $Arguments | ForEach-Object { if ($_ -match '[\s"]') { '"' + $_ + '"' } else { $_ } }) -join ' '
  $psi = [Diagnostics.ProcessStartInfo]::new('cmd.exe', "/d /s /c `"`"$Web3RuntimeExe`" $quoted > `"$log`" 2>&1`"")
  $psi.Environment['GESHER_TRACE_FAULTS'] = '1'
  $psi.Environment['GESHER_WINDOW_DEBUG'] = '1'
  $psi.Environment['GESHER_WEBVIEW_DEBUG'] = '1'
  $psi.Environment['GESHER_UIA_TRACE'] = '1'
  $psi.Environment['GESHER_WEB3_PORTS'] = "$web3Proxy $web3Http"
  $psi.Environment['GESHER_WEB3_NATIVE'] = NoDrive ([IO.Path]::GetFullPath((Join-Path $Dir $NativeLibrary)))
  $psi.UseShellExecute = $false
  $p = [Diagnostics.Process]::Start($psi)
  $read = { if (Test-Path $log) { "$(Get-Content -Raw $log -ErrorAction SilentlyContinue)" } else { '' } }
  $problems = @()
  $deadline = (Get-Date).AddSeconds($Seconds)
  $hwnd = [IntPtr]::Zero
  $ran = $false
  $consentResponded = $false
  $consentOwner = 0
  $consentStarted = 0L
  $networkCapsChecked = $false
  $nativeNetworkCapture = $null
  while ((Get-Date) -lt $deadline -and -not $p.HasExited) {
    $text = & $read
    if ($LocationConsent -and -not $consentResponded -and $text.Contains('Web3 geo requesting location permissions')) {
      if ($Arguments -contains 'com.gesher.app.Launcher') {
        # The dialog belongs to the system server of this isolated test device.
        $consentReadyFile = Join-Path $root 'data-web3/system/gesher-device.ready'
        if (Test-Path -LiteralPath $consentReadyFile) {
          [void][int]::TryParse((Get-Content -LiteralPath $consentReadyFile -Raw).Trim(), [ref]$consentOwner)
        }
      } else {
        $owner = Get-Web3StandaloneConsentOwner $p $Web3RuntimeExe
        $consentOwner = if ($owner) { $owner.Id } else { 0 }
        $consentStarted = if ($owner) { $owner.Started } else { 0L }
      }
      if ([Web3LocationConsent]::Respond($consentOwner, $LocationConsent -eq 'Allow', $consentStarted)) {
        $consentResponded = $true
        Write-Host "INFO  web3: fixture location consent $LocationConsent, owner $consentOwner"
      }
    }
    if ($hwnd -eq [IntPtr]::Zero) {
      $m = [regex]::Match($text, 'first frame drawn \((\d+) presented\), \w+, hwnd 0x([0-9a-f]+)')
      if ($m.Success) { $hwnd = [IntPtr][Convert]::ToInt64($m.Groups[2].Value, 16) }
    }
    if (-not $networkCapsChecked -and $hwnd -ne [IntPtr]::Zero -and $Arguments -contains 'com.gesher.app.Launcher') {
      $networkCapsChecked = $true
      $nativeNetworkCapture = Start-Web3NativeNetworkEvidence $hwnd
      try {
        [GesherWeb3Win32]::RequireNetworkCapabilities($hwnd, $web3ExpectedNativeNetwork)
        Write-Host 'PASS  web3: actual AppContainer token has INTERNET and the explicit fixture LAN/PC localhost grants'
      } catch { $problems += "actual network token: $_" }
    }
    if ($During -and -not $ran -and $Ready -and $text.Contains($Ready) -and $hwnd -ne [IntPtr]::Zero) {
      $ran = $true
      $problems += & $During $hwnd $read
    }
    if ($text.Contains($Done)) { break }
    Start-Sleep -Milliseconds 250
  }
  if ($During -and -not $ran) { $problems += "never ready ('$Ready')" }
  if ($DefaultNetworkOnly -and $Arguments -contains 'com.gesher.app.Launcher' -and -not $networkCapsChecked) {
    $problems += 'default network case never exposed an actual app HWND for native-capability absence proof'
  }
  if (-not (& $read).Contains($Done)) { $problems += "no '$Done' in $Seconds s" }
  # The activity finishes itself; the process ends with it (else the window is closed).
  if (-not $p.WaitForExit(60000)) {
    if ($hwnd -ne [IntPtr]::Zero -and [GesherWeb3Win32]::IsWindow($hwnd)) {
      [void][GesherWeb3Win32]::PostMessageW($hwnd, 0x0010 <# WM_CLOSE #>, [IntPtr]::Zero, [IntPtr]::Zero)
    }
    if (-not $p.WaitForExit(60000)) {
      # The existing deadline has already failed. Evidence collection cannot
      # turn a late exit into a passing result or extend the acceptance window.
      $problems += 'did not exit after 60+60 s and WM_CLOSE'
      Write-Host "INFO  web3: original teardown deadline FAILED for $Name before diagnostic collection (60+60 s and WM_CLOSE)"
      Web3ProcessState $p.Id "$(& $read)"
      if (-not $p.HasExited) { $p.Kill($true); $p.WaitForExit(); $problems += 'killed' }
    }
  }
  $text = & $read
  Receive-Web3NativeNetworkEvidence $nativeNetworkCapture
  ($text -split "`n" | Where-Object { $_ -match 'ACTUAL_QUERY_FIXTURE_MODULE' } |
    ForEach-Object { "INFO  web3 actual fixture executable: $_" }) | Out-Host
  $processExit = $p.ExitCode
  Write-Host ("INFO  web3 process result: {0}, exit 0x{1:X8}" -f $(if ($Arguments -contains 'com.gesher.app.Launcher') { 'device launcher' } else { 'single-process VM' }), $processExit)
  if ($processExit -ne 0) { $problems += ('process exit 0x{0:X8}' -f $processExit) }
  if ($Arguments -contains 'com.gesher.app.Launcher') {
    $ended = [regex]::Match($text, '(?m)^gesher-app: the process of com\.gesher\.web3app ended \(exit code (-?\d+)\)\r?$')
    if (-not $ended.Success -or $ended.Groups[1].Value -ne '0') {
      $problems += 'missing a normal exit-code-zero completion from the actual app process'
    }
    Write-Host ("INFO  web3 device completion: " + $(if ($ended.Success) { $ended.Value.Trim() } else { '(no child exit-code marker)' }))
  }
  # Preserve the actual successful teardown evidence too, rather than only
  # checking that its marker existed beyond the normal first-80-line summary.
  ($text -split "`n" | Where-Object { $_ -match '^(Web3 a11y (finish|onPause|onStop|onDestroy|done)|gesher-app: window "Web3 test" teardown:)' } |
    Select-Object -Last 40 | ForEach-Object { "INFO  web3 lifecycle: $_".TrimEnd() }) | Out-Host
  foreach ($want in $Expect) {
    if (-not $text.Contains($want)) { $problems += "missing '$want'" }
  }
  if (-not $problems) {
    Write-Host "PASS  web3: $Name"
  } else {
    Write-Host "FAIL  web3: $Name ($($problems -join '; '))"
    # What the app and Gesher said (not the thread dump of a killed process).
    ($text -split "`n" | Where-Object { $_ -match '(Web3 |gesher-|Exception|Error|FATAL|Abort|chromium|^\s+at )' } |
      Select-Object -First 150) | Out-Host
    # Provider tracing can fill the first 150 lines before finish/teardown.
    # Keep its actual end, including any existing native thread-watch report.
    Write-Host 'INFO  web3 failure: last 120 nonempty application-log lines follow'
    ($text -split "`n" | Where-Object { $_.Trim() } | Select-Object -Last 120) | Out-Host
    if ($Arguments -contains 'com.gesher.app.Launcher') {
      # The launcher forwards app output, not the server's lifecycle decisions.
      # Read both original files on this runner; no local artifact download.
      foreach ($name in @('system_server.log', 'com.gesher.web3app.log')) {
        $deviceLog = Join-Path "$root/logs-web3" $name
        if (Test-Path -LiteralPath $deviceLog) {
          Write-Host "INFO  web3 failure: last 120 lines of device $name follow"
          Get-Content -LiteralPath $deviceLog -Tail 120 | Out-Host
        }
      }
    }
    $script:failed++
  }
  ($text -split "`n" | Select-String -Pattern '^(Web3 |gesher-a11y: |gesher-net: |gesher-webview: )' |
    Select-Object -First 80 | ForEach-Object { "INFO  $_".TrimEnd() }) | Out-Host
  return $text
}

# --- androidx.webkit ------------------------------------------------------------
if (-not $DefaultNetworkOnly) {
$compatExpect = @(
  'WEB_MESSAGE_ARRAY_BUFFER=true',
  'Web3 compat ArrayBuffer listener: 70000 bytes intact true',
  'Web3 compat ArrayBuffer page-to-app port bytes intact true',
  'Web3 compat ArrayBuffer main-frame, reply, app-to-page port, empty buffer true',
  'Web3 compat ArrayBuffer callbacks intact true',
  'gesher-webview: androidx.webkit: the support library glue is Gesher''s',
  'Web3 compat all features supported true',
  "Web3 compat proxy override set to 127.0.0.1:$web3Proxy",
  'Web3 compat multi-process true',
  'Web3 compat safe browsing after setSafeBrowsingEnabled(false): false',
  'Web3 compat getWebViewClient is the app''s true',
  "Web3 compat listener: 'hello early-web3-proxied.test' from http://web3-proxied.test main frame true",
  'Web3 compat title: "got pong:hello early-web3-proxied.test"',
  "Web3 compat listener: 'window got compat-post'",
  'Web3 compat page got postWebMessage: "compat-post"',
  'Web3 compat after ScriptHandler.remove: "got pong:hello undefined"',
  'Web3 compat done')
$compatName = 'web3app.apk''s CompatActivity: androidx.webkit 1.18.0 (Maven) on Gesher''s WebView: WebViewFeature.isFeatureSupported (WEB_MESSAGE_LISTENER, DOCUMENT_START_SCRIPT, PROXY_OVERRIDE, MULTI_PROCESS, ...), ProxyController (a page only the test proxy serves), a WebMessageListener with replies, a document-start script and its removal, WebViewCompat.postWebMessage, WebSettingsCompat Safe Browsing'
function CompatProxied([string] $Name, [int] $Before) {
  $seen = ([GesherWeb3Servers]::Log -split "`n" | Select-Object -Skip $Before) -join "`n"
  if ($seen.Contains('proxy GET http://web3-proxied.test/compat.html')) {
    Write-Host "PASS  web3: $Name went through the ProxyController override (the test proxy served http://web3-proxied.test/compat.html)"
  } else {
    Write-Host "FAIL  web3: $Name did not reach the test proxy (it saw: $($seen -replace "`n", ' | '))"
    $script:failed++
  }
}

$before = ([GesherWeb3Servers]::Log -split "`n").Count - 1
$null = Web3Run "$compatName (single process)" @('com.gesher.app.Main', '--window', '--display', '400x800@160',
  '--activity', 'com.gesher.web3app.CompatActivity', (NoDrive $web3Apk)) ($compatExpect + 'gesher-app: done') 'Web3 compat done'
CompatProxied 'the single process''s WebView' $before

# --- navigator.geolocation ---------------------------------------------------------
$geoExpect = @(
  'Web3 geo location permissions granted',
  'Web3 geo test location set: 31.7683 35.2137',
  'Web3 geo onGeolocationPermissionsShowPrompt: file:///',
  'Web3 geo getCurrentPosition: "31.7683 35.2137 accuracy 7 altitude 754"',
  'Web3 geo watchPosition: [', '32.0853 34.7818 accuracy 7',
  'Web3 geo with geolocation disabled: "error 1',
  'Web3 geo done')
$geoSavedData = $env:ANDROID_DATA
$geoData = Join-Path $root ("data-web3-geo-" + [guid]::NewGuid().ToString('N'))
$env:ANDROID_DATA = NoDrive $geoData
New-Item -ItemType Directory -Path $geoData | Out-Null
try {
$geoArgs = @('com.gesher.app.Main', '--window', '--display', '400x800@160', '--activity',
  'com.gesher.web3app.GeoActivity', (NoDrive $web3Apk))
$denied = Web3Run 'geolocation fixture: denying runtime location consent finishes without starting providers or WebViews' `
  $geoArgs @('Web3 geo location permissions denied', 'Web3 geo done', 'gesher-app: done') 'Web3 geo done' -LocationConsent Deny
if ($denied.Contains('Web3 geo test location set:') -or $denied.Contains('Web3 geo onGeolocationPermissionsShowPrompt:')) {
  Write-Host 'FAIL  web3: denied runtime consent started geolocation'
  $failed++
}
$null = Web3Run 'web3app.apk''s GeoActivity: navigator.geolocation in a WebView answered from LocationManager (test providers): getCurrentPosition after onGeolocationPermissionsShowPrompt, watchPosition following the test location, error 1 with geolocation disabled (single process)' @(
  'com.gesher.app.Main', '--window', '--display', '400x800@160', '--activity', 'com.gesher.web3app.GeoActivity',
  (NoDrive $web3Apk)) ($geoExpect + 'gesher-app: done') 'Web3 geo done' -LocationConsent Allow
} finally { $env:ANDROID_DATA = $geoSavedData }

# --- Accessibility -------------------------------------------------------------------
# A UI Automation client, as Narrator: the app's window's tree has the Android views (and
# WebView2's page under the WebView); it invokes the button, sets the edit text and
# toggles the check box.
$uiaClient = {
  param($hwnd, $read)
  $job = Start-ThreadJob -ArgumentList ([long]$hwnd) -ScriptBlock {
    param($h)
    $out = [Collections.Generic.List[string]]::new()
    try {
      Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes -ErrorAction Stop
      $A = [System.Windows.Automation.AutomationElement]
      Write-Output 'phase: AutomationElement.FromHandle'
      $root = $A::FromHandle([IntPtr]$h)
      Write-Output 'phase: read control tree'
      $find = {
        param($name)
        $cond = [System.Windows.Automation.PropertyCondition]::new($A::NameProperty, $name)
        for ($i = 0; $i -lt 40; $i++) {
          $e = $root.FindFirst([System.Windows.Automation.TreeScope]::Descendants, $cond)
          if ($e) { return $e }
          Start-Sleep -Milliseconds 500
        }
        return $null
      }
      # The tree, for the log: control view, 4 levels.
      $walker = [System.Windows.Automation.TreeWalker]::ControlViewWalker
      $dump = [Collections.Generic.List[string]]::new()
      $visit = $null
      $visit = {
        param($e, $depth)
        if ($depth -gt 4 -or $dump.Count -gt 40) { return }
        $c = $e.Current
        $dump.Add(('  ' * $depth) + $c.ControlType.ProgrammaticName.Replace('ControlType.', '') + " '" + $c.Name + "' (" + $c.FrameworkId + ")")
        $child = $walker.GetFirstChild($e)
        while ($child) { & $visit $child ($depth + 1); $child = $walker.GetNextSibling($child) }
      }
      & $visit $root 0
      $out.Add("tree: " + ($dump -join ' | '))
      Write-Output 'phase: find and invoke Android button'
      $button = & $find 'Android button'
      if ($button) {
        $out.Add("button: " + $button.Current.ControlType.ProgrammaticName + " (" + $button.Current.FrameworkId + ")")
        $button.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
        $out.Add('invoked')
      } else { $out.Add('no Android button') }
      Write-Output 'phase: find and set Android edit text'
      $edit = & $find 'Your name'
      if ($edit) {
        $out.Add("edit: " + $edit.Current.ControlType.ProgrammaticName)
        $edit.GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern).SetValue('Narrator')
        $out.Add('value set')
      } else { $out.Add('no edit text') }
      Write-Output 'phase: find and toggle Android check box'
      $check = & $find 'Remember me'
      if ($check) {
        $out.Add("check box: " + $check.Current.ControlType.ProgrammaticName)
        $check.GetCurrentPattern([System.Windows.Automation.TogglePattern]::Pattern).Toggle()
        $out.Add('toggled')
      } else { $out.Add('no check box') }
      Write-Output 'phase: find WebView page button'
      $press = & $find 'Press me'
      if ($press) {
        $out.Add("web button: " + $press.Current.ControlType.ProgrammaticName + " (" + $press.Current.FrameworkId + ")")
        $press.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
        $out.Add('web invoked')
      } else { $out.Add('no web button') }
    } catch {
      $out.Add("UI Automation failed: $($_.Exception.Message)")
    }
    return $out
  }
  $results = @()
  if (Wait-Job $job -Timeout 150) { $results = @(Receive-Job $job) }
  else { $results = @(Receive-Job $job) + 'UI Automation timed out' }
  Remove-Job $job -Force
  $results | ForEach-Object { Write-Host "INFO  web3 UI Automation: $_" }
  $problems = @()
  if ($results -notcontains 'web invoked') { $problems += 'the WebView page button was not invoked through UI Automation' }
  if ($results -notcontains 'invoked') { $problems += 'the Android button was not invoked through UI Automation' }
  if ($results -notcontains 'value set') { $problems += 'the edit text was not set through UI Automation' }
  if ($results -notcontains 'toggled') { $problems += 'the check box was not toggled through UI Automation' }
  if (-not ($results | Where-Object { $_ -like 'button: ControlType.Button*' })) { $problems += 'the Android button is not a UIA Button' }
  if (-not ($results | Where-Object { $_ -like 'web button: *' })) { $problems += 'WebView2''s page is not in the window''s UIA tree' }
  return $problems
}
$a11yExpect = @(
  'Web3 a11y host: android.webkit.WebView virtual -1',
  "button 'Press me' android.widget.Button clickable true",
  "heading 'Web content'",
  'Web3 a11y provider click true: title "pressed 1"',
  'Web3 a11y provider set text true: field "typed by accessibility"',
  'gesher-a11y: accessibility enabled (',
  'Web3 a11y AccessibilityManager enabled true',
  'gesher-a11y: announcement for UI Automation: Web3 announcement',
  'Web3 a11y UI Automation web button: title "pressed 2"',
  'Web3 a11y UI Automation: clicks 1, text set true, toggled true, accessibility enabled true',
  'Web3 a11y done')
$a11yName = 'web3app.apk''s A11yActivity: the WebView''s AccessibilityNodeProvider from WebView2''s UI Automation tree (heading, button clicked, field set), and a UI Automation client reading the app''s window (Android''s views as UIA Button, Edit, CheckBox: invoked, set, toggled; WebView2''s page under the WebView), AccessibilityManager enabled for it, an announcement'
# Narrator sets Windows' screen reader flag: the app's accessibility is on while it is.
function Web3ScreenReader([bool] $On) {
  if (-not [GesherWeb3Win32]::ScreenReader($On)) { Write-Host "INFO  web3: SPI_SETSCREENREADER $On failed" }
}
Web3ScreenReader $true
try {
$null = Web3Run "$a11yName (single process)" @('com.gesher.app.Main', '--window', '--display', '400x800@160',
  '--activity', 'com.gesher.web3app.A11yActivity', (NoDrive $web3Apk)) ($a11yExpect + 'gesher-app: done') 'Web3 a11y done' 'Web3 a11y ready for UI Automation' $uiaClient
} finally { Web3ScreenReader $false }
}

# --- The Gesher device: app processes of a system server ------------------------------
$bindingExpect = @(
  'Web3 net per-network DNS resolved example.com true',
  'Web3 net bound SocketFactory kernel interface and source address true',
  'Web3 net explicit TCP and UDP socket binding true',
  'Web3 net Network.openConnection server observed the selected source address true',
  'Web3 net process socket and DNS binding, invalid network preservation, unbind true',
  'Web3 net missing-network DNS refused fallback true',
  'Web3 net NDK: PASS selected-network sockets/process/DNS, raw DNS poll/result/NXDOMAIN/cancel/errors')
$null = Web3Run 'selected Network: real socket/process routing and DNS, bound HTTP, NDK raw DNS completion and cancellation (single process)' @('com.gesher.app.Main', '--window', '--display', '400x800@160', '--activity', 'com.gesher.web3app.BindingActivity', (NoDrive $web3Apk)) ($bindingExpect + 'raw DNS poll/result/NXDOMAIN/cancel/errors abi=x86_64' + 'Web3 net done') 'Web3 net done'
$null = Web3Run 'arm64 NDK selected Network: socket/process source, getaddrinfo and raw DNS query/send/result/cancel/errors (single process)' @('com.gesher.app.Main', '--window', '--display', '400x800@160', '--activity', 'com.gesher.web3app.BindingActivity', (NoDrive $web3Apk)) ($bindingExpect + 'raw DNS poll/result/NXDOMAIN/cancel/errors abi=arm64' + 'Web3 net done') 'Web3 net done' -NativeLibrary 'web3_network_arm64.so'
$savedData = $env:ANDROID_DATA
$savedLogs = $env:GESHER_LOGS
$savedWeb3Sandbox = $env:GESHER_SANDBOX
$env:GESHER_SANDBOX = 'appcontainer-trusted'
$env:ANDROID_DATA = NoDrive "$root/data-web3"
$env:GESHER_LOGS = NoDrive "$root/logs-web3"
New-Item -ItemType Directory -Force "$root/data-web3" | Out-Null
$env:GESHER_SHORTCUTS = '0'
$env:GESHER_WEB3_PORTS = "$web3Proxy $web3Http"
# The persistent fixture device inherits the first launcher's environment.
# Later Web3Run environment changes cannot supply its native fixture path.
$savedWeb3Native = $env:GESHER_WEB3_NATIVE
$env:GESHER_WEB3_NATIVE = NoDrive ([IO.Path]::GetFullPath((Join-Path $Dir 'web3_network.so')))
$web3NetworkConsentAttempted = $false
function Web3FixtureCommand([string[]] $Arguments, [switch] $BootFixture) {
  $vm = @($dvmWeb3)
  if ($BootFixture) {
    # Java runtime packages include their defining loader. This isolated helper
    # reads package-private control state, using the established fixture loader.
    $vm[0] = "-Xbootclasspath:${bcpWeb3}:$(NoDrive "$Dir/services-tests.dex")"
  }
  $result = Invoke-GtestProcess $Web3RuntimeExe ($vm + $Arguments) $Dir 120
  $text = $result.Stdout + $result.Stderr
  Write-Host $text
  if ($result.Problem -or $result.TimedOut -or -not $result.ProcessComplete -or -not $result.ReadersComplete -or $result.Exit -ne 0) {
    throw "Web3 fixture setup failed: $($result.Problem); exit $($result.Exit)"
  }
  return $text
}
try {
  $null = Web3FixtureCommand @('com.gesher.app.Launcher', 'install', (NoDrive $web3Apk))
  $networkSetupArgs = @('com.gesher.server.FixtureNetworkSetup')
  $networkData = NoDrive "$root/data-web3"
  $web3NetworkConsentAttempted = $true
  $grant = Web3FixtureCommand ($networkSetupArgs + @('grant', $networkData, 'com.gesher.web3app')) -BootFixture
  if (-not $grant.Contains('FixtureNetworkSetup grant UID ')) { throw 'Explicit fixture network consent was not recorded' }
  $launch = @('com.gesher.app.Launcher', 'launch', (NoDrive $web3Apk), '--window')
  $deviceEnd = 'gesher-app: the process of com.gesher.web3app ended'
  if ($DefaultNetworkOnly) {
    $null = Web3Run 'default OFF device: selected Network Java/NDK routing and raw DNS (x86_64)' ($launch + '--activity', 'com.gesher.web3app.BindingActivity') ($bindingExpect + 'raw DNS poll/result/NXDOMAIN/cancel/errors abi=x86_64' + 'Web3 net done') 'Web3 net done'
    $null = Web3Run 'default OFF device: selected Network Java/NDK routing and raw DNS (arm64)' ($launch + '--activity', 'com.gesher.web3app.BindingActivity', '--ez', 'arm64Native', 'true') ($bindingExpect + 'raw DNS poll/result/NXDOMAIN/cancel/errors abi=arm64' + 'Web3 net done') 'Web3 net done' -NativeLibrary 'web3_network_arm64.so'
  } else {
  $before = ([GesherWeb3Servers]::Log -split "`n").Count - 1
  $null = Web3Run "the Gesher device: $compatName (web3app.apk's app process)" ($launch + '--activity', 'com.gesher.web3app.CompatActivity') ($compatExpect + 'gesher-app: app process for com.gesher.web3app: pid ') 'Web3 compat done'
  CompatProxied 'the app process''s WebView' $before

  $null = Web3Run 'the Gesher device: navigator.geolocation getCurrentPosition, watchPosition and disabled-setting errors from LocationManager test providers (app process)' ($launch + '--activity', 'com.gesher.web3app.GeoActivity') $geoExpect 'Web3 geo done' -LocationConsent Allow
  $null = Web3Run 'the Gesher device: arm64 NDK selected Network socket/process source, getaddrinfo and raw DNS query/send/result/cancel/errors (app process)' ($launch + '--activity', 'com.gesher.web3app.BindingActivity', '--ez', 'arm64Native', 'true') ($bindingExpect + 'raw DNS poll/result/NXDOMAIN/cancel/errors abi=arm64' + 'Web3 net done') 'Web3 net done' -NativeLibrary 'web3_network_arm64.so'

  Web3ScreenReader $true
  try {
    $null = Web3Run "the Gesher device: $a11yName (web3app.apk's app process)" ($launch + '--activity', 'com.gesher.web3app.A11yActivity') $a11yExpect 'Web3 a11y done' 'Web3 a11y ready for UI Automation' $uiaClient
  } finally { Web3ScreenReader $false }

  # Windows' proxy settings: a proxy server (the test proxy, which forwards what is not
  # its own), then a PAC script; the user's settings are restored whatever happens.
  [GesherWeb3Proxy]::Save()
  try {
    $bypass = '<local>;*.github.com;*.githubusercontent.com;*.actions.githubusercontent.com;*.blob.core.windows.net;*.visualstudio.com'
    if (-not [GesherWeb3Proxy]::SetServer("127.0.0.1:$web3Proxy", $bypass)) { Write-Host 'INFO  web3: InternetSetOption (proxy server) failed' }
    $null = Web3Run 'the Gesher device: web3app.apk''s NetActivity with Windows'' proxy server set (Internet Options): ConnectivityManager.getDefaultProxy, Proxy.getDefaultHost/Port and HttpURLConnection through it; the sticky CONNECTIVITY_ACTION; a PendingIntent network request' ($launch + '--activity', 'com.gesher.web3app.NetActivity') @(
      'Web3 net default proxy: ', "127.0.0.1",
      "Web3 net Proxy.getDefaultHost 127.0.0.1 port $web3Proxy",
      'Web3 net CONNECTIVITY_ACTION sticky: true',
      'Web3 net CONNECTIVITY_ACTION received: ', ' connected true',
      'Web3 net CONNECTIVITY_ACTION delivered true',
      'Web3 net PendingIntent request: ', ' for request true',
      'Web3 net per-network DNS resolved example.com true',
      'Web3 net bound SocketFactory kernel interface and source address true',
      'Web3 net explicit TCP and UDP socket binding true',
      'Web3 net Network.openConnection server observed the selected source address true',
      'Web3 net process socket and DNS binding, invalid network preservation, unbind true',
      'Web3 net missing-network DNS refused fallback true',
      'Web3 net NDK: PASS selected-network sockets/process/DNS, raw DNS poll/result/NXDOMAIN/cancel/errors',
      'raw DNS poll/result/NXDOMAIN/cancel/errors abi=x86_64',
      'Web3 net http://web3-proxied.test/net: 200 proxied by the test proxy for web3-proxied.test',
      'Web3 net done') 'Web3 net done'

    # Windows may fetch the script as soon as PAC is enabled, before the app starts.
    $before = ([GesherWeb3Servers]::Log -split "`n").Count - 1
    if (-not [GesherWeb3Proxy]::SetPac("http://127.0.0.1:$web3Http/proxy.pac")) { Write-Host 'INFO  web3: InternetSetOption (PAC) failed' }
    $null = Web3Run 'the Gesher device: web3app.apk''s NetActivity with a PAC script in Windows'' settings: a PAC default proxy, PacProxySelector answered by Windows'' evaluation of the script (one host through the proxy, the rest direct)' ($launch + '--activity', 'com.gesher.web3app.NetActivity', '--ez', 'pac', 'true') @(
      "pac http://127.0.0.1:$web3Http/proxy.pac",
      'Web3 net http://pac-proxied.test/net: 200 proxied by the test proxy for pac-proxied.test',
      'Web3 net direct under PAC: 200 direct from the test server',
      'Web3 net done') 'Web3 net done'
    $seen = ([GesherWeb3Servers]::Log -split "`n" | Select-Object -Skip $before) -join "`n"
    if ($seen.Contains('http GET /proxy.pac') -and -not $seen.Contains("proxy GET http://127.0.0.1:$web3Http/direct")) {
      Write-Host 'PASS  web3: the PAC script was fetched by Windows, and the URL it says DIRECT for did not go through the proxy'
    } else {
      Write-Host "FAIL  web3: the PAC script's direct URL (servers saw: $($seen -replace "`n", ' | '))"
      $failed++
    }
  } finally {
    [GesherWeb3Proxy]::Restore()
  }

  # Gesher's own proxy (com.gesher.net.ProxySetting), with Windows' settings restored: a
  # package's saved setting, then one launch's --proxy over it.
  $proxyLog = Join-Path $env:RUNNER_TEMP 'web3-proxy-command.log'
  $pc = Start-Process "$Web3RuntimeExe" -ArgumentList (@($dvmWeb3) + 'com.gesher.app.Launcher', 'proxy', 'com.gesher.web3app', 'direct') `
    -NoNewWindow -PassThru -RedirectStandardOutput $proxyLog -RedirectStandardError "$proxyLog.err"
  if (-not $pc.WaitForExit(120000)) { $pc.Kill($true) }
  $saved = Join-Path $env:ANDROID_DATA 'system/proxy.properties'
  if ("$(Get-Content -Raw $proxyLog -ErrorAction SilentlyContinue)".Contains('proxy of com.gesher.web3app: direct') -and
      "$(Get-Content -Raw $saved -ErrorAction SilentlyContinue)".Contains('proxy.com.gesher.web3app=direct')) {
    Write-Host 'PASS  web3: gesher-app proxy com.gesher.web3app direct saved the package''s setting'
  } else {
    Write-Host "FAIL  web3: gesher-app proxy did not save the package's setting ($(Get-Content -Raw $proxyLog -ErrorAction SilentlyContinue))"
    $failed++
  }
  $null = Web3Run 'the Gesher device: web3app.apk''s NetActivity launched with --proxy (Gesher''s own proxy over the package''s saved direct, Windows'' settings off): Proxy.getDefaultHost/Port and HttpURLConnection through it' ($launch + '--activity', 'com.gesher.web3app.NetActivity', '--proxy', "127.0.0.1:$web3Proxy") @(
    "gesher-net: Gesher's proxy (GESHER_PROXY=127.0.0.1:$web3Proxy)",
    "Web3 net Proxy.getDefaultHost 127.0.0.1 port $web3Proxy",
    'Web3 net http://web3-proxied.test/net: 200 proxied by the test proxy for web3-proxied.test',
    'Web3 net done') 'Web3 net done'

  # The control panel's proxy settings (tools/package/gesher-control-panel.ps1's production
  # Set-ProxySetting, as its dialogs save them), each followed by a fresh app process: every
  # app's proxy, the package's own direct over it, then "Same as every app" again.
  . (Join-Path $PSScriptRoot '../shell/ControlCenterSource.ps1')
  $panelSource = Get-ControlCenterSource (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1')
  $panelTokens = $null; $panelErrors = $null
  $panelAst = [Management.Automation.Language.Parser]::ParseInput($panelSource, [ref]$panelTokens, [ref]$panelErrors)
  if ($panelErrors.Count) {
    throw "Production control-panel source failed to parse: $($panelErrors.Message -join '; ')"
  }
  foreach ($name in 'ConvertTo-ProxyValue', 'Read-ProxyProperties', 'ConvertFrom-PropertiesEscapes',
          'ConvertTo-PropertiesValue', 'Get-ProxySettings', 'Set-ProxySetting') {
    $definitions = @($panelAst.FindAll({ param($node)
      $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name }, $false))
    if ($definitions.Count -ne 1) {
      throw "Expected one production function '$name'; found $($definitions.Count)"
    }
    . ([scriptblock]::Create($definitions[0].Extent.Text))
  }
  $script:ProxyFile = $saved
  $proxiedGet = 'proxy GET http://web3-proxied.test/net'
  function PanelProxyRun([string] $Name, [string[]] $Expect, [bool] $Proxied) {
    Write-Host "INFO  web3: the control panel saved proxy.properties: $((Get-Content -LiteralPath $script:ProxyFile) -join ' | ')"
    $before = ([GesherWeb3Servers]::Log -split "`n").Count - 1
    $null = Web3Run $Name ($launch + '--activity', 'com.gesher.web3app.NetActivity') ($Expect + 'Web3 net done') 'Web3 net done'
    $seen = ([GesherWeb3Servers]::Log -split "`n" | Select-Object -Skip $before) -join "`n"
    if ($seen.Contains($proxiedGet) -eq $Proxied) {
      Write-Host "PASS  web3: the test proxy $(if ($Proxied) { 'served' } else { 'did not see' }) the fresh process's request ($Name)"
    } else {
      Write-Host "FAIL  web3: the test proxy's requests for $Name ($($seen -replace "`n", ' | '))"
      $script:failed++
    }
  }
  $panelProxy = "127.0.0.1:$web3Proxy"
  Set-ProxySetting '' $panelProxy
  Set-ProxySetting 'com.gesher.web3app' $null
  PanelProxyRun 'the Gesher device: the control panel''s proxy for every app, in a fresh NetActivity process' @(
    "gesher-net: Gesher's proxy (GESHER_PROXY=$panelProxy)",
    "Web3 net Proxy.getDefaultHost 127.0.0.1 port $web3Proxy",
    'Web3 net http://web3-proxied.test/net: 200 proxied by the test proxy for web3-proxied.test') $true
  Set-ProxySetting 'com.gesher.web3app' 'direct'
  PanelProxyRun 'the Gesher device: the control panel''s direct for the package over every app''s proxy, in a fresh process' @(
    "gesher-net: Gesher's proxy (GESHER_PROXY=direct)",
    'Web3 net http://web3-proxied.test/net: failed: ') $false
  Set-ProxySetting 'com.gesher.web3app' $null
  PanelProxyRun 'the Gesher device: the control panel''s "Same as every app" for the package, in a fresh process' @(
    "gesher-net: Gesher's proxy (GESHER_PROXY=$panelProxy)",
    'Web3 net http://web3-proxied.test/net: 200 proxied by the test proxy for web3-proxied.test') $true
  }
} finally {
  if ($web3NetworkConsentAttempted) {
    try {
      $clear = Web3FixtureCommand ($networkSetupArgs + @('clear', $networkData, 'com.gesher.web3app')) -BootFixture
      if (-not $clear.Contains('FixtureNetworkSetup clear UID ')) { throw 'Fixture network consent cleanup was not recorded' }
    } catch { Write-Host "FAIL  web3: fixture network consent cleanup: $_"; $script:failed++ }
  }
  $shutdownLog = Join-Path $env:RUNNER_TEMP 'web3-device-shutdown.log'
  $sd = Start-Process "$Web3RuntimeExe" -ArgumentList (@($dvmWeb3) + 'com.gesher.app.Launcher', 'shutdown') `
    -NoNewWindow -PassThru -RedirectStandardOutput $shutdownLog -RedirectStandardError "$shutdownLog.err"
  if (-not $sd.WaitForExit(120000)) { $sd.Kill($true); Write-Host 'INFO  web3: the device shutdown timed out' }
  $env:ANDROID_DATA = $savedData
  $env:GESHER_LOGS = $savedLogs
  if ($null -eq $savedWeb3Sandbox) { Remove-Item Env:GESHER_SANDBOX -ErrorAction SilentlyContinue }
  else { $env:GESHER_SANDBOX = $savedWeb3Sandbox }
  if ($null -eq $savedWeb3Native) { Remove-Item Env:GESHER_WEB3_NATIVE -ErrorAction SilentlyContinue }
  else { $env:GESHER_WEB3_NATIVE = $savedWeb3Native }
  Remove-Item Env:GESHER_SHORTCUTS, Env:GESHER_WEB3_PORTS -ErrorAction SilentlyContinue
  [GesherWeb3Servers]::Stop()
}
([GesherWeb3Servers]::Log -split "`n" | Select-Object -First 40 | ForEach-Object { "INFO  web3 servers: $_" }) | Out-Host
if ($failed -eq $web3FailedBefore) { Write-Host 'INFO  web3: every check passed' }
} finally {
  if ($null -eq $web3SavedUiLocale) { Remove-Item Env:GESHER_LOCALES -ErrorAction SilentlyContinue }
  else { $env:GESHER_LOCALES = $web3SavedUiLocale }
}
