param([string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'))

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../../..'))
$tokens = $null; $errors = $null
$ast = [Management.Automation.Language.Parser]::ParseInput((Get-ControlCenterSource $PanelPath), [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw ($errors | Out-String) }
$actionAst = [Management.Automation.Language.Parser]::ParseFile((Join-Path (Split-Path $PanelPath) 'gesher-panel-actions.ps1'), [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw ($errors | Out-String) }
foreach ($name in 'Set-Busy','Complete-DashboardAction','Install-PanelApk','New-PanelActionWorker',
        'Start-PanelAction','Complete-PanelAction','Test-PanelActionClose','Request-PanelActionStop',
        'Confirm-PanelActionStop','Complete-PanelActionClose') {
    $sourceAst = if ($name -in 'Install-PanelApk','New-PanelActionWorker') { $actionAst } else { $ast }
    $definition = @($sourceAst.FindAll({ param($node)
        $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $false))
    if ($definition.Count -ne 1) { throw "Expected one production function: $name" }
    $functionSource = $definition[0].Extent.Text
    if ($name -eq 'New-PanelActionWorker') {
        # Reject compiler invocation in the real owner and child paths. The
        # surrounding UI/IPC/native process code is the production implementation.
        $functionSource = $functionSource.Replace("`$ErrorActionPreference = 'Stop'", "`$ErrorActionPreference = 'Stop'`nfunction Add-Type { throw 'Action helper unexpectedly invoked a compiler' }")
    }
    . ([scriptblock]::Create($functionSource))
}
# The native functions are nested inside the production owner. Extract them
# unchanged for ABI inspection. The failure census below observes their real
# native acquisitions and releases without counting unrelated CLR/WPF handles.
foreach ($name in 'Initialize-PanelActionNative', 'Invoke-PanelActionNative') {
    $definition = @($actionAst.FindAll({ param($node)
        $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $true))
    if ($definition.Count -ne 1) { throw "Expected one production native function: $name" }
    if ($name -eq 'Invoke-PanelActionNative') { $nativeActionSource = $definition[0].Extent.Text }
    . ([scriptblock]::Create($definition[0].Extent.Text))
}
$script:Checks = 0
function Assert-Action([bool] $value, [string] $message) {
    if (-not $value) { throw $message }
    $script:Checks++
}
function Show-ModernConfirmDialog {
    # The close question's answer; the real dialog is a WPF window this check does not show.
    # Same parameters as gesher-panel-dialogs.ps1, so a renamed or missing argument fails here.
    param([Parameter(Mandatory)][string] $Title, [Parameter(Mandatory)][string] $Message, [string] $Detail = $null,
        [string] $ConfirmText = '', [string] $CancelText = '', [switch] $IsDanger, [switch] $IsWarning, $IconImage = $null,
        [string] $SubTitle = $null, [switch] $CancelIsDefault, [string] $SpecialAccessPackage = $null, [switch] $CloseOnly,
        [System.Windows.Window] $OwnerWindow = $null)
    $script:Confirmations++
    $script:ConfirmDetail = $Detail
    $script:ConfirmCancelDefault = [bool]$CancelIsDefault
    return $script:ConfirmAnswer
}
function Show-ModernMessageDialog([string] $Title, [string] $Message, [bool] $IsError) {
    $script:Messages.Add([PSCustomObject]@{ Message = $Message; Thread = [Threading.Thread]::CurrentThread.ManagedThreadId })
}
function Refresh-Dashboard {
    $script:Refreshes++
    if ($script:FailRefresh) { throw 'fixture refresh failed' }
    Assert-Action ([Threading.Thread]::CurrentThread.ManagedThreadId -eq $script:UiThread) 'Refresh crossed the dispatcher thread'
}
function Reset-Action {
    $script:ActionState = @{ Worker = $null; Completing = $false; Closed = $false; CloseRequested = $false; Message = '' }
    $script:Confirmations = 0; $script:ConfirmAnswer = $false; $script:ConfirmDetail = $null; $script:ConfirmCancelDefault = $false
    $script:UpdateState = @{ Phase = 'Idle' }
    $script:IsBusy = $false
    $script:Messages = [Collections.Generic.List[object]]::new()
    $script:Refreshes = 0; $script:FailRefresh = $false
    $script:Fixture = @{ Delay = 0; Exit = 0; MicrogExit = 0; DownloadFails = $false; NativeLogs = $true; LargeOutput = $false; ExitHost = $false; Hang = $false; SyncExit = 0; Listed = ''; ListedCalls = 0 }
    Save-ActionFixture
    [IO.File]::WriteAllText((Join-Path $here 'calls.log'), '')
    [IO.File]::Delete((Join-Path $here 'status.txt'))
    Set-Busy $false
}
function Save-ActionFixture {
    [IO.File]::WriteAllText((Join-Path $here 'fixture.json'), ($script:Fixture | ConvertTo-Json), [Text.UTF8Encoding]::new($false))
}
function Read-ActionCalls {
    ,@(Get-Content -LiteralPath (Join-Path $here 'calls.log') -Encoding UTF8 | Where-Object { $_ } | ForEach-Object { $_ | ConvertFrom-Json })
}
function Wait-ActionCall([int] $count) {
    # The helper runs on its own process; the dispatcher thread may block here.
    $deadline = [DateTime]::UtcNow.AddSeconds(30)
    while ($true) {
        # The helper may be appending a line while it is read here.
        $seen = try { (Read-ActionCalls).Count } catch { 0 }
        if ($seen -ge $count) { return }
        if ([DateTime]::UtcNow -gt $deadline) { throw 'Fixture helper did not start' }
        Start-Sleep -Milliseconds 50
    }
}
function Test-ProcessGone([int] $id) {
    $process = Get-Process -Id $id -ErrorAction SilentlyContinue
    if (-not $process) { return $true }
    try { return $process.WaitForExit(5000) } finally { $process.Dispose() }
}
function Drain-Action {
    # Real WPF dispatcher ticks while the real background runspace is blocked.
    # No sleeps, worker waits or EndInvoke on an incomplete handle occur here.
    $script:PumpTicks = 0; $script:PumpFailure = $null
    $script:PumpDeadline = [DateTime]::UtcNow.AddSeconds(15)
    $script:PumpFrame = [Windows.Threading.DispatcherFrame]::new()
    $timer = [Windows.Threading.DispatcherTimer]::new()
    $timer.Interval = [TimeSpan]::FromMilliseconds(10)
    $timer.Add_Tick({
        $script:PumpTicks++
        try {
            Complete-PanelAction
            if ([DateTime]::UtcNow -gt $script:PumpDeadline) { throw 'Dashboard action exceeded fixture deadline' }
        } catch { $script:PumpFailure = $_; $script:PumpFrame.Continue = $false }
        if (-not $script:ActionState.Worker) { $script:PumpFrame.Continue = $false }
    })
    try { $timer.Start(); [Windows.Threading.Dispatcher]::PushFrame($script:PumpFrame) }
    finally { $timer.Stop() }
    if ($script:PumpFailure) { throw $script:PumpFailure }
}

$scratchRoot = [IO.Path]::GetFullPath((Join-Path $repo 'out')) + [IO.Path]::DirectorySeparatorChar
# Exercise native process/script quoting independently of the request's paths.
# Codepoints preserve real Unicode under Windows PowerShell's source decoding.
$here = Join-Path $scratchRoot ('panel-actions- space & '' ' + [char]0x05e9 + [char]0x05dc + [char]0x05d5 + [char]0x05dd + [char]0x4e2d + '-' + [guid]::NewGuid().ToString('N'))
$null = [IO.Directory]::CreateDirectory($here)
$savedEnvironment = @{}
$passed = $false
foreach ($name in 'TMP','TEMP','GESHER_LAUNCH_ERROR_FILE','GESHER_LOCALES','GESHER_PANEL_UI_LANGUAGE') {
    $savedEnvironment[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
}
$script:UiThread = [Threading.Thread]::CurrentThread.ManagedThreadId
$window = [Windows.Window]::new()
$activityBar = [Windows.Controls.ProgressBar]::new()
$statusMessage = [Windows.Controls.TextBlock]::new()
$btnToggleDevice = [Windows.Controls.Button]::new()
$btnInstallUpdate = [Windows.Controls.Button]::new()
$btnReopenPanel = [Windows.Controls.Button]::new()
$servicesCards = [Windows.Controls.StackPanel]::new()
$applicationsSection = [Windows.Controls.GroupBox]::new()
try {
    # The real panel loads its UI helper before starting an action. Warm that
    # parent-only language reader before varying TEMP beyond the ANSI code page;
    # the fresh child must use its selected language without compiling anything.
    . (Join-Path $repo 'tools/package/gesher-ui.ps1')
    # gesher-app.exe (device status, desktop-entry helper) records its arguments
    # and answers status from status.txt, as the stopped device does when absent; compiled
    # before TEMP leaves the ANSI code page, then copied next to the fixture.
    $appExe = Join-Path $scratchRoot ('panel-actions-app-' + [guid]::NewGuid().ToString('N') + '.exe')
    Add-Type -OutputAssembly $appExe -OutputType ConsoleApplication -TypeDefinition @"
using System; using System.IO; using System.Text;
public static class GesherPanelActionAppFixture {
    public static int Main(string[] args) {
        var parts = new StringBuilder();
        foreach (var arg in args) {
            if (parts.Length > 0) parts.Append(',');
            parts.Append('"').Append(arg.Replace("\\", "\\\\").Replace("\"", "\\\"")).Append('"');
        }
        var directory = Path.GetDirectoryName(typeof(GesherPanelActionAppFixture).Assembly.Location);
        File.AppendAllText(Path.Combine(directory, "calls.log"), "{\"Parts\":[" + parts + "]}" + Environment.NewLine, new UTF8Encoding(false));
        var status = Path.Combine(directory, "status.txt");
        if (args.Length == 1 && args[0] == "status") Console.WriteLine(File.Exists(status) ? File.ReadAllText(status).Trim() : "stopped");
        return 0;
    }
}
"@
    Copy-Item -LiteralPath $appExe -Destination (Join-Path $here 'gesher-app.exe')
    $env:TEMP = $here; $env:TMP = $here
    Copy-Item -LiteralPath (Join-Path $repo 'tools/package/ui-messages.json') -Destination $here
    $ui = [IO.File]::ReadAllText((Join-Path $repo 'tools/package/gesher-ui.ps1'))
    # Declared HTTP boundary: real staging-file writes and command parameter
    # binding are retained, without downloading or installing anything.
    $ui += @'

function Invoke-WebRequest {
    [CmdletBinding()]
    param([string] $Uri, [string] $OutFile, [switch] $UseBasicParsing, [int] $TimeoutSec)
    $cfg = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'fixture.json') -Raw | ConvertFrom-Json
    $call = [PSCustomObject]@{ Parts = @('download', $Uri); Output = $OutFile; Timeout = $TimeoutSec }
    Add-Content -LiteralPath (Join-Path $PSScriptRoot 'calls.log') -Value ($call | ConvertTo-Json -Compress) -Encoding UTF8
    [IO.File]::WriteAllText($OutFile, 'partial')
    if ($cfg.DownloadFails) { throw 'fixture download failed' }
    [IO.File]::WriteAllText($OutFile, 'complete fixture download')
}
'@
    [IO.File]::WriteAllText((Join-Path $here 'gesher-ui.ps1'), $ui, [Text.UTF8Encoding]::new($true))
    . (Join-Path $here 'gesher-ui.ps1')
    $script:GesherUiLanguage = 'en'
    $app = @'
param([Parameter(ValueFromRemainingArguments=$true)][string[]] $Parts)
. (Join-Path $PSScriptRoot 'gesher-ui.ps1')
$cfg = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'fixture.json') -Raw | ConvertFrom-Json
$call = [PSCustomObject]@{ Parts = @($Parts); Process = $PID; Thread = [Threading.Thread]::CurrentThread.ManagedThreadId; Carrier = $env:GESHER_LAUNCH_ERROR_FILE; UiLanguage = $script:GesherUiLanguage; AndroidLocales = $env:GESHER_LOCALES; PanelLanguage = $env:GESHER_PANEL_UI_LANGUAGE }
# Wait-ActionCall reads calls.log while this helper runs. Add-Content opens it
# without sharing it for reading and fails during such a read; AppendAllText shares
# it, as the compiled gesher-app.exe fixture does.
[IO.File]::AppendAllText((Join-Path $PSScriptRoot 'calls.log'), ($call | ConvertTo-Json -Compress) + [Environment]::NewLine, [Text.UTF8Encoding]::new($false))
Write-Output 'discarded helper output'
Write-Host 'discarded helper information'
if ($cfg.NativeLogs) { & $env:ComSpec /d /c 'echo successful native diagnostic 1>&2' }
if ($cfg.ExitHost) { [Environment]::Exit(29) }
if ($Parts[0] -eq 'sync-shortcuts') { exit $cfg.SyncExit }
if ($Parts[0] -eq 'list' -and $cfg.Listed) {
    # Android still lists the package for its first ListedCalls lists.
    $lists = @(Get-Content -LiteralPath (Join-Path $PSScriptRoot 'calls.log') -Encoding UTF8 | Where-Object { $_ -like '*"Parts":`["list"`]*' }).Count
    if ($lists -le $cfg.ListedCalls) { Write-Output "package`t$($cfg.Listed)`t1" }
}
if ($cfg.Hang -and $Parts[0] -in 'start', 'install', 'uninstall') {
    # A stuck operation with a process of its own, as gesher-app.exe is to the host.
    $child = Start-Process -FilePath $env:ComSpec -ArgumentList '/d', '/c', 'ping -n 300 127.0.0.1 >NUL' -WindowStyle Hidden -PassThru
    # Recorded while Wait-ActionCall reads: a lost record would leave the child running
    # (cmd and ping, in $here) after this helper failed, outside any stop.
    [IO.File]::AppendAllText((Join-Path $PSScriptRoot 'calls.log'), ([PSCustomObject]@{ Parts = @('hang'); Process = $PID; Child = $child.Id } | ConvertTo-Json -Compress) + [Environment]::NewLine, [Text.UTF8Encoding]::new($false))
    $child.WaitForExit()
    exit 0
}
if ($cfg.LargeOutput) {
    $bytes = [byte[]]::new(8192)
    $stdout = [Console]::OpenStandardOutput(); $stderr = [Console]::OpenStandardError()
    try { for ($i = 0; $i -lt 4096; $i++) { $stdout.Write($bytes,0,$bytes.Length); $stderr.Write($bytes,0,$bytes.Length) } }
    finally { $stdout.Dispose(); $stderr.Dispose() }
}
if ($cfg.Delay) { Start-Sleep -Milliseconds $cfg.Delay }
if ($Parts[0] -eq 'install' -and [IO.Path]::GetFileName($Parts[1]).StartsWith('fail')) {
    [IO.File]::WriteAllText($env:GESHER_LAUNCH_ERROR_FILE, 'different signing key', [Text.UTF8Encoding]::new($false))
    exit 23
}
if ($Parts[0] -eq 'install' -and [IO.Path]::GetFileName($Parts[1]).StartsWith('throw')) { throw 'fixture helper exception' }
exit $cfg.Exit
'@
    [IO.File]::WriteAllText((Join-Path $here 'gesher-app.ps1'), $app, [Text.UTF8Encoding]::new($true))
    $microg = @'
param([switch] $AutoDownload, [switch] $Disable)
$cfg = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'fixture.json') -Raw | ConvertFrom-Json
Add-Content -LiteralPath (Join-Path $PSScriptRoot 'calls.log') -Value ([PSCustomObject]@{ Parts = @('microg', [string]$AutoDownload, [string]$Disable) } | ConvertTo-Json -Compress) -Encoding UTF8
Invoke-WebRequest -Uri 'fixture://microg' -OutFile (Join-Path $PSScriptRoot 'microg.download') -UseBasicParsing
exit $cfg.MicrogExit
'@
    [IO.File]::WriteAllText((Join-Path $here 'gesher-app-microg.ps1'), $microg, [Text.UTF8Encoding]::new($true))

    Reset-Action
    $script:Fixture.Delay = 450; Save-ActionFixture
    $watch = [Diagnostics.Stopwatch]::StartNew()
    Assert-Action (Start-PanelAction 'Device' @{ Command = 'start' }) 'First action was rejected'
    $watch.Stop()
    $worker = $script:ActionState.Worker
    Assert-Action ($worker -and -not $worker.Handle.IsCompleted) 'Start waited for the blocking helper'
    Assert-Action ($script:IsBusy -and -not $btnToggleDevice.IsEnabled -and -not $servicesCards.IsEnabled -and
        -not $applicationsSection.IsEnabled -and -not $window.AllowDrop -and -not $btnInstallUpdate.IsEnabled) 'Mutation controls remained enabled'
    Assert-Action (-not (Start-PanelAction 'Device' @{ Command = 'shutdown' })) 'Concurrent mutation was admitted'
    Assert-Action (-not (Test-PanelActionClose)) 'Close abandoned an active mutation'
    Assert-Action ($statusMessage.Text -eq (Get-GesherText 'cp_action_finish')) 'Deferred close did not explain itself'
    Drain-Action
    Assert-Action ($script:PumpTicks -ge 3) 'WPF dispatcher did not keep ticking during helper execution'
    Assert-Action ($worker.Disposed -and -not $script:ActionState.Worker -and -not $script:IsBusy) 'Completed worker was retained or busy state stuck'
    Assert-Action ($btnToggleDevice.IsEnabled -and $servicesCards.IsEnabled -and $applicationsSection.IsEnabled -and $window.AllowDrop) 'Controls did not recover after completion'
    Assert-Action ($script:Refreshes -eq 1 -and $script:Messages.Count -eq 0) "Successful action did not complete once (refreshes=$script:Refreshes errors=$($script:Messages | ConvertTo-Json -Compress))"
    Complete-PanelAction
    Assert-Action ($script:Refreshes -eq 1) 'Completion executed twice'
    $calls = Read-ActionCalls
    Assert-Action ($calls.Count -eq 1 -and $calls[0].Parts[0] -eq 'start' -and $calls[0].Process -ne $PID) 'Device command did not run in its isolated host, or overlapping action ran'
    Write-Host "Panel async measurement: start_ms=$($watch.ElapsedMilliseconds) dispatcher_ticks=$script:PumpTicks helper_delay_ms=450"

    $wide = [IntPtr]::Size -eq 8
    $layouts = @(
        @{ Type = [Gesher.PanelActionSecurity]; Size = $(if ($wide) { 24 } else { 12 }); Offsets = @{ Descriptor = $(if ($wide) { 8 } else { 4 }); Inherit = $(if ($wide) { 16 } else { 8 }) } },
        @{ Type = [Gesher.PanelActionStartup]; Size = $(if ($wide) { 104 } else { 68 }); Offsets = @{ ReservedBytes = $(if ($wide) { 72 } else { 52 }); Input = $(if ($wide) { 80 } else { 56 }); Error = $(if ($wide) { 96 } else { 64 }) } },
        @{ Type = [Gesher.PanelActionExtendedStartup]; Size = $(if ($wide) { 112 } else { 72 }); Offsets = @{ Attributes = $(if ($wide) { 104 } else { 68 }) } },
        @{ Type = [Gesher.PanelActionProcessInfo]; Size = $(if ($wide) { 24 } else { 16 }); Offsets = @{ Thread = [IntPtr]::Size; ProcessId = $(if ($wide) { 16 } else { 8 }); ThreadId = $(if ($wide) { 20 } else { 12 }) } }
    )
    foreach ($layout in $layouts) {
        $valid = [Runtime.InteropServices.Marshal]::SizeOf([type]$layout.Type) -eq $layout.Size
        foreach ($field in $layout.Offsets.Keys) {
            $valid = $valid -and [Runtime.InteropServices.Marshal]::OffsetOf([type]$layout.Type, $field).ToInt32() -eq $layout.Offsets[$field]
        }
        Assert-Action $valid "Native structure layout does not match Win32: $($layout.Type.FullName)"
    }
    $valid = $true
    foreach ($name in 'CreateFileW','InitializeProcThreadAttributeList','UpdateProcThreadAttribute','DeleteProcThreadAttributeList','CreateProcessW',
            'WaitForSingleObject','WaitForMultipleObjects','GetExitCodeProcess','CreateJobObjectW','AssignProcessToJobObject','TerminateJobObject',
            'TerminateProcess','ResumeThread','CloseHandle') {
        $method = [Gesher.PanelActionNative].GetMethod($name)
        $native = [Gesher.PanelActionNative].GetMethod(('Native' + $name), [Reflection.BindingFlags]'NonPublic,Static')
        $attribute = $native.GetCustomAttributes([Runtime.InteropServices.DllImportAttribute], $false)[0]
        $valid = $valid -and $attribute.SetLastError -and $attribute.CharSet -eq [Runtime.InteropServices.CharSet]::Unicode -and
            $attribute.CallingConvention -eq [Runtime.InteropServices.CallingConvention]::Winapi -and $attribute.EntryPoint -ceq $name -and
            $method.ReturnType -eq $native.ReturnType -and $method.GetCustomAttributes([Runtime.InteropServices.DllImportAttribute], $false).Count -eq 0
    }
    Assert-Action $valid 'Emitted native imports lost Unicode, Winapi calling convention or last-error preservation'
    $errorField = [Gesher.PanelActionNative].GetField('LastError')
    Assert-Action ($errorField.IsStatic -and $errorField.FieldType -eq [int] -and $errorField.GetCustomAttributes([ThreadStaticAttribute], $false).Count -eq 1) 'Saved native error is not isolated per native thread'
    $probeRunspace = [Management.Automation.Runspaces.RunspaceFactory]::CreateRunspace()
    $probe = [PowerShell]::Create()
    try {
        $probeRunspace.ThreadOptions = [Management.Automation.Runspaces.PSThreadOptions]::ReuseThread
        $probeRunspace.Open(); $probe.Runspace = $probeRunspace
        [Gesher.PanelActionNative]::LastError = 12345
        $null = $probe.AddScript(@'
$initial = [Gesher.PanelActionNative]::LastError
$code = [uint32]0
$ok = [Gesher.PanelActionNative]::GetExitCodeProcess([IntPtr]::Zero, [ref]$code)
[PSCustomObject]@{ Initial = $initial; Ok = $ok; Error = [Gesher.PanelActionNative]::LastError; Thread = [Threading.Thread]::CurrentThread.ManagedThreadId }
'@)
        $result = @($probe.Invoke())
        Assert-Action ($result.Count -eq 1 -and $result[0].Initial -eq 0 -and -not $result[0].Ok -and $result[0].Error -eq 6 -and
            $result[0].Thread -ne $script:UiThread -and [Gesher.PanelActionNative]::LastError -eq 12345) 'Native error wrapper lost ERROR_INVALID_HANDLE or overwrote another thread error'
    } finally { $probe.Dispose(); $probeRunspace.Dispose() }

    foreach ($language in 'he', 'en') {
        Reset-Action
        $env:GESHER_LOCALES = 'fr-FR,en-US'
        $script:GesherUiLanguage = $language
        [void](Start-PanelAction 'Device' @{ Command = 'start' }); Drain-Action
        $calls = Read-ActionCalls
        Assert-Action ($script:Messages.Count -eq 0 -and $calls[0].UiLanguage -eq $language -and $calls[0].PanelLanguage -eq $language) 'Child did not reuse the chosen display language without compiling'
        Assert-Action ($calls[0].AndroidLocales -ceq 'fr-FR,en-US' -and $env:GESHER_LOCALES -ceq 'fr-FR,en-US') 'Display-language reuse changed Android application locales'
        Assert-Action ([Environment]::GetEnvironmentVariable('GESHER_PANEL_UI_LANGUAGE','Process') -ceq $savedEnvironment['GESHER_PANEL_UI_LANGUAGE']) 'Child display-language override leaked into parent environment'
    }
    foreach ($language in 'he', 'en') {
        $script:GesherUiLanguage = $language
        foreach ($command in 'start', 'shutdown') {
            Reset-Action
            $script:Fixture.Exit = 15; Save-ActionFixture
            [void](Start-PanelAction 'Device' @{ Command = $command }); Drain-Action
            $calls = Read-ActionCalls
            $expected = Get-GesherText 'cp_action_failed' @(15)
            if ($command -eq 'start') { $expected += "`n`n" + (Get-GesherText 'cp_start_drive_help') }
            Assert-Action ($script:Messages.Count -eq 1 -and $script:Messages[0].Message -ceq $expected) 'Drive failure lost its localized recovery guidance or changed an unrelated operation'
            Assert-Action ($calls.Count -eq 1 -and $calls[0].Parts.Count -eq 1 -and $calls[0].Parts[0] -eq $command) 'Drive failure guessed a drive or retried a mutation'
        }
        Reset-Action
        $script:Fixture.Exit = 5; Save-ActionFixture
        [void](Start-PanelAction 'Device' @{ Command = 'start' }); Drain-Action
        Assert-Action ($script:Messages.Count -eq 1 -and $script:Messages[0].Message -ceq (Get-GesherText 'cp_action_failed' @(5))) 'An unrelated startup failure received drive advice'
        Reset-Action
        $script:Fixture.Exit = 1060; Save-ActionFixture
        [void](Start-PanelAction 'Device' @{ Command = 'start' }); Drain-Action
        Assert-Action ($script:Messages.Count -eq 1 -and $script:Messages[0].Message -ceq
            ((Get-GesherText 'cp_action_failed' @(1060)) + "`n`n" + (Get-GesherText 'cp_protected_runtime_missing'))) 'A missing protected runtime lost its setup guidance'
    }
    $script:GesherUiLanguage = 'en'

    Reset-Action
    $literal = Join-Path $here "שלום [x] '{1};`$data.apk"
    $outer = Join-Path $here 'outer-error.txt'
    [IO.File]::WriteAllText($outer, 'keep caller reason')
    $env:GESHER_LAUNCH_ERROR_FILE = $outer
    Assert-Action (Start-PanelAction 'Install' @{ Files = @((Join-Path $here 'fail1.apk'), $literal, (Join-Path $here 'throw2.apk'), (Join-Path $here 'fail3.apk')) }) 'Batch install did not start'
    Drain-Action
    $calls = Read-ActionCalls
    Assert-Action ($calls.Count -eq 4 -and $calls[1].Parts[1] -ceq $literal) 'Batch stopped early or interpreted a literal path'
    Assert-Action ($script:Messages.Count -eq 1 -and $script:Messages[0].Message.Contains('fail1.apk') -and
        $script:Messages[0].Message.Contains('fail3.apk') -and $script:Messages[0].Message.Contains('different signing key') -and
        $script:Messages[0].Message.Contains('fixture helper exception')) 'Batch error reasons were lost'
    Assert-Action ($script:Messages[0].Thread -eq $script:UiThread) 'Worker displayed an error off the dispatcher'
    Assert-Action ($env:GESHER_LAUNCH_ERROR_FILE -ceq $outer -and [IO.File]::ReadAllText($outer) -ceq 'keep caller reason') 'Worker changed the parent install diagnostic carrier'
    foreach ($call in $calls) { Assert-Action (-not (Test-Path -LiteralPath $call.Carrier)) 'Temporary install diagnostic was retained' }

    Reset-Action
    $script:Fixture.LargeOutput = $true; Save-ActionFixture
    [void](Start-PanelAction 'Device' @{ Command = 'start' }); Drain-Action
    Assert-Action ($script:Messages.Count -eq 0) 'Native stderr or large discarded output turned a successful helper into failure'
    Assert-Action (@(Get-ChildItem -LiteralPath $here -Directory -Filter 'gesher-panel-action-*').Count -eq 0) 'Owned host request/result staging was retained'

    Reset-Action
    $script:Fixture.ExitHost = $true; Save-ActionFixture
    [void](Start-PanelAction 'Device' @{ Command = 'start' }); Drain-Action
    Assert-Action ($script:Messages.Count -eq 1 -and $script:Messages[0].Message.Contains('29')) 'An exited helper host was acknowledged without a result'
    Assert-Action (-not $script:IsBusy -and -not $script:ActionState.Worker) 'Exited host retained the action guard'
    Assert-Action (@(Get-ChildItem -LiteralPath $here -Directory -Filter 'gesher-panel-action-*').Count -eq 0) 'Exited host retained its owned staging files'

    Reset-Action
    $savedHere = $here
    try {
        # CreateProcess must clean the explicitly inherited NUL handles and
        # staging files when the native process cannot even be started.
        $here = Join-Path $here 'missing-working-directory'
        Assert-Action (Start-PanelAction 'Device' @{ Command = 'start' }) 'Failed-start fixture was not admitted'
        $worker = $script:ActionState.Worker
    } finally { $here = $savedHere }
    Drain-Action
    Assert-Action ($script:Messages.Count -eq 1 -and $worker.Disposed -and -not $script:IsBusy -and
        -not $script:ActionState.Worker -and (Read-ActionCalls).Count -eq 0) 'Native process-start failure retained ownership or ran a helper'
    Assert-Action (@(Get-ChildItem -LiteralPath $here -Directory -Filter 'gesher-panel-action-*').Count -eq 0) 'Failed process start retained its owned staging files'

    # Observe only the NUL handles owned by the production failure path. The
    # previous process-wide HandleCount equality also counted asynchronous CLR,
    # runspace and WPF activity (CI observed +5 handles on Windows Server 2025).
    # Keep every native call and the production try/finally intact; add acquisition
    # observations and forward the two releases to the real CloseHandle API.
    $censusSource = $nativeActionSource.Replace('function Invoke-PanelActionNative(', 'function Invoke-CensusNativeStart(')
    foreach ($variable in 'inputHandle', 'outputHandle') {
        $guard = 'if(-not (Valid $' + $variable + ')) { Throw-NativeFailure }'
        $release = '[Gesher.PanelActionNative]::CloseHandle($' + $variable + ')'
        Assert-Action ($censusSource.Contains($guard) -and $censusSource.Contains($release)) "Native census lost its production boundary: $variable"
        $censusSource = $censusSource.Replace($guard, $guard + '; Register-CensusHandle $' + $variable)
        $censusSource = $censusSource.Replace($release, '(Close-CensusHandle $' + $variable + ')')
    }
    function Register-CensusHandle([IntPtr] $handle) {
        Assert-Action ($script:CensusHandles.Add($handle)) 'Native acquisition reused an unreleased owned handle'
        $script:CensusOpened++
    }
    function Close-CensusHandle([IntPtr] $handle) {
        $closed = [Gesher.PanelActionNative]::CloseHandle($handle)
        if ($closed) {
            Assert-Action ($script:CensusHandles.Remove($handle)) 'Native release did not match an owned handle'
            $script:CensusClosed++
        }
        return $closed
    }
    function Measure-NativeFailures([string] $source, [int] $attempts) {
        . ([scriptblock]::Create($source))
        $script:CensusHandles = [Collections.Generic.HashSet[IntPtr]]::new()
        $script:CensusOpened = 0; $script:CensusClosed = 0
        $failures = 0
        try {
            for ($attempt = 0; $attempt -lt $attempts; $attempt++) {
                try { [void](Invoke-CensusNativeStart (Join-Path $here 'missing.exe') 'unused.ps1' $here) }
                catch {
                    $failure = $_.Exception.GetBaseException()
                    if ($failure -isnot [ComponentModel.Win32Exception] -or $failure.NativeErrorCode -ne 2) { throw }
                    $failures++
                }
            }
            [PSCustomObject]@{
                Failures = $failures; Opened = $script:CensusOpened
                Closed = $script:CensusClosed; Retained = $script:CensusHandles.Count
            }
        } finally {
            # Negative controls deliberately omit a production release. Clean up
            # the real retained handles even if an assertion or native call fails.
            foreach ($handle in $script:CensusHandles) {
                $closed = [Gesher.PanelActionNative]::CloseHandle($handle)
                Assert-Action $closed 'Could not clean up a retained census handle'
            }
        }
    }
    function Test-NativeHandleBalance($census, [int] $attempts) {
        $census.Failures -eq $attempts -and $census.Opened -eq 2 * $attempts -and
            $census.Closed -eq $census.Opened -and $census.Retained -eq 0
    }
    $census = Measure-NativeFailures $censusSource 32
    Write-Host "Panel failed-start owned handles: opened=$($census.Opened) closed=$($census.Closed) retained=$($census.Retained) attempts=32"
    Assert-Action (Test-NativeHandleBalance $census 32) 'Native failed-start attempts did not release every owned NUL handle after ERROR_FILE_NOT_FOUND'

    # Prove that the same measurement rejects omission of either production
    # release, including a single leaked handle, rather than widening a tolerance.
    foreach ($variable in 'inputHandle', 'outputHandle') {
        $mutant = $censusSource.Replace('(Close-CensusHandle $' + $variable + ')', '$true')
        $negative = Measure-NativeFailures $mutant 1
        Write-Host "Panel handle negative control: omitted=$variable opened=$($negative.Opened) closed=$($negative.Closed) retained=$($negative.Retained)"
        Assert-Action ($negative.Failures -eq 1 -and $negative.Opened -eq 2 -and $negative.Closed -eq 1 -and
            $negative.Retained -eq 1 -and -not (Test-NativeHandleBalance $negative 1)) 'Native census did not reject one omitted production CloseHandle'
    }

    foreach ($enable in $true, $false) {
        Reset-Action
        Assert-Action (Start-PanelAction 'Microg' @{ Enable = $enable }) 'microG action did not start'
        Drain-Action
        $calls = Read-ActionCalls
        Assert-Action (($calls | ForEach-Object { $_.Parts[0] }) -join ',' -eq 'shutdown,microg,download,start') 'microG mutation order changed'
        Assert-Action ($calls[1].Parts[1] -eq [string]$enable -and $calls[1].Parts[2] -eq [string](-not $enable)) 'microG switches changed'
        Assert-Action ($calls[2].Timeout -eq 120) 'Nested helper transport wait remained unbounded'
    }
    Reset-Action
    $script:Fixture.MicrogExit = 7; Save-ActionFixture
    [void](Start-PanelAction 'Microg' @{ Enable = $true }); Drain-Action
    Assert-Action ((Read-ActionCalls).Count -eq 3 -and $script:Messages[0].Message.Contains('7')) 'Failed microG staging silently restarted the device'

    Reset-Action
    $script:Fixture.Exit = 9; Save-ActionFixture
    [void](Start-PanelAction 'Uninstall' @{ Package = 'fixture.package'; Label = 'Literal {1} label' }); Drain-Action
    Assert-Action ($script:Messages[0].Message -ceq (Get-GesherText 'cp_uninstall_failed' @('Literal {1} label'))) 'Uninstall failure lost its literal label'

    $store = Join-Path $here 'AuroraStore-4.8.5.apk'
    [IO.File]::WriteAllText((Join-Path $here 'AuroraStore-4.8.4.apk'), 'previous release')
    foreach ($fail in $true, $false) {
        Reset-Action
        $script:Fixture.DownloadFails = $fail; Save-ActionFixture
        [void](Start-PanelAction 'Store' @{}); Drain-Action
        $calls = Read-ActionCalls
        Assert-Action ($calls[0].Parts[0] -eq 'download' -and $calls[0].Timeout -eq 120) 'Store download was not bounded'
        Assert-Action ($calls[0].Parts[1] -ceq 'https://auroraoss.com/downloads/AuroraStore/Release/AuroraStore-4.8.5.apk') 'Store download used the wrong release'
        Assert-Action (-not (Test-Path -LiteralPath $calls[0].Output)) 'Partial download was retained'
        if ($fail) {
            Assert-Action ($calls.Count -eq 1 -and -not (Test-Path -LiteralPath $store) -and $script:Messages.Count -eq 1) 'Failed download was published or installed'
        } else {
            Assert-Action ($calls.Count -eq 2 -and [IO.File]::ReadAllText($store) -eq 'complete fixture download') 'Completed store download was not published then installed'
            Assert-Action ($calls[1].Parts[0] -eq 'install' -and $calls[1].Parts[1] -eq $store) 'Store install used the wrong cached APK'
        }
    }
    Reset-Action
    [void](Start-PanelAction 'Store' @{}); Drain-Action
    Assert-Action ((Read-ActionCalls).Count -eq 1) 'Existing store cache was needlessly downloaded again'

    # Stopping: the host and the processes it started end, nothing is reported as a
    # failure, and the dashboard is refreshed to show what is left.
    $script:PublicShellRoot = Join-Path $here 'public-shell'
    $receipt = Join-Path $script:PublicShellRoot '.packages-synced-v1'
    [void][IO.Directory]::CreateDirectory($script:PublicShellRoot)
    Reset-Action
    $script:Fixture.Hang = $true; Save-ActionFixture
    Assert-Action (Start-PanelAction 'Device' @{ Command = 'start' } 'Starting fixture') 'Stoppable action did not start'
    Wait-ActionCall 2
    $hang = (Read-ActionCalls)[1]
    Assert-Action (-not (Test-PanelActionClose)) 'A running action allowed the window to close'
    $watch = [Diagnostics.Stopwatch]::StartNew()
    Assert-Action (Request-PanelActionStop) 'A running action could not be stopped'
    Assert-Action ($statusMessage.Text -eq (Get-GesherText 'cp_action_stopping')) 'Stopping was not shown'
    Drain-Action
    $watch.Stop()
    Assert-Action ((Test-ProcessGone $hang.Process) -and (Test-ProcessGone $hang.Child)) 'Stopping left the helper host or its child process running'
    Assert-Action ($script:Messages.Count -eq 0 -and $script:Refreshes -eq 1 -and -not $script:IsBusy -and -not $script:ActionState.Worker) 'A stopped action was reported as a failure or kept the guard'
    Assert-Action ($statusMessage.Text -eq (Get-GesherText 'cp_action_stopped')) 'The stop was not reported'
    Assert-Action ((Read-ActionCalls).Count -eq 2) 'A stopped device command ran a reconciliation'
    Assert-Action (@(Get-ChildItem -LiteralPath $here -Directory -Filter 'gesher-panel-action-*').Count -eq 0) 'A stopped host retained its owned staging files'
    Assert-Action (-not (Request-PanelActionStop)) 'An idle panel reported a stop'
    Write-Host "Panel stop measurement: stop_ms=$($watch.ElapsedMilliseconds)"

    # A stopped install retires the desktop receipt (Android may still commit the
    # package), so the next device start synchronizes every package. A running
    # device is reconciled now too; a stopped one is never started for it.
    foreach ($case in @{ Ready = $false; SyncExit = 0 }, @{ Ready = $true; SyncExit = 0 }, @{ Ready = $true; SyncExit = 5 }) {
        Reset-Action
        $script:PanelStopSettleMs = 500
        [IO.File]::WriteAllText($receipt, 'fixture receipt')
        if ($case.Ready) { [IO.File]::WriteAllText((Join-Path $here 'status.txt'), 'ready') }
        $script:Fixture.Hang = $true; $script:Fixture.SyncExit = $case.SyncExit; Save-ActionFixture
        [void](Start-PanelAction 'Install' @{ Files = @((Join-Path $here 'stopped.apk')) })
        Wait-ActionCall 2
        $hang = (Read-ActionCalls)[1]
        [void](Request-PanelActionStop); Drain-Action
        $calls = Read-ActionCalls
        Assert-Action ((Test-ProcessGone $hang.Process) -and (Test-ProcessGone $hang.Child)) 'A stopped install left its processes running'
        Assert-Action ($calls.Count -ge 3 -and $calls[2].Parts.Count -eq 1 -and $calls[2].Parts[0] -eq 'status') 'A stopped install did not read the device state first'
        if ($case.Ready) {
            # Synchronized now and once more after Android had time to finish; a failed
            # synchronization is not retried within the same stop.
            $expected = if ($case.SyncExit) { 4 } else { 6 }
            Assert-Action ($calls.Count -eq $expected -and $calls[3].Parts[0] -eq 'sync-shortcuts' -and $calls[3].Process -ne $hang.Process) 'A stopped install did not reconcile a running device in a new host'
            if (-not $case.SyncExit) {
                Assert-Action ($calls[4].Parts[0] -eq 'status' -and $calls[5].Parts[0] -eq 'sync-shortcuts') 'A stopped install did not synchronize again after Android settled'
            }
        } else {
            Assert-Action ($calls.Count -eq 3) 'Reconciling a stopped install started the stopped device'
        }
        Assert-Action ($script:Messages.Count -eq 0 -and $statusMessage.Text -eq (Get-GesherText 'cp_action_stopped')) 'A stopped install reported a failure'
        Assert-Action (-not (Test-Path -LiteralPath $receipt)) 'A stopped install kept the desktop receipt'
    }

    # A stopped uninstall removes the desktop entry once the device no longer
    # lists the package (Android may finish removing it shortly after the stop),
    # keeps it while the package stays installed, and never starts a stopped device.
    # Settle bounds the fixture's waiting within Drain-Action's deadline.
    foreach ($case in @{ Ready = $false; ListedCalls = 0; Lists = 0; Removed = $false; Settle = 1000 },
            @{ Ready = $true; ListedCalls = 0; Lists = 1; Removed = $true; Settle = 1000 },
            @{ Ready = $true; ListedCalls = 1; Lists = 2; Removed = $true; Settle = 8000 },
            @{ Ready = $true; ListedCalls = 1000; Lists = -1; Removed = $false; Settle = 2000 }) {
        Reset-Action
        $script:PanelStopSettleMs = $case.Settle
        [IO.File]::WriteAllText($receipt, 'fixture receipt')
        if ($case.Ready) { [IO.File]::WriteAllText((Join-Path $here 'status.txt'), 'ready') }
        $script:Fixture.Hang = $true; $script:Fixture.Listed = 'fixture.package'; $script:Fixture.ListedCalls = $case.ListedCalls; Save-ActionFixture
        [void](Start-PanelAction 'Uninstall' @{ Package = 'fixture.package'; Label = 'Fixture' })
        Wait-ActionCall 2
        [void](Request-PanelActionStop); Drain-Action
        $calls = Read-ActionCalls
        $lists = @($calls | Where-Object { $_.Parts[0] -eq 'list' }).Count
        $removes = @($calls | Where-Object { $_.Parts[0] -eq 'public-shell-helper' })
        Assert-Action ($calls.Count -ge 3 -and $calls[2].Parts.Count -eq 1 -and $calls[2].Parts[0] -eq 'status') 'A stopped uninstall did not read the device state first'
        if ($case.Lists -ge 0) {
            Assert-Action ($lists -eq $case.Lists) "A stopped uninstall read the device list $lists times, not $($case.Lists)"
        } else {
            Assert-Action ($lists -ge 1) 'A stopped uninstall did not check the device list'
        }
        Assert-Action (@($calls | Select-Object -Skip 2 | Where-Object { $_.Parts[0] -notin 'status', 'list', 'public-shell-helper' }).Count -eq 0 -and
            ($lists -eq 0 -or $calls[3].Parts[0] -eq 'list')) 'A stopped uninstall listed without reading the device state first'
        if ($case.Removed) {
            $remove = @($removes[0].Parts)
            Assert-Action ($removes.Count -eq 1 -and $calls[-1] -eq $removes[0] -and $remove.Count -eq 4 -and $remove[0] -ceq 'public-shell-helper' -and
                $remove[1] -ceq 'remove' -and $remove[2] -ceq 'fixture.package' -and $remove[3] -ceq $script:PublicShellRoot) 'A stopped uninstall kept the desktop entry of a removed application'
        } else {
            Assert-Action ($removes.Count -eq 0) 'A stopped uninstall removed the desktop entry of an installed application'
        }
        Assert-Action (Test-Path -LiteralPath $receipt) 'A stopped uninstall retired the desktop receipt'
        Assert-Action ($script:Messages.Count -eq 0) 'A stopped uninstall reported a failure'
    }

    # Closing while an action runs asks first; declining keeps the action and the window.
    $realWindow = $window
    $window = [PSCustomObject]@{ AllowDrop = $true; Closes = 0 }
    $window | Add-Member -MemberType ScriptMethod -Name Close -Value { $this.Closes++ }
    try {
        Reset-Action
        $script:Fixture.Hang = $true; Save-ActionFixture
        [void](Start-PanelAction 'Device' @{ Command = 'start' } 'Starting fixture')
        Wait-ActionCall 2
        $script:ConfirmAnswer = $false
        Confirm-PanelActionStop
        Complete-PanelActionClose
        Assert-Action ($script:Confirmations -eq 1 -and $script:ConfirmDetail -ceq 'Starting fixture' -and $script:ConfirmCancelDefault -and $script:ActionState.Worker -and -not $script:ActionState.Worker.Handle.IsCompleted -and
            $window.Closes -eq 0 -and $statusMessage.Text -eq 'Starting fixture') 'Declining the close question stopped the action or closed the window'
        $script:ConfirmAnswer = $true
        Confirm-PanelActionStop
        Complete-PanelActionClose
        Assert-Action ($window.Closes -eq 0) 'The window closed before its action stopped'
        Confirm-PanelActionStop
        Assert-Action ($script:Confirmations -eq 2) 'A pending stop asked again'
        Drain-Action
        Complete-PanelActionClose
        Assert-Action ($window.Closes -eq 1 -and -not $script:ActionState.CloseRequested) 'The window did not close once its action stopped'
        Complete-PanelActionClose
        Assert-Action ($window.Closes -eq 1) 'The window was closed twice'
    } finally { $window = $realWindow }
    Remove-Variable -Name PublicShellRoot, PanelStopSettleMs -Scope Script

    Reset-Action
    $script:FailRefresh = $true
    [void](Start-PanelAction 'Device' @{ Command = 'start' })
    $failed = $false
    try { Drain-Action } catch { $failed = $_.Exception.Message.Contains('fixture refresh failed') }
    Assert-Action ($failed -and -not $script:IsBusy -and -not $script:ActionState.Completing -and -not $script:ActionState.Worker) 'Refresh failure retained the mutation guard or worker'

    Reset-Action
    $script:UpdateState.Phase = 'Confirming'
    Assert-Action (-not (Start-PanelAction 'Device' @{ Command = 'start' })) 'Dashboard mutation overlapped setup confirmation'
    $script:UpdateState.Phase = 'Installing'
    Assert-Action (-not (Start-PanelAction 'Device' @{ Command = 'start' })) 'Dashboard mutation overlapped setup installation'
    $script:UpdateState.Phase = 'Idle'; $script:ActionState.Closed = $true
    Assert-Action (-not (Start-PanelAction 'Device' @{ Command = 'start' })) 'Closed panel started a worker'
    Assert-Action (Test-PanelActionClose) 'Idle panel could not close'
    "PASS: control panel asynchronous action contracts ($script:Checks checks)"
    $passed = $true
} finally {
    if ($script:ActionState.Worker) {
        # A failed fixture may still own a helper, possibly a hanging one: stop
        # it through the production stop, then drain it before disposing.
        $script:FailRefresh = $false
        [void](Request-PanelActionStop)
        Drain-Action
    }
    $window.Close()
    foreach ($name in $savedEnvironment.Keys) { [Environment]::SetEnvironmentVariable($name, $savedEnvironment[$name], 'Process') }
    $full = [IO.Path]::GetFullPath($here)
    if (-not $full.StartsWith($scratchRoot, [StringComparison]::OrdinalIgnoreCase)) { throw 'Unexpected fixture cleanup path' }
    # Processes a stop ended may still be releasing their working directory ($here):
    # retry for a finite time. After a failed check, a directory still in use is only
    # reported, so the check's own error is the one that propagates.
    $cleanupDeadline = [DateTime]::UtcNow.AddSeconds(10)
    while (Test-Path -LiteralPath $full) {
        try { Remove-Item -LiteralPath $full -Recurse -Force -ErrorAction Stop }
        catch {
            if ([DateTime]::UtcNow -lt $cleanupDeadline) { Start-Sleep -Milliseconds 200; continue }
            if ($passed) { throw }
            Write-Warning "Could not remove the action fixture after a failed check: $($_.Exception.Message)"
            break
        }
    }
    if ($appExe -and (Test-Path -LiteralPath $appExe)) { Remove-Item -LiteralPath $appExe -Force }
}
