// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Elevated CI-only observation. Retain the exact process object across shutdown
// or read its environment; never grant desktop access or terminate one here.
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

public sealed class PortableRuntimeProcess : IDisposable {
    [StructLayout(LayoutKind.Sequential)] struct Luid { public uint Low; public int High; }
    [StructLayout(LayoutKind.Sequential)] struct Privilege { public uint Count; public Luid Id; public uint Attributes; }
    [StructLayout(LayoutKind.Sequential)] struct BasicInformation { public IntPtr ExitStatus, Peb, Affinity, Priority, Pid, Parent; }
    [DllImport("kernel32.dll", SetLastError=true)] static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentThread();
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll", SetLastError=true)] static extern bool GetProcessTimes(IntPtr process, out long birth, out long exit, out long kernel, out long user);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool QueryFullProcessImageNameW(IntPtr process, uint flags, StringBuilder image, ref uint size);
    [DllImport("kernel32.dll", SetLastError=true)] static extern uint WaitForSingleObject(IntPtr process, uint timeout);
    [DllImport("ntdll.dll")] static extern int NtQueryInformationProcess(IntPtr process, int kind, ref BasicInformation info, int size, out int length);
    [DllImport("kernel32.dll", SetLastError=true)] static extern bool ReadProcessMemory(IntPtr process, IntPtr address, byte[] buffer, IntPtr size, out IntPtr read);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenThreadToken(IntPtr thread, uint access, bool self, out IntPtr token);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool DuplicateTokenEx(IntPtr token, uint access, IntPtr attributes, int level, int type, out IntPtr duplicate);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool LookupPrivilegeValueW(string system, string name, out Luid value);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool AdjustTokenPrivileges(IntPtr token, bool disable, ref Privilege privileges, uint size, IntPtr previous, IntPtr returned);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool SetThreadToken(IntPtr thread, IntPtr token);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool RevertToSelf();
    IntPtr handle;
    public long Birth { get; private set; }
    public string Image { get; private set; }
    static void Require(bool success, string operation) {
        if (!success) throw new Win32Exception(Marshal.GetLastWin32Error(), operation);
    }
    static IntPtr Open(uint pid, uint access) {
        IntPtr process = OpenProcess(access, false, pid);
        int error = Marshal.GetLastWin32Error();
        if (process != IntPtr.Zero || error != 5) {
            if (process == IntPtr.Zero && error != 87) throw new Win32Exception(error, "Open observed process");
            return process; // ERROR_INVALID_PARAMETER: the PID has already retired.
        }
        // The production DACL is SYSTEM-only. A privileged test can observe it
        // through its own debug privilege, enabled only on a disposable thread
        // token for this one read-only OpenProcess, never on the process token.
        IntPtr existing, token = IntPtr.Zero, query = IntPtr.Zero;
        if (OpenThreadToken(GetCurrentThread(), 8, true, out existing)) {
            CloseHandle(existing);
            throw new InvalidOperationException("Process observation requires an unimpersonated fixture thread");
        }
        Require(Marshal.GetLastWin32Error() == 1008, "Inspect fixture thread token");
        bool bound = false;
        try {
            Require(OpenProcessToken(GetCurrentProcess(), 0xA, out token), "Open fixture token");
            Require(DuplicateTokenEx(token, 0x2C, IntPtr.Zero, 2, 2, out query), "Duplicate observation token");
            Privilege privilege = new Privilege { Count = 1, Attributes = 2 };
            Require(LookupPrivilegeValueW(null, "SeDebugPrivilege", out privilege.Id), "Find observation privilege");
            Require(AdjustTokenPrivileges(query, false, ref privilege, 0, IntPtr.Zero, IntPtr.Zero), "Enable observation privilege");
            Require(Marshal.GetLastWin32Error() == 0, "Observation privilege is not assigned");
            Require(SetThreadToken(IntPtr.Zero, query), "Bind observation token"); bound = true;
            process = OpenProcess(access, false, pid); error = Marshal.GetLastWin32Error();
        } finally {
            if (bound && !RevertToSelf()) Environment.FailFast("Cannot restore fixture observation identity");
            if (query != IntPtr.Zero) CloseHandle(query);
            if (token != IntPtr.Zero) CloseHandle(token);
        }
        if (process == IntPtr.Zero && error != 87) throw new Win32Exception(error, "Open protected observed process");
        return process;
    }
    public static PortableRuntimeProcess Retain(uint pid, long expectedBirth) {
        if (pid == 0 || expectedBirth <= 0) throw new ArgumentException("Missing portable process identity");
        // Liveness observation never needs access to the process's memory.
        var result = new PortableRuntimeProcess { handle = Open(pid, 0x101000) }; // QUERY_LIMITED_INFORMATION | SYNCHRONIZE
        if (result.handle == IntPtr.Zero) return null;
        try {
            long birth, exit, kernel, user;
            Require(GetProcessTimes(result.handle, out birth, out exit, out kernel, out user), "Read retained process birth");
            if (birth != expectedBirth || result.HasExited) { result.Dispose(); return null; }
            result.Birth = birth;
            var image = new StringBuilder(32768); uint size = (uint)image.Capacity;
            Require(QueryFullProcessImageNameW(result.handle, 0, image, ref size), "Read retained process image");
            result.Image = image.ToString();
            return result;
        } catch { result.Dispose(); throw; }
    }
    public bool HasExited {
        get {
            if (handle == IntPtr.Zero) throw new ObjectDisposedException("PortableRuntimeProcess");
            uint state = WaitForSingleObject(handle, 0);
            if (state != 0 && state != 258) throw new Win32Exception(Marshal.GetLastWin32Error(), "Wait retained portable process");
            return state == 0;
        }
    }
    static long Read64(IntPtr process, long address) {
        var bytes = new byte[8]; IntPtr read;
        Require(ReadProcessMemory(process, (IntPtr)address, bytes, (IntPtr)8, out read), "Read process environment pointer");
        if (read.ToInt64() != bytes.Length) throw new InvalidOperationException("Incomplete process environment pointer");
        return BitConverter.ToInt64(bytes, 0);
    }
    // The actual x64 PEB -> RTL_USER_PROCESS_PARAMETERS environment. Open's
    // temporary debug token has already been discarded before these reads.
    public static string[] ReadEnvironment(uint pid) {
        if (pid == 0 || IntPtr.Size != 8) throw new ArgumentException("An x64 process identity is required");
        IntPtr process = Open(pid, 0x0410); // PROCESS_QUERY_INFORMATION | PROCESS_VM_READ only
        if (process == IntPtr.Zero) throw new Win32Exception(87, "Environment observation process has retired");
        try {
            var info = new BasicInformation(); int length;
            int status = NtQueryInformationProcess(process, 0, ref info, Marshal.SizeOf(info), out length);
            if (status != 0) throw new InvalidOperationException("NtQueryInformationProcess 0x" + status.ToString("x8"));
            long parameters = Read64(process, info.Peb.ToInt64() + 0x20);
            long environment = Read64(process, parameters + 0x80);
            long size = Read64(process, parameters + 0x3F0);
            if (size <= 0 || size > (1 << 24) || (size & 1) != 0)
                throw new InvalidOperationException("Invalid process environment size " + size);
            var block = new byte[(int)size]; IntPtr read;
            Require(ReadProcessMemory(process, (IntPtr)environment, block, (IntPtr)size, out read), "Read process environment block");
            if (read.ToInt64() != size) throw new InvalidOperationException("Incomplete process environment block");
            return Encoding.Unicode.GetString(block).Split(new[] { '\0' }, StringSplitOptions.RemoveEmptyEntries);
        } finally { CloseHandle(process); }
    }
    public void Dispose() { if (handle != IntPtr.Zero) CloseHandle(handle); handle = IntPtr.Zero; }
}
