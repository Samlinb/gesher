# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([string] $DesktopSid)
# Explicit administrator recovery for the single Explorer "Continue" grant.
# Android startup keeps rejecting unexpected protected-root permissions.
function Initialize-GesherPermissionRepair {
    if ('GesherPermissionRepair' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using System.Security.Principal;
using System.Text;
using Microsoft.Win32.SafeHandles;

public static class GesherPermissionRepair {
    const uint ReadAttributes = 0x80, ReadControl = 0x20000, MaximumAllowed = 0x02000000;
    const uint DirectoryFlags = 0x02000000 | 0x00200000, ShareReadWrite = 3;
    const uint OwnerInformation = 1, DaclInformation = 4;
    const int FullControl = 0x1f01ff, Traverse = 0x1000a0;
    const string Container = "Gesher Protected Android";
    [StructLayout(LayoutKind.Sequential)] struct FileInformation {
        public uint Attributes; public System.Runtime.InteropServices.ComTypes.FILETIME Created, Accessed, Written;
        public uint Volume, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
    }
    [StructLayout(LayoutKind.Sequential)] struct UnicodeString {
        public ushort Length, MaximumLength; public IntPtr Buffer;
    }
    [StructLayout(LayoutKind.Sequential)] struct ObjectAttributes {
        public uint Length; public IntPtr RootDirectory, ObjectName; public uint Attributes;
        public IntPtr SecurityDescriptor, SecurityQualityOfService;
    }
    [StructLayout(LayoutKind.Sequential)] struct IoStatusBlock {
        public IntPtr Status; public UIntPtr Information;
    }
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern SafeFileHandle CreateFile(string path, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("ntdll.dll")]
    static extern int NtCreateFile(out IntPtr file, uint access, ref ObjectAttributes attributes,
        out IoStatusBlock status, IntPtr allocationSize, uint fileAttributes, uint share,
        uint disposition, uint options, IntPtr ea, uint eaLength);
    [DllImport("ntdll.dll")] static extern uint RtlNtStatusToDosError(int status);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle file, out FileInformation information);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode)] static extern uint GetDriveType(string root);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr value);
    [DllImport("advapi32.dll", SetLastError=true)]
    static extern uint GetSecurityInfo(SafeFileHandle file, uint type, uint information, out IntPtr owner, out IntPtr group, out IntPtr dacl, out IntPtr sacl, out IntPtr descriptor);
    [DllImport("advapi32.dll", SetLastError=true)]
    static extern uint GetSecurityDescriptorLength(IntPtr descriptor);
    [DllImport("ntdll.dll")]
    static extern int NtSetSecurityObject(SafeFileHandle file, uint information, byte[] descriptor);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool ConvertStringSecurityDescriptorToSecurityDescriptor(string text, uint revision, out IntPtr descriptor, out uint size);

    static void Check(bool success, string operation) {
        if (!success) throw new Win32Exception(Marshal.GetLastWin32Error(), operation);
    }
    static SafeFileHandle Pin(string path, bool writable) {
        var handle = CreateFile(path, writable ? MaximumAllowed : ReadAttributes | ReadControl,
            ShareReadWrite, IntPtr.Zero, 3, DirectoryFlags, IntPtr.Zero);
        if (handle.IsInvalid) { handle.Dispose(); throw new Win32Exception(Marshal.GetLastWin32Error(), "Cannot pin " + path); }
        try {
            FileInformation info; Check(GetFileInformationByHandle(handle, out info), "Inspect " + path);
            if ((info.Attributes & 0x10) == 0 || (info.Attributes & 0x400) != 0)
                throw new InvalidOperationException("Not a real directory: " + path);
            return handle;
        } catch { handle.Dispose(); throw; }
    }
    static RawSecurityDescriptor Read(SafeFileHandle handle) {
        IntPtr owner, group, dacl, sacl, descriptor;
        uint error = GetSecurityInfo(handle, 1, OwnerInformation | DaclInformation,
            out owner, out group, out dacl, out sacl, out descriptor);
        if (error != 0) throw new Win32Exception((int)error, "Read pinned root security");
        try {
            int length = checked((int)GetSecurityDescriptorLength(descriptor));
            if (length <= 0 || length > 65536) throw new InvalidOperationException("Unbounded security descriptor");
            byte[] bytes = new byte[length]; Marshal.Copy(descriptor, bytes, 0, length);
            return new RawSecurityDescriptor(bytes, 0);
        } finally { LocalFree(descriptor); }
    }
    static byte[] Bytes(GenericAcl acl) {
        byte[] bytes = new byte[acl.BinaryLength]; acl.GetBinaryForm(bytes, 0); return bytes;
    }
    static bool Equal(byte[] first, byte[] second) {
        if (first.Length != second.Length) return false;
        for (int i=0; i<first.Length; i++) if (first[i] != second[i]) return false;
        return true;
    }
    static bool PackageSid(string sid) {
        string[] fields = sid.Split('-');
        return fields.Length == 11 && fields[0] == "S" && fields[1] == "1" && fields[2] == "15" && fields[3] == "2";
    }
    static RawAcl ValidatedAcl(RawSecurityDescriptor original, string desktop, string runtime) {
        if (original.Owner == null || original.Owner.Value != "S-1-5-18" ||
            original.DiscretionaryAcl == null || (original.ControlFlags & ControlFlags.DiscretionaryAclProtected) == 0)
            throw new InvalidOperationException("Expected a SYSTEM-owned protected DACL; no repair performed");
        bool system = false, administrators = false; int removed = 0;
        var result = new RawAcl(original.DiscretionaryAcl.Revision, original.DiscretionaryAcl.Count);
        foreach (GenericAce item in original.DiscretionaryAcl) {
            var ace = item as CommonAce;
            if (ace == null || ace.IsCallback || ace.AceQualifier != AceQualifier.AccessAllowed)
                throw new InvalidOperationException("Unsupported ACE; no repair performed");
            string sid = ace.SecurityIdentifier.Value;
            if (sid == desktop) {
                if (ace.AceFlags != (AceFlags.ObjectInherit | AceFlags.ContainerInherit) || ace.AccessMask != FullControl || ++removed != 1)
                    throw new InvalidOperationException("Desktop grant differs from Explorer Continue; no repair performed");
                continue;
            }
            if (sid == "S-1-5-18" || sid == "S-1-5-32-544") {
                if (ace.AccessMask != FullControl || ace.AceFlags != (AceFlags.ObjectInherit | AceFlags.ContainerInherit))
                    throw new InvalidOperationException("Unexpected administrator/system grant; no repair performed");
                if (sid == "S-1-5-18") system = true; else administrators = true;
            } else if (sid == runtime || PackageSid(sid)) {
                if (ace.AccessMask != Traverse || ace.AceFlags != AceFlags.None)
                    throw new InvalidOperationException("Unexpected runtime/package grant; no repair performed");
            } else if (sid == "S-1-3-4") {
                if (ace.AccessMask != ReadControl || ace.AceFlags != AceFlags.None)
                    throw new InvalidOperationException("Unexpected OWNER RIGHTS grant; no repair performed");
            } else throw new InvalidOperationException("Unrecognized trustee " + sid + "; no repair performed");
            result.InsertAce(result.Count, item.Copy());
        }
        if (!system || !administrators || removed != 1)
            throw new InvalidOperationException("Expected exactly one Explorer grant and full SYSTEM/Administrators grants; no repair performed");
        return result;
    }
    sealed class HeldBackup : IDisposable {
        public string Path; public FileStream Stream;
        public void Dispose() { Stream.Dispose(); }
    }
    static SafeFileHandle CreateBackupFile(SafeFileHandle root, string leaf, IntPtr descriptor) {
        if (Marshal.SizeOf(typeof(UnicodeString)) != (IntPtr.Size == 8 ? 16 : 8) ||
            Marshal.SizeOf(typeof(ObjectAttributes)) != (IntPtr.Size == 8 ? 48 : 24) ||
            Marshal.SizeOf(typeof(IoStatusBlock)) != 2*IntPtr.Size)
            throw new PlatformNotSupportedException("Native file-creation ABI differs from Windows");
        if (String.IsNullOrEmpty(leaf) || leaf.IndexOfAny(new char[]{'\\', '/', ':', '\0'}) >= 0 || leaf == "." || leaf == "..")
            throw new ArgumentException("Backup name must be a single leaf");
        IntPtr text = Marshal.StringToHGlobalUni(leaf), name = IntPtr.Zero;
        bool held = false;
        try {
            var unicode = new UnicodeString { Length=checked((ushort)(leaf.Length*2)), MaximumLength=checked((ushort)(leaf.Length*2+2)), Buffer=text };
            name = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(UnicodeString)));
            Marshal.StructureToPtr(unicode, name, false);
            root.DangerousAddRef(ref held);
            var attributes = new ObjectAttributes { Length=(uint)Marshal.SizeOf(typeof(ObjectAttributes)),
                RootDirectory=root.DangerousGetHandle(), ObjectName=name,
                Attributes=0x40 | 0x1000, SecurityDescriptor=descriptor }; // OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE
            IntPtr raw; IoStatusBlock status;
            // FILE_CREATE cannot replace an existing object. Resolution starts at
            // the pinned directory object, not its mutable DOS path. Any reparse
            // encountered during that relative native lookup is refused; no DOS
            // path is resolved if a writer changes the root after Pin().
            int error = NtCreateFile(out raw, 0x120116, ref attributes, out status, IntPtr.Zero,
                0x80, 1, 2, 0x20 | 0x40 | 0x00200000, IntPtr.Zero, 0);
            var file = new SafeFileHandle(raw, true);
            if (error < 0 || file.IsInvalid) {
                file.Dispose();
                throw new Win32Exception(error < 0 ? (int)RtlNtStatusToDosError(error) : 6, "Create root-relative ACL backup");
            }
            return file;
        } finally {
            if (held) root.DangerousRelease();
            if (name != IntPtr.Zero) Marshal.FreeHGlobal(name);
            Marshal.FreeHGlobal(text);
        }
    }
    static HeldBackup Backup(SafeFileHandle root, string path, string desktop, RawSecurityDescriptor original) {
        // Only the single random leaf is resolved against the pinned root handle.
        // The DOS path is retained for reporting only. The restricted backup is
        // held without delete sharing across mutation and security readback.
        string leaf = ".gesher-root-dacl-" + Guid.NewGuid().ToString("N") + ".txt";
        string destination = Path.Combine(path, leaf);
        IntPtr descriptor; uint size;
        Check(ConvertStringSecurityDescriptorToSecurityDescriptor("D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;RC;;;OW)", 1, out descriptor, out size), "Create backup security");
        try {
            var file = CreateBackupFile(root, leaf, descriptor);
            FileStream stream = null;
            try {
                stream = new FileStream(file, FileAccess.Write);
                    string text = "Gesher protected root DACL backup v1\r\nPath: " + path + "\r\nDesktop SID: " + desktop +
                        "\r\nCreated UTC: " + DateTime.UtcNow.ToString("o") + "\r\nOriginal owner/DACL SDDL: " +
                        original.GetSddlForm(AccessControlSections.Owner | AccessControlSections.Access) +
                        "\r\nOriginal DACL base64: " + Convert.ToBase64String(Bytes(original.DiscretionaryAcl)) + "\r\n";
                byte[] content = new UTF8Encoding(false).GetBytes(text); stream.Write(content, 0, content.Length); stream.Flush(true);
                return new HeldBackup { Path=destination, Stream=stream };
            } catch { if (stream != null) stream.Dispose(); else file.Dispose(); throw; }
        } finally { LocalFree(descriptor); }
    }
    public static string Repair(string programData, string desktopSid) {
        using (var identity = WindowsIdentity.GetCurrent()) {
            var principal = new WindowsPrincipal(identity);
            if (!principal.IsInRole(WindowsBuiltInRole.Administrator)) throw new InvalidOperationException("Run Windows PowerShell as administrator");
        }
        var desktop = new SecurityIdentifier(desktopSid);
        if (!System.Text.RegularExpressions.Regex.IsMatch(desktop.Value, @"\AS-1-5-21-(?:[0-9]+-){3}[0-9]+\z"))
            throw new ArgumentException("Specify the original desktop user's S-1-5-21 SID");
        string runtime = ((SecurityIdentifier)new NTAccount("NT SERVICE", "GesherProtectedRuntime").Translate(typeof(SecurityIdentifier))).Value;
        return RepairAtAnchor(programData, desktop.Value, runtime);
    }
    // Same production path used by isolated Windows fixtures; only the anchor and
    // exact runtime SID differ. No arbitrary target child path can be supplied.
    public static string RepairAtAnchor(string anchor, string desktop, string runtime) {
        anchor = Path.GetFullPath(anchor).TrimEnd('\\');
        string drive = Path.GetPathRoot(anchor);
        if (String.IsNullOrEmpty(drive) || drive.Length != 3 || drive[1] != ':' || GetDriveType(drive) != 3)
            throw new InvalidOperationException("Only a fixed local drive is supported");
        string path = Path.Combine(anchor, Container);
        var pins = new List<SafeFileHandle>();
        try {
            // Every component is opened without following reparse points and held
            // without FILE_SHARE_DELETE until security verification is complete.
            string current = drive;
            pins.Add(Pin(current, false));
            foreach (string part in anchor.Substring(drive.Length).Split(new char[]{'\\'}, StringSplitOptions.RemoveEmptyEntries)) {
                current = Path.Combine(current, part); pins.Add(Pin(current, false));
            }
            var root = Pin(path, true); pins.Add(root);
            var original = Read(root); var repaired = ValidatedAcl(original, desktop, runtime);
            using (var heldBackup = Backup(root, path, desktop, original)) {
            string backup = heldBackup.Path;
            var before = Read(root);
            if (before.Owner.Value != original.Owner.Value || before.ControlFlags != original.ControlFlags ||
                !Equal(Bytes(before.DiscretionaryAcl), Bytes(original.DiscretionaryAcl)))
                throw new InvalidOperationException("Root security changed during backup; no repair performed. Backup: " + backup);
            byte[] bytes = Bytes(repaired);
            // SetSecurityInfo performs user-mode automatic inheritance over
            // existing descendants on supported Windows hosts, even though its
            // handle was requested with MAXIMUM_ALLOWED. The native operation
            // targets this held object only. No child is opened or rewritten.
            // Only DACL_SECURITY_INFORMATION is supplied: owner/group/SACL are
            // not part of this mutation. Retain the original DACL control bits.
            var controls = ControlFlags.SelfRelative | ControlFlags.DiscretionaryAclPresent |
                (original.ControlFlags & (ControlFlags.DiscretionaryAclProtected |
                ControlFlags.DiscretionaryAclAutoInherited | ControlFlags.DiscretionaryAclAutoInheritRequired));
            var replacement = new RawSecurityDescriptor(controls, original.Owner, original.Group, null, repaired);
            byte[] descriptor = new byte[replacement.BinaryLength]; replacement.GetBinaryForm(descriptor, 0);
            int error = NtSetSecurityObject(root, DaclInformation, descriptor);
            if (error < 0) throw new Win32Exception((int)RtlNtStatusToDosError(error), "Write root DACL. Backup: " + backup);
            var after = Read(root);
            if (after.Owner.Value != original.Owner.Value || (after.ControlFlags & ControlFlags.DiscretionaryAclProtected) == 0 ||
                !Equal(Bytes(after.DiscretionaryAcl), bytes))
                throw new InvalidOperationException("Root ACL readback differs; export diagnostics. Backup: " + backup);
            return backup;
            }
        } finally { for (int i=pins.Count-1; i>=0; i--) pins[i].Dispose(); }
    }
}
'@
}
function Repair-GesherProtectedRootPermissions([string] $DesktopSid) {
    Initialize-GesherPermissionRepair
    $anchor = [Environment]::GetFolderPath([Environment+SpecialFolder]::CommonApplicationData)
    if ([string]::IsNullOrWhiteSpace($anchor)) { throw 'Windows ProgramData location is unavailable' }
    [GesherPermissionRepair]::Repair($anchor, $DesktopSid)
}
if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    if ([string]::IsNullOrWhiteSpace($DesktopSid)) { throw 'Specify -DesktopSid with the original desktop user SID from diagnostics.' }
    $backup = Repair-GesherProtectedRootPermissions $DesktopSid
    Write-Output "Removed the matching Explorer grant from the protected container only. DACL backup: $backup"
    Write-Output 'No application files or descendant permissions were changed. Try starting Gesher again; export diagnostics if another failure remains.'
}
