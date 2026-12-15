# Copyright (C) 2026 The Gesher Authors
# SPDX-License-Identifier: Apache-2.0
# This check uses the signed UI fixture and the installed desktop's live system server.
param(
    [Parameter(Mandatory)][string] $RuntimeDirectory,
    [Parameter(Mandatory)][string] $EvidenceDirectory,
    [string] $ProfileDirectory = (Join-Path $env:LOCALAPPDATA Gesher)
)
$ErrorActionPreference = 'Stop'
$package = 'com.gesher.uiapp'
$command = Join-Path $RuntimeDirectory gesher-app.cmd
$packagePattern = [regex]::Escape($package)
$null = New-Item -ItemType Directory -Force $EvidenceDirectory

Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
public static class GesherInstalledIsolation {
    [StructLayout(LayoutKind.Sequential)] struct Luid { public uint low; public int high; }
    [StructLayout(LayoutKind.Sequential)] struct Privileges { public uint count; public Luid luid; public uint attributes; }
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool LookupPrivilegeValue(string system, string name, out Luid luid);
    [DllImport("advapi32.dll", SetLastError = true)] static extern bool AdjustTokenPrivileges(IntPtr token, bool disable, ref Privileges state, uint size, out Privileges previous, out uint returned);
    // This elevated test host is the observer, not an ordinary desktop client.
    // Preserve and restore its exact previous privilege state around each query.
    sealed class DebugObservation : IDisposable {
        IntPtr token;
        Privileges previous;
        public DebugObservation() {
            if (!OpenProcessToken(GetCurrentProcess(), 0x28, out token)) throw new Win32Exception();
            try {
                Luid luid;
                if (!LookupPrivilegeValue(null, "SeDebugPrivilege", out luid)) throw new Win32Exception();
                var enabled = new Privileges { count = 1, luid = luid, attributes = 2 };
                uint returned;
                if (!AdjustTokenPrivileges(token, false, ref enabled, (uint)Marshal.SizeOf(typeof(Privileges)), out previous, out returned)) throw new Win32Exception();
                int error = Marshal.GetLastWin32Error();
                if (error != 0) throw new Win32Exception(error, "Enable debug privilege for elevated test observation");
            } catch { CloseHandle(token); token = IntPtr.Zero; throw; }
        }
        public void Dispose() {
            if (token == IntPtr.Zero) return;
            try {
                Privileges ignored; uint returned;
                if (previous.count != 0) {
                    if (!AdjustTokenPrivileges(token, false, ref previous, (uint)Marshal.SizeOf(typeof(Privileges)), out ignored, out returned)) throw new Win32Exception();
                    int error = Marshal.GetLastWin32Error();
                    if (error != 0) throw new Win32Exception(error, "Restore elevated test observer privilege");
                }
            } finally { CloseHandle(token); token = IntPtr.Zero; }
        }
    }
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenProcess(int access, bool inherit, int pid);
    [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll", SetLastError = true)] static extern uint WaitForSingleObject(IntPtr handle, int timeout);
    [DllImport("advapi32.dll", SetLastError = true)] static extern bool OpenProcessToken(IntPtr process, int access, out IntPtr token);
    [DllImport("advapi32.dll", SetLastError = true)] static extern bool GetTokenInformation(IntPtr token, int kind, out int value, int size, out int written);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindow(string kind, string title);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr window, out int pid);
    [DllImport("user32.dll")] static extern IntPtr GetDlgItem(IntPtr window, int id);
    [DllImport("user32.dll", EntryPoint = "SendMessageW")] public static extern IntPtr Send(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);
    [DllImport("user32.dll", EntryPoint = "SendMessageW", CharSet = CharSet.Unicode, ExactSpelling = true)] static extern IntPtr ReadText(IntPtr window, uint message, IntPtr capacity, StringBuilder text);
    [DllImport("user32.dll", SetLastError = true)] public static extern bool PostMessage(IntPtr window, int message, IntPtr wParam, IntPtr lParam);
    public static string Warning(IntPtr dialog) {
        var text = new StringBuilder(1024);
        ReadText(GetDlgItem(dialog, 65535), 0x000d, new IntPtr(text.Capacity), text);
        return text.ToString();
    }
    public static IntPtr Retain(int pid) {
        IntPtr process = IntPtr.Zero;
        try {
            using (var observation = new DebugObservation()) {
                process = OpenProcess(0x101000, false, pid); // PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE
                if (process == IntPtr.Zero) throw new Win32Exception();
            }
            return process;
        } catch { if (process != IntPtr.Zero) CloseHandle(process); throw; }
    }
    public static bool Exited(IntPtr process, int timeout) {
        uint state = WaitForSingleObject(process, timeout);
        if (state == 0xffffffff) throw new Win32Exception();
        return state == 0;
    }
    public static bool IsAppContainer(IntPtr process) {
        using (var observation = new DebugObservation()) {
            IntPtr token;
            if (!OpenProcessToken(process, 8, out token)) throw new Win32Exception();
            try {
                int value, written;
                if (!GetTokenInformation(token, 29, out value, 4, out written)) throw new Win32Exception();
                if (written != 4) throw new InvalidOperationException("Invalid AppContainer token information.");
                return value != 0;
            } finally { CloseHandle(token); }
        }
    }
}
'@

