# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../../../tools/package/gesher-repair-protected-permissions.ps1')
Initialize-GesherPermissionRepair
Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Reflection;
using System.Security.AccessControl;
using System.Text;
using Microsoft.Win32.SafeHandles;
public static class PermissionRepairFixture {
    // Typed CLR entry points let PowerShell unwrap pipeline PSObjects before
    // MethodInfo.Invoke sees its object[] arguments. Reflection's default binder
    // does not perform PowerShell's normal parameter conversions itself.
    public static SafeFileHandle Pin(Type repairType, string path, bool writable) {
        return (SafeFileHandle)repairType.GetMethod("Pin", BindingFlags.NonPublic | BindingFlags.Static)
            .Invoke(null, new object[]{path, writable});
    }
    public static RawSecurityDescriptor Read(Type repairType, SafeFileHandle root) {
        return (RawSecurityDescriptor)repairType.GetMethod("Read", BindingFlags.NonPublic | BindingFlags.Static)
            .Invoke(null, new object[]{root});
    }
    public static IDisposable Backup(Type repairType, SafeFileHandle root, string path, string desktop, RawSecurityDescriptor original) {
        return (IDisposable)repairType.GetMethod("Backup", BindingFlags.NonPublic | BindingFlags.Static)
            .Invoke(null, new object[]{root, path, desktop, original});
    }
    public sealed class SecuritySnapshot {
        public string Bytes;
        public string Sddl;
        public string DaclBytes;
        public string Flags;
    }
    [DllImport("kernel32.dll", EntryPoint="CreateFileW", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern SafeFileHandle OpenSecurityHandle(string path, uint access, uint share, IntPtr security,
        uint creation, uint flags, IntPtr template);
    [DllImport("ntdll.dll")] static extern int NtQuerySecurityObject(SafeFileHandle file, uint information,
        [Out] byte[] descriptor, uint length, out uint required);
    [DllImport("ntdll.dll")] static extern uint RtlNtStatusToDosError(int status);
    public static SafeFileHandle Observe(string path) {
        SafeFileHandle file = OpenSecurityHandle(path, 0x20000, 7, IntPtr.Zero, 3, 0x02200000, IntPtr.Zero);
        if (file.IsInvalid) { int error = Marshal.GetLastWin32Error(); file.Dispose(); throw new Win32Exception(error, "Open fixture security observer"); }
        return file;
    }
    public static SecuritySnapshot Snapshot(SafeFileHandle file) {
        uint required;
        int status = NtQuerySecurityObject(file, 7, null, 0, out required);
        if ((status != unchecked((int)0xc0000023) && status != unchecked((int)0x80000005)) || required < 20 || required > 65536)
            throw new InvalidOperationException("Unexpected native security sizing result: " + status + "/" + required);
        byte[] bytes = new byte[required];
        status = NtQuerySecurityObject(file, 7, bytes, (uint)bytes.Length, out required);
        if (status < 0) throw new Win32Exception((int)RtlNtStatusToDosError(status), "Query fixture raw security");
        if (required > bytes.Length || required < 20) throw new InvalidOperationException("Invalid native descriptor length");
        Array.Resize(ref bytes, (int)required);
        RawSecurityDescriptor descriptor = new RawSecurityDescriptor(bytes, 0);
        byte[] dacl = new byte[descriptor.DiscretionaryAcl.BinaryLength];
        descriptor.DiscretionaryAcl.GetBinaryForm(dacl, 0);
        return new SecuritySnapshot {
            Bytes = Convert.ToBase64String(bytes), DaclBytes = Convert.ToBase64String(dacl),
            Sddl = descriptor.GetSddlForm(AccessControlSections.Owner | AccessControlSections.Group | AccessControlSections.Access),
            Flags = descriptor.ControlFlags.ToString()
        };
    }
    [StructLayout(LayoutKind.Sequential, Pack=4)] struct Privilege { public uint Count; public long Luid; public uint Attributes; }
    [StructLayout(LayoutKind.Sequential)] struct Security { public int Length; public IntPtr Descriptor; public int Inherit; }
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr value);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool LookupPrivilegeValue(string system, string name, out long luid);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool AdjustTokenPrivileges(IntPtr token, bool disable, ref Privilege state, uint length, out Privilege previous, out uint returned);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool ConvertStringSecurityDescriptorToSecurityDescriptor(string text, uint revision, out IntPtr descriptor, out uint length);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool CreateDirectory(string path, ref Security security);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool DeviceIoControl(SafeFileHandle file, uint control, byte[] input, uint inputBytes,
        IntPtr output, uint outputBytes, out uint returned, IntPtr overlapped);
    public static void SetJunction(SafeFileHandle directory, string target) {
        string substitute = @"\??\" + target;
        byte[] substituteBytes = Encoding.Unicode.GetBytes(substitute), printBytes = Encoding.Unicode.GetBytes(target);
        byte[] buffer = new byte[16 + substituteBytes.Length + 2 + printBytes.Length + 2];
        Buffer.BlockCopy(BitConverter.GetBytes(0xa0000003u), 0, buffer, 0, 4);
        Buffer.BlockCopy(BitConverter.GetBytes(checked((ushort)(buffer.Length-8))), 0, buffer, 4, 2);
        Buffer.BlockCopy(BitConverter.GetBytes(checked((ushort)substituteBytes.Length)), 0, buffer, 10, 2);
        Buffer.BlockCopy(BitConverter.GetBytes(checked((ushort)(substituteBytes.Length+2))), 0, buffer, 12, 2);
        Buffer.BlockCopy(BitConverter.GetBytes(checked((ushort)printBytes.Length)), 0, buffer, 14, 2);
        Buffer.BlockCopy(substituteBytes, 0, buffer, 16, substituteBytes.Length);
        Buffer.BlockCopy(printBytes, 0, buffer, 18+substituteBytes.Length, printBytes.Length);
        uint returned;
        if (!DeviceIoControl(directory, 0x900a4, buffer, (uint)buffer.Length, IntPtr.Zero, 0, out returned, IntPtr.Zero))
            throw new Win32Exception(Marshal.GetLastWin32Error(), "Convert pinned fixture root into mountpoint");
    }
    public static void RemoveJunction(SafeFileHandle directory) {
        byte[] buffer = new byte[8];
        Buffer.BlockCopy(BitConverter.GetBytes(0xa0000003u), 0, buffer, 0, 4);
        uint returned;
        if (!DeviceIoControl(directory, 0x900ac, buffer, (uint)buffer.Length, IntPtr.Zero, 0, out returned, IntPtr.Zero))
            throw new Win32Exception(Marshal.GetLastWin32Error(), "Remove fixture mountpoint through held root");
    }
    public static void Directory(string path, string sddl) {
        if (Marshal.SizeOf(typeof(Privilege)) != 16 || Marshal.OffsetOf(typeof(Privilege), "Luid").ToInt32() != 4)
            throw new InvalidOperationException("TOKEN_PRIVILEGES fixture layout differs from Windows ABI");
        IntPtr token; if (!OpenProcessToken(GetCurrentProcess(), 0x28, out token)) throw new Win32Exception();
        Privilege previous = new Privilege(); bool changed = false;
        try {
            long luid; if (!LookupPrivilegeValue(null, "SeRestorePrivilege", out luid)) throw new Win32Exception();
            var requested = new Privilege { Count=1, Luid=luid, Attributes=2 }; uint returned;
            if (!AdjustTokenPrivileges(token, false, ref requested, (uint)Marshal.SizeOf(typeof(Privilege)), out previous, out returned) || Marshal.GetLastWin32Error() != 0) throw new Win32Exception();
            changed = true;
            IntPtr descriptor; uint length;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptor(sddl, 1, out descriptor, out length)) throw new Win32Exception();
            try {
                var security = new Security { Length=Marshal.SizeOf(typeof(Security)), Descriptor=descriptor };
                if (!CreateDirectory(path, ref security)) throw new Win32Exception();
            } finally { LocalFree(descriptor); }
        } finally {
            if (changed) { Privilege ignored; uint size; AdjustTokenPrivileges(token, false, ref previous, 0, out ignored, out size); }
            CloseHandle(token);
        }
    }
}
'@
function Assert-Repair([bool] $Condition, [string] $Message) { if (-not $Condition) { throw $Message } }
function Assert-RawUnchanged($Before, $After, [string] $Stage) {
    Write-Output ("{0}: native SDDL before: {1}; after: {2}; flags before/after: {3}/{4}" -f $Stage, $Before.Sddl, $After.Sddl, $Before.Flags, $After.Flags)
    Assert-Repair ($Before.DaclBytes -ceq $After.DaclBytes) "$Stage changed raw DACL bytes. Before: $($Before.Sddl) After: $($After.Sddl)"
    Assert-Repair ($Before.Bytes -ceq $After.Bytes) "$Stage changed raw owner/group/control/descriptor bytes. Before: $($Before.Sddl) After: $($After.Sddl)"
}
$desktop = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$runtime = 'S-1-5-80-3431330174-1621160175-1968007349-1032732374-2992540973'
$package = 'S-1-15-2-1244526261-198042309-1900378226-2254857800-999549565-4158126535-3692790379'
$basic = '(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)'
$explorer = "(A;OICI;FA;;;$desktop)"
$runtimeAce = "(A;;0x1000a0;;;$runtime)(A;;0x1000a0;;;$package)"
$fixture = Join-Path $env:TEMP ('gesher-permission-repair-' + [guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($fixture)
function New-RepairRoot([string] $Name, [string] $Sddl) {
    $anchor = Join-Path $fixture $Name
    [void][IO.Directory]::CreateDirectory($anchor)
    [PermissionRepairFixture]::Directory((Join-Path $anchor 'Gesher Protected Android'), $Sddl)
    return $anchor
}
function Assert-Refused([string] $Anchor, [string] $Sid = $desktop) {
    $root = Join-Path $Anchor 'Gesher Protected Android'
    $before = (Get-Acl -LiteralPath $root).Sddl
    $filesBefore = @(Get-ChildItem -LiteralPath $root -Force).Count
    $failed = $false
    try { [void][GesherPermissionRepair]::RepairAtAnchor($Anchor, $Sid, $runtime) } catch { $failed = $true }
    Assert-Repair $failed 'Unsafe fixture was not refused'
    Assert-Repair ((Get-Acl -LiteralPath $root).Sddl -ceq $before) 'Refused repair changed root security'
    Assert-Repair (@(Get-ChildItem -LiteralPath $root -Force).Count -eq $filesBefore) 'Refused repair created files'
}
$childObserver = $null
$fileObserver = $null
$rootObserver = $null
try {
    $anchor = New-RepairRoot success "O:SYG:SYD:PAI$basic$explorer$runtimeAce"
    $root = Join-Path $anchor 'Gesher Protected Android'
    $child = Join-Path $root 'unprotected-child'
    [void][IO.Directory]::CreateDirectory($child)
    $document = Join-Path $child 'user-data.bin'
    [IO.File]::WriteAllBytes($document, [byte[]](0..255))
    # Query the same held objects through ntdll before any named/.NET getter.
    $childObserver = [PermissionRepairFixture]::Observe($child)
    $fileObserver = [PermissionRepairFixture]::Observe($document)
    $rootObserver = [PermissionRepairFixture]::Observe($root)
    $childRawBefore = [PermissionRepairFixture]::Snapshot($childObserver)
    $fileRawBefore = [PermissionRepairFixture]::Snapshot($fileObserver)
    $rootRawBefore = [PermissionRepairFixture]::Snapshot($rootObserver)
    $childBefore = (Get-Acl -LiteralPath $child).Sddl
    $fileBefore = (Get-Acl -LiteralPath $document).Sddl
    $rootBefore = (Get-Acl -LiteralPath $root).Sddl
    Assert-RawUnchanged $childRawBefore ([PermissionRepairFixture]::Snapshot($childObserver)) 'Initial directory Get-Acl'
    Assert-RawUnchanged $fileRawBefore ([PermissionRepairFixture]::Snapshot($fileObserver)) 'Initial file Get-Acl'
    $beforeDescriptor = [Security.AccessControl.RawSecurityDescriptor]::new($rootBefore)
    $beforeOwnerDacl = $beforeDescriptor.GetSddlForm([Security.AccessControl.AccessControlSections]::Owner -bor [Security.AccessControl.AccessControlSections]::Access)
    # Exercise backup creation independently before the DACL mutation so an
    # inheritance regression identifies which production operation changed it.
    $backupRoot = [PermissionRepairFixture]::Pin([GesherPermissionRepair], $root, $true)
    $probeBackup = $null
    try {
        $probeOriginal = [PermissionRepairFixture]::Read([GesherPermissionRepair], $backupRoot)
        $probeBackup = [PermissionRepairFixture]::Backup([GesherPermissionRepair], $backupRoot, $root, $desktop, $probeOriginal)
        Assert-RawUnchanged $childRawBefore ([PermissionRepairFixture]::Snapshot($childObserver)) 'Backup directory before Get-Acl'
        Assert-RawUnchanged $fileRawBefore ([PermissionRepairFixture]::Snapshot($fileObserver)) 'Backup file before Get-Acl'
        $childAfterBackup = (Get-Acl -LiteralPath $child).Sddl
        $fileAfterBackup = (Get-Acl -LiteralPath $document).Sddl
        Assert-RawUnchanged $childRawBefore ([PermissionRepairFixture]::Snapshot($childObserver)) 'Backup directory after Get-Acl'
        Assert-RawUnchanged $fileRawBefore ([PermissionRepairFixture]::Snapshot($fileObserver)) 'Backup file after Get-Acl'
        Assert-Repair ($childAfterBackup -ceq $childBefore) "Backup creation changed descendant directory DACL. Before: $childBefore After: $childAfterBackup"
        Assert-Repair ($fileAfterBackup -ceq $fileBefore) "Backup creation changed descendant file DACL. Before: $fileBefore After: $fileAfterBackup"
    } finally {
        if ($null -ne $probeBackup) { ([IDisposable]$probeBackup).Dispose() }
        $backupRoot.Dispose()
    }
    $backup = [GesherPermissionRepair]::RepairAtAnchor($anchor, $desktop, $runtime)
    $childRawAfter = [PermissionRepairFixture]::Snapshot($childObserver)
    $fileRawAfter = [PermissionRepairFixture]::Snapshot($fileObserver)
    $rootRawAfter = [PermissionRepairFixture]::Snapshot($rootObserver)
    Write-Output ("Native root flags before/after: {0}/{1}; native root SDDL before: {2}; after: {3}" -f $rootRawBefore.Flags, $rootRawAfter.Flags, $rootRawBefore.Sddl, $rootRawAfter.Sddl)
    Assert-RawUnchanged $childRawBefore $childRawAfter 'Repair directory before Get-Acl'
    Assert-RawUnchanged $fileRawBefore $fileRawAfter 'Repair file before Get-Acl'
    $after = Get-Acl -LiteralPath $root
    Assert-Repair ($after.Owner -eq 'NT AUTHORITY\SYSTEM' -or $after.GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-18') 'SYSTEM owner changed'
    $aces = @($after.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier]))
    Assert-Repair (@($aces | Where-Object { $_.IdentityReference.Value -eq $desktop }).Count -eq 0) 'Explorer grant remains'
    Assert-Repair (@($aces | Where-Object { $_.IdentityReference.Value -eq $runtime -or $_.IdentityReference.Value -eq $package }).Count -eq 2) 'Runtime or package grant changed'
    Assert-Repair $after.AreAccessRulesProtected 'Protected DACL changed'
    $childAfter = (Get-Acl -LiteralPath $child).Sddl
    $fileAfter = (Get-Acl -LiteralPath $document).Sddl
    Assert-RawUnchanged $childRawBefore ([PermissionRepairFixture]::Snapshot($childObserver)) 'Repair directory after Get-Acl'
    Assert-RawUnchanged $fileRawBefore ([PermissionRepairFixture]::Snapshot($fileObserver)) 'Repair file after Get-Acl'
    # Only accept a named getter presentation difference after proving that the
    # actual held objects stayed byte-exact through both the repair and getter.
    Write-Output ("Directory Get-Acl presentation before: {0}; after: {1}" -f $childBefore, $childAfter)
    Write-Output ("File Get-Acl presentation before: {0}; after: {1}" -f $fileBefore, $fileAfter)
    Assert-Repair ([Convert]::ToBase64String([IO.File]::ReadAllBytes($document)) -ceq [Convert]::ToBase64String([byte[]](0..255))) 'Application content changed'
    Assert-Repair ([IO.File]::ReadAllText($backup).Contains($beforeOwnerDacl)) 'Exact previous security missing from durable backup'
    $backupAcl = Get-Acl -LiteralPath $backup
    Assert-Repair $backupAcl.AreAccessRulesProtected 'Backup permissions inherit from the damaged root'
    foreach ($ace in $backupAcl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
        Assert-Repair ($ace.IdentityReference.Value -in @('S-1-5-18','S-1-5-32-544','S-1-3-4')) 'Backup has an untrusted grant'
    }
    $plain = New-RepairRoot 'protected-without-auto-inherited-flag' "O:SYG:SYD:P$basic$explorer$runtimeAce"
    $plainBackup = [GesherPermissionRepair]::RepairAtAnchor($plain, $desktop, $runtime)
    Assert-Repair ([IO.File]::Exists($plainBackup)) 'Protected-DACL repair did not retain a backup'
    Assert-Repair (Get-Acl -LiteralPath (Join-Path $plain 'Gesher Protected Android')).AreAccessRulesProtected 'Protected-DACL fixture lost its boundary'
    Write-Output ("Root DACL auto-inherited metadata before/after: {0}/{1}; protected boundary preserved" -f
        [bool]($beforeDescriptor.ControlFlags -band [Security.AccessControl.ControlFlags]::DiscretionaryAclAutoInherited),
        [bool]([Security.AccessControl.RawSecurityDescriptor]::new($after.Sddl).ControlFlags -band [Security.AccessControl.ControlFlags]::DiscretionaryAclAutoInherited))
    Assert-Refused $anchor # A second invocation must not reset a healthy root.
    Assert-Refused (New-RepairRoot 'wrong-sid' "O:SYG:SYD:P$basic$explorer$runtimeAce") 'S-1-5-21-1-2-3-1001'
    Assert-Refused (New-RepairRoot 'unknown-trustee' "O:SYG:SYD:P$basic$explorer$runtimeAce(A;;FR;;;BU)")
    Assert-Refused (New-RepairRoot 'unexpected-rights' "O:SYG:SYD:P$basic(A;OICI;FR;;;$desktop)$runtimeAce")
    Assert-Refused (New-RepairRoot 'unexpected-flags' "O:SYG:SYD:P$basic(A;;FA;;;$desktop)$runtimeAce")
    Assert-Refused (New-RepairRoot 'broad-package' "O:SYG:SYD:P$basic$explorer(A;;FA;;;$package)")
    Assert-Refused (New-RepairRoot 'wrong-owner' "O:BAG:SYD:P$basic$explorer$runtimeAce")
    Assert-Refused (New-RepairRoot 'unprotected' "O:SYG:SYD:$basic$explorer$runtimeAce")
    $target = New-RepairRoot 'junction-target' "O:SYG:SYD:P$basic$explorer$runtimeAce"
    $linkedAnchor = Join-Path $fixture 'linked-anchor'
    $null = New-Item -ItemType Junction -Path $linkedAnchor -Target $target
    try {
        Assert-Refused $linkedAnchor
    } finally { (Get-Item -LiteralPath $linkedAnchor -Force).Delete() }
    $containerAnchor = Join-Path $fixture 'linked-container'
    [void][IO.Directory]::CreateDirectory($containerAnchor)
    $containerLink = Join-Path $containerAnchor 'Gesher Protected Android'
    $null = New-Item -ItemType Junction -Path $containerLink -Target (Join-Path $target 'Gesher Protected Android')
    try {
        Assert-Refused $containerAnchor
    } finally { (Get-Item -LiteralPath $containerLink -Force).Delete() }
    # Deterministically reproduce an in-place reparse mutation after Pin(),
    # without a production test hook. Invoke the actual backup primitive on its
    # held root handle; an absolute CreateFile path would write into $outside.
    $mutableAnchor = New-RepairRoot 'mutated-after-pin' "O:SYG:SYD:P$basic$explorer$runtimeAce"
    $mutableRoot = Join-Path $mutableAnchor 'Gesher Protected Android'
    $outside = Join-Path $fixture 'outside-redirection-target'
    [void][IO.Directory]::CreateDirectory($outside)
    $outsideMarker = Join-Path $outside 'untouched.txt'
    [IO.File]::WriteAllText($outsideMarker, 'Unrelated outside content')
    $outsideAcl = (Get-Acl -LiteralPath $outside).Sddl
    $heldRoot = [PermissionRepairFixture]::Pin([GesherPermissionRepair], $mutableRoot, $true)
    $heldBackup = $null
    $converted = $false
    try {
        $original = [PermissionRepairFixture]::Read([GesherPermissionRepair], $heldRoot)
        [PermissionRepairFixture]::SetJunction($heldRoot, $outside)
        $converted = $true
        Assert-Repair ([IO.File]::ReadAllText((Join-Path $mutableRoot 'untouched.txt')) -ceq 'Unrelated outside content') 'Fixture reparse mutation did not redirect absolute path lookup'
        try {
            $heldBackup = [PermissionRepairFixture]::Backup([GesherPermissionRepair], $heldRoot, $mutableRoot, $desktop, $original)
        } catch {
            $cause = $_.Exception
            while ($null -ne $cause.InnerException) { $cause = $cause.InnerException }
            if ($cause -isnot [ComponentModel.Win32Exception]) { throw }
            # OBJ_DONT_REPARSE may refuse the converted root entirely. Success
            # is also safe if native relative lookup remains on the held object.
        }
        Assert-Repair (@(Get-ChildItem -LiteralPath $outside -Force).Count -eq 1) 'Backup escaped the held root after an in-place reparse mutation'
        Assert-Repair ([IO.File]::ReadAllText($outsideMarker) -ceq 'Unrelated outside content') 'Outside file bytes changed'
        Assert-Repair ((Get-Acl -LiteralPath $outside).Sddl -ceq $outsideAcl) 'Outside directory permissions changed'
    } finally {
        if ($null -ne $heldBackup) { ([IDisposable]$heldBackup).Dispose() }
        try { if ($converted) { [PermissionRepairFixture]::RemoveJunction($heldRoot) } }
        finally { $heldRoot.Dispose() }
    }
    Write-Output 'Root-relative backup: in-place post-pin reparse mutation did not write outside the pinned directory.'
    Write-Output 'Protected permission repair: exact grant removed; backup, data, descendant ACLs, trust boundaries and reparse refusal passed.'
} finally {
    if ($null -ne $childObserver) { $childObserver.Dispose() }
    if ($null -ne $fileObserver) { $fileObserver.Dispose() }
    if ($null -ne $rootObserver) { $rootObserver.Dispose() }
    Remove-Item -LiteralPath $fixture -Recurse -Force -ErrorAction SilentlyContinue
}
