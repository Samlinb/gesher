# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Setup supplies this observer independently of the previously installed
# launcher. State records select exact generations; they never authorize a kill.
param(
    [Parameter(Mandatory = $true)][string] $ProfileDirectory,
    [Parameter(Mandatory = $true)][string] $LauncherPath
)
$ErrorActionPreference = 'Stop'
$retained = [Collections.Generic.List[object]]::new()
$result = 1
try {
    $ProfileDirectory = [IO.Path]::GetFullPath($ProfileDirectory)
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
public sealed class GesherStandaloneProcess : IDisposable {
    [DllImport("kernel32.dll", SetLastError=true)] static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
    [DllImport("kernel32.dll", SetLastError=true)] static extern bool GetProcessTimes(IntPtr process, out long birth, out long exit, out long kernel, out long user);
    [DllImport("kernel32.dll", SetLastError=true)] static extern uint WaitForSingleObject(IntPtr process, uint timeout);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    IntPtr handle;
    public uint Pid { get; private set; }
    public long Birth { get; private set; }
    public static GesherStandaloneProcess Retain(uint pid, long expectedBirth) {
        if (pid == 0 || expectedBirth <= 0) throw new ArgumentException("Missing standalone process identity");
        IntPtr process = OpenProcess(0x101000, false, pid); // QUERY_LIMITED_INFORMATION | SYNCHRONIZE only
        int error = Marshal.GetLastWin32Error();
        if (process == IntPtr.Zero) {
            if (error == 87) return null; // This PID is definitely absent.
            throw new Win32Exception(error, "Open recorded standalone process " + pid);
        }
        var result = new GesherStandaloneProcess { handle=process, Pid=pid, Birth=expectedBirth };
        try {
            long birth, exit, kernel, user;
            if (!GetProcessTimes(process, out birth, out exit, out kernel, out user))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Read standalone process birth " + pid);
            if (birth != expectedBirth || result.Wait(0)) { result.Dispose(); return null; }
            return result;
        } catch { result.Dispose(); throw; }
    }
    public bool Wait(uint milliseconds) {
        if (handle == IntPtr.Zero) throw new ObjectDisposedException("GesherStandaloneProcess");
        uint status = WaitForSingleObject(handle, milliseconds);
        if (status == 0) return true;
        if (status == 258) return false;
        throw new Win32Exception(Marshal.GetLastWin32Error(), "Wait recorded standalone process " + Pid);
    }
    public void Dispose() { if (handle != IntPtr.Zero) CloseHandle(handle); handle=IntPtr.Zero; }
}
'@
    foreach ($name in 'gesher-cohost-owner', 'gesher-device') {
        $path = Join-Path $ProfileDirectory "data/system/$name"
        try {
            $lines = [IO.File]::ReadAllLines($path)
        } catch [IO.FileNotFoundException] { continue }
          catch [IO.DirectoryNotFoundException] { continue }
        $state = @{}
        foreach ($line in $lines) {
            if ($line -match '^(system_server|servicemanager|binderd)(\.start)?=(.*)$') {
                $key = $Matches[1] + $Matches[2]
                $value = $Matches[3]
                if ($state.ContainsKey($key) -or $value -notmatch '^[1-9][0-9]*$') {
                    throw "Malformed standalone process identity $key in $path"
                }
                $state[$key] = $value
            }
        }
        foreach ($role in 'system_server', 'servicemanager', 'binderd') {
            if (-not $state.ContainsKey($role) -or -not $state.ContainsKey("$role.start")) {
                throw "Missing standalone process identity $role in $path"
            }
            $process = [GesherStandaloneProcess]::Retain([uint32]$state[$role], [long]$state["$role.start"])
            if ($process) { $retained.Add($process) }
        }
    }
    $live = @($retained | Where-Object { -not $_.Wait(0) })
    if ($live.Count -eq 0) {
        Write-Output 'standalone retirement: no live recorded process generations'
    } else {
        if (-not (Test-Path -LiteralPath $LauncherPath -PathType Leaf) -or
            [IO.Path]::GetExtension($LauncherPath) -ine '.cmd') {
            throw "The installed standalone launcher is unavailable: $LauncherPath"
        }
        # The native launcher and this observer must select the same profile.
        $env:GESHER_PROFILE = $ProfileDirectory
        $previousErrorAction = $ErrorActionPreference
        $global:LASTEXITCODE = $null
        try {
            # Windows PowerShell 5.1 turns redirected native stderr into error
            # records. The command's actual exit status decides acceptance.
            $ErrorActionPreference = 'Continue'
            & $LauncherPath shutdown-standalone
            $commandCode = $LASTEXITCODE
        } finally { $ErrorActionPreference = $previousErrorAction }
        if ($null -eq $commandCode) { throw 'The installed standalone shutdown command did not start' }
        if ($commandCode -ne 0) {
            $result = [int]$commandCode
            throw "The installed standalone shutdown command refused retirement (exit $commandCode)"
        }
        # Keep every original handle across the command. Deleted records, a
        # reused PID, or an unqueryable process cannot manufacture completion.
        $clock = [Diagnostics.Stopwatch]::StartNew()
        foreach ($process in $retained) {
            $remaining = [Math]::Max(0, 30000 - $clock.ElapsedMilliseconds)
            if (-not $process.Wait([uint32]$remaining)) {
                throw "Standalone process $($process.Pid), birth $($process.Birth), did not exit within 30 seconds"
            }
            Write-Output "standalone retirement: confirmed exit pid=$($process.Pid) birth=$($process.Birth)"
        }
    }
    # Stale records are deliberately retained; a later launch owns their repair.
    $result = 0
} catch {
    Write-Error ("Standalone retirement failed: " + $_.Exception.Message) -ErrorAction Continue
} finally {
    foreach ($process in $retained) { $process.Dispose() }
}
exit $result