function Start-InstalledCommand([string] $Label, [string] $Arguments) {
    $log = [IO.Path]::GetFullPath((Join-Path $EvidenceDirectory "$Label.log"))
    $line = "/d /s /c `"`"$command`" $Arguments > `"$log`" 2>&1`""
    $start = [Diagnostics.ProcessStartInfo]::new('cmd.exe', $line)
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    @{ Process = [Diagnostics.Process]::Start($start); Log = $log }
}

# The service keeps only its last failed stage. Preserve it with this command's
# log before a later command (such as the cleanup) can overwrite it.
function Save-IsolationStage($Run) {
    try {
        $source = Join-Path (Get-GesherPrivateRealmForTest '') 'logs\protected-startup.log'
        if (-not (Test-Path -LiteralPath $source)) { return }
        $target = [IO.Path]::ChangeExtension($Run.Log, '.protected-startup.log')
        Copy-Item -LiteralPath $source -Destination $target -Force
        Write-Host "$([IO.Path]::GetFileName($Run.Log)): $((Get-Content -Raw -LiteralPath $target).Trim())"
        Save-IsolationChain $Run (Split-Path -Parent (Split-Path -Parent $source))
    } catch { Write-Host "Could not preserve the isolation stage: $_" }
}

# The migration opens every component from the drive root, impersonating the
# private runtime user. Record each component's owner and DACL (with its
# inheritance flags) while the app's data directories still exist.
function Save-IsolationChain($Run, [string] $Realm) {
    $lines = foreach ($relative in "data\data\$package", "data\user_de\0\$package") {
        $path = Join-Path $Realm $relative
        $parts = $path.Split('\', [StringSplitOptions]::RemoveEmptyEntries)
        $current = $parts[0] + '\'
        "== $relative"
        for ($i = 0; $i -lt $parts.Count; ++$i) {
            if ($i) { $current = Join-Path $current $parts[$i] }
            try {
                $acl = Get-Acl -LiteralPath $current
                "$current`t$($acl.GetSecurityDescriptorSddlForm('Owner, Access'))"
            } catch { "$current`tunreadable: $($_.Exception.Message)" }
        }
    }
    $target = [IO.Path]::ChangeExtension($Run.Log, '.acl-chain.log')
    $lines | Set-Content -LiteralPath $target
    $lines | ForEach-Object { Write-Host $_ }
}

function Wait-Command($Run, [string] $Mode) {
    if (-not $Run.Process.WaitForExit(60000)) { throw "Timed out waiting for $($Run.Log)" }
    $text = Get-Content -Raw $Run.Log
    $expectedExit = if ($Mode -eq 'cancelled') { 1223 } else { 0 }
    if ($Run.Process.ExitCode -ne $expectedExit -or $text -notmatch "(?m)^app-isolation`t$packagePattern`t$Mode\r?$") {
        Save-IsolationStage $Run
        throw "Isolation command did not return $Mode. See $($Run.Log)"
    }
}

function Get-CurrentIsolationFrame([string] $Text, [string] $PreviousSequence) {
    $started = [regex]::Matches($Text, "app process for $($packagePattern): pid (\d+), start seq (\d+)") | Select-Object -Last 1
    if ($null -eq $started -or -not $started.Success -or $started.Groups[2].Value -eq $PreviousSequence) { return $null }
    # A previous process's frame stays in this installation's append-only log.
    # Only frames after this process's own startup marker belong to this launch.
    $frame = [regex]::Matches($Text.Substring($started.Index), 'first frame drawn \(\d+ presented\), \w+, hwnd 0x([0-9a-f]+)') | Select-Object -Last 1
    if ($null -eq $frame -or -not $frame.Success) { return $null }
    @{ ProcessId = [int]$started.Groups[1].Value; Window = [IntPtr][Convert]::ToInt64($frame.Groups[1].Value, 16) }
}

function Start-AppAndCheckToken([string] $Label, [bool] $Contained) {
    $appLog = Get-GesherPrivateAppLogForTest $package $ProfileDirectory
    $before = [regex]::Matches("$(Get-Content -Raw -LiteralPath $appLog -ErrorAction SilentlyContinue)",
        "app process for $($packagePattern): pid (\d+), start seq (\d+)") | Select-Object -Last 1
    $previousSequence = if ($null -ne $before -and $before.Success) { $before.Groups[2].Value } else { '' }
    $run = Start-InstalledCommand $Label "launch $package --hidden-window"
    $until = [DateTime]::UtcNow.AddSeconds(60)
    while ([DateTime]::UtcNow -lt $until -and -not $run.Process.HasExited) {
        $current = Get-CurrentIsolationFrame "$(Get-Content -Raw -LiteralPath $appLog -ErrorAction SilentlyContinue)" $previousSequence
        if ($null -ne $current) {
            $run.Window = $current.Window
            $owner = 0
            $null = [GesherInstalledIsolation]::GetWindowThreadProcessId($run.Window, [ref]$owner)
            if ($owner -ne $current.ProcessId) { throw "Unexpected window owner. See $($run.Log)" }
            $run.App = [GesherInstalledIsolation]::Retain($owner)
            try {
                if ([GesherInstalledIsolation]::IsAppContainer($run.App) -ne $Contained) {
                    throw "The live app window did not have the expected Windows token. See $($run.Log)"
                }
            } catch {
                $null = [GesherInstalledIsolation]::CloseHandle($run.App)
                throw
            }
            return $run
        }
        Start-Sleep -Milliseconds 100
    }
    throw "The isolated test app did not present a frame. See $($run.Log)"
}

function Choose-Override([string] $Label, [int] $Button, [string] $Result) {
    $run = Start-InstalledCommand $Label "app-isolation $package unisolated"
    $until = [DateTime]::UtcNow.AddSeconds(40)
    $dialog = [IntPtr]::Zero
    try {
        while ([DateTime]::UtcNow -lt $until -and -not $run.Process.HasExited) {
            $dialog = [GesherInstalledIsolation]::FindWindow('#32770', 'Gesher app isolation')
            if ($dialog -ne [IntPtr]::Zero -and [GesherInstalledIsolation]::IsWindowVisible($dialog)) {
                $owner = 0
                $null = [GesherInstalledIsolation]::GetWindowThreadProcessId($dialog, [ref]$owner)
                $ancestor = $owner
                for ($depth = 0; $depth -lt 8 -and $ancestor -ne $run.Process.Id -and $ancestor; ++$depth) {
                    $ancestor = (Get-CimInstance Win32_Process -Filter "ProcessId=$ancestor").ParentProcessId
                }
                if ($ancestor -ne $run.Process.Id) { throw 'The warning does not belong to this launch command.' }
                $defaultId = [GesherInstalledIsolation]::Send($dialog, 0x400, [IntPtr]::Zero, [IntPtr]::Zero).ToInt64() -band 0xffff
                $text = [GesherInstalledIsolation]::Warning($dialog)
                if ($defaultId -ne 7 -or $text -notmatch $packagePattern -or
                    -not $text.Contains("this Windows user's files")) {
                    throw 'The warning omitted the Windows access or package, or Cancel was not the default.'
                }
                if (-not [GesherInstalledIsolation]::PostMessage($dialog, 0x0111, [IntPtr]$Button, [IntPtr]::Zero)) {
                    throw 'Could not activate the verified warning button.'
                }
                $dialog = [IntPtr]::Zero
                if ($Result -eq 'cancelled') {
                    if (-not $run.Process.WaitForExit(60000) -or $run.Process.ExitCode -ne 1223) { throw 'Cancelling the warning did not cancel the command.' }
                } else { Wait-Command $run $Result }
                return
            }
            Start-Sleep -Milliseconds 100
        }
        throw "The native isolation warning did not appear. See $($run.Log)"
    } finally {
        if ($dialog -ne [IntPtr]::Zero -and $ancestor -eq $run.Process.Id) {
            $null = [GesherInstalledIsolation]::PostMessage($dialog, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
        }
    }
}

. $PSScriptRoot/InstalledPrivateDeviceHelpers.ps1
$state = Get-Content -Raw $device
if ($state -notmatch '(?m)^protected_binder=true\r?$' -or $state -notmatch '(?m)^system_server=(\d+)\r?$') {
    throw 'The desktop device did not start on the isolated route.'
}
$serverId = [int]$Matches[1]
$initial = $null
$overridden = $null
$restored = $null
$cleared = $null
$needsRestore = $false
try {
    Wait-Command (Start-InstalledCommand initial-status "app-isolation $package") isolated
    $initial = Start-AppAndCheckToken initial-launch $true
    Choose-Override cancel-warning 7 cancelled
    Wait-Command (Start-InstalledCommand cancelled-status "app-isolation $package") isolated
    if ([GesherInstalledIsolation]::Exited($initial.App, 0)) { throw 'Cancelling the warning stopped the running app.' }
    $needsRestore = $true
    Choose-Override accept-warning 6 unisolated
    if (-not [GesherInstalledIsolation]::Exited($initial.App, 30000)) { throw 'The prior isolated process was not retired.' }
    $overridden = Start-AppAndCheckToken approved-launch $false
    Wait-Command (Start-InstalledCommand restore-policy "app-isolation $package isolated") isolated
    $needsRestore = $false
    if (-not [GesherInstalledIsolation]::Exited($overridden.App, 30000)) { throw 'The prior unisolated process was not retired.' }
    $restored = Start-AppAndCheckToken restored-launch $true
    # clear-data replaces both roots of this installation. A pre-refresh
    # published-ID check would reject them and prevent admission on next boot.
    $clear = Start-InstalledCommand clear-after-transition "clear-data $package"
    try {
        if (-not $clear.Process.WaitForExit(60000) -or $clear.Process.ExitCode -ne 0) {
            Save-IsolationStage $clear
            throw "Could not clear the restored installation. See $($clear.Log)"
        }
    } finally { $clear.Process.Dispose() }
    if (-not [GesherInstalledIsolation]::Exited($restored.App, 30000)) { throw 'Clear left the restored app running.' }
    $cleared = Start-AppAndCheckToken cleared-launch $true
    'PASS  installer: isolated app token, native warning cancel and accept, explicit override, and restored AppContainer token'
} finally {
    foreach ($run in @($initial, $overridden, $restored, $cleared)) {
        if ($run -and -not $run.Process.HasExited) {
            if (-not [GesherInstalledIsolation]::Exited($run.App, 0)) {
                $null = [GesherInstalledIsolation]::PostMessage($run.Window, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
            }
            if (-not $run.Process.WaitForExit(30000)) { $run.Process.Kill() }
        }
        if ($run) { $null = [GesherInstalledIsolation]::CloseHandle($run.App); $run.Process.Dispose() }
    }
    if ($needsRestore) {
        Wait-Command (Start-InstalledCommand cleanup-policy "app-isolation $package isolated") isolated
    }
}
