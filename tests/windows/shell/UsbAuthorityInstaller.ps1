param(
    [Parameter(Mandatory = $true)]
    [string]$Setup,
    [Parameter(Mandatory = $true)]
    [string]$BrokerImage,
    [string]$CardWakeApk
)

$ErrorActionPreference = 'Stop'
$service = 'GesherUsbAuthority'
$runtimeService = 'GesherProtectedRuntime'
$folder = Join-Path $env:ProgramFiles 'Gesher Raw USB Broker'
$exe = Join-Path $folder 'gesher-usb-authority.exe'
$uninstall = Join-Path $folder 'unins000.exe'
$ordinary = Join-Path $env:LOCALAPPDATA 'Programs\Gesher'
$ordinaryExisted = Test-Path -LiteralPath $ordinary
$privateRoot = Join-Path $env:ProgramData 'Gesher Protected Android'
$privateRootExisted = Test-Path -LiteralPath $privateRoot
$fixtureRoot = Join-Path $env:ProgramFiles ('gesher-identity-' + [guid]::NewGuid())
$launchStdout = Join-Path $fixtureRoot 'protected-launch.stdout.log'
$launchStderr = Join-Path $fixtureRoot 'protected-launch.stderr.log'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'The disposable installer test requires administrative rights.'
}
if ((Get-Service -Name $service -ErrorAction SilentlyContinue) -or
    (Get-Service -Name $runtimeService -ErrorAction SilentlyContinue) -or
    (Test-Path -LiteralPath $folder)) {
    throw 'The disposable installer test requires an empty machine installation.'
}

function Invoke-Setup([string]$Image, [string]$RejectedReason = '') {
    $setupLogRoot = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { $env:TEMP }
    $setupLog = Join-Path $setupLogRoot ('gesher-authority-setup-' + [guid]::NewGuid().ToString('N') + '.log')
    Write-Output "INFO: authority setup log: $setupLog"
    $process = Start-Process -FilePath $Image -ArgumentList '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', "/LOG=`"$setupLog`"" `
        -PassThru -Wait -WindowStyle Hidden
    if ($RejectedReason) {
        $body = Get-Content -LiteralPath $setupLog -Raw
        if ($process.ExitCode -ne 7 -or -not $body.Contains($RejectedReason)) {
            throw "Setup did not reject the exact retained-state negative control: exit $($process.ExitCode); log $setupLog"
        }
        return
    }
    if ($process.ExitCode -ne 0) {
        Get-Content -LiteralPath $setupLog -Tail 100 -ErrorAction SilentlyContinue | Out-Host
        throw "$Image returned $($process.ExitCode); full log: $setupLog"
    }
}

$trustedOwners = @('S-1-5-18', 'S-1-5-32-544',
    'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')
function Assert-ProtectedOwner([string]$Path) {
    $sid = (Get-Acl -LiteralPath $Path).GetOwner([Security.Principal.SecurityIdentifier]).Value
    if ($sid -notin $trustedOwners) { throw "Unprotected owner on $Path" }
}

# Read only the exact marker published by the completed protected startup.
# These ancestors have trusted Windows owners and cannot be replaced by the
# filtered desktop token. Reject reparse points before opening the retained file.
function Read-ProtectedInstallationOwner([string]$DataRoot, [string]$Package, [string]$RuntimeSid) {
    if ($RuntimeSid -cnotmatch '^S-1-5-80-[0-9]+-[0-9]+-[0-9]+-[0-9]+-[0-9]+$') {
        throw 'Invalid attested private runtime SID.'
    }
    if ($Package -cnotmatch '^[A-Za-z][A-Za-z0-9_]*(\.[A-Za-z][A-Za-z0-9_]*)*$') {
        throw 'Invalid installation owner package.'
    }
    $root = [IO.Path]::GetFullPath($DataRoot)
    $system = Join-Path $root 'system'
    $owners = Join-Path $system 'package-enabled-owners'
    $marker = Join-Path $owners $Package
    foreach ($path in $root, $system, $owners, $marker) {
        $item = Get-Item -LiteralPath $path -Force -ErrorAction Stop
        if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0 -or
            $item.PSIsContainer -eq ($path -ceq $marker)) {
            throw "Invalid protected installation owner object: $path"
        }
        # Java-created metadata can be owned by the exact SCM private user
        # independently attested above; it must never be desktop/app-owned.
        $ownerSid = (Get-Acl -LiteralPath $path).GetOwner([Security.Principal.SecurityIdentifier]).Value
        if ($ownerSid -notin $trustedOwners -and $ownerSid -cne $RuntimeSid) {
            throw "Unprotected installation owner metadata on $path"
        }
        Assert-DesktopDenied $path
    }
    $stream = [IO.File]::Open($marker, [IO.FileMode]::Open, [IO.FileAccess]::Read,
        [IO.FileShare]::Read)
    try {
        if ($stream.Length -ne 36) { throw 'Invalid installation owner marker length.' }
        $bytes = [byte[]]::new(36)
        $offset = 0
        while ($offset -lt $bytes.Length) {
            $read = $stream.Read($bytes, $offset, $bytes.Length - $offset)
            if ($read -eq 0) { throw 'Truncated installation owner marker.' }
            $offset += $read
        }
        if ($stream.ReadByte() -ne -1 -or ($bytes | Where-Object { $_ -gt 127 })) {
            throw 'Invalid installation owner marker encoding.'
        }
        $owner = [Text.Encoding]::ASCII.GetString($bytes)
        if ($owner -cnotmatch '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$' -or
            $owner -ceq '00000000-0000-0000-0000-000000000000') {
            throw 'Invalid canonical installation owner.'
        }
        return $owner
    } finally { $stream.Dispose() }
}

function Read-ServiceAcl([string]$Name = $service) {
    $sddl = @(& sc.exe sdshow $Name | Where-Object { $_ -match '^[OGDS]:' }) -join ''
    if ($LASTEXITCODE -ne 0 -or -not $sddl) { throw 'Could not read the optional service ACL.' }
    [Security.AccessControl.RawSecurityDescriptor]::new($sddl)
}

# The negative probes stay in this process with a filtered copy of the real
# desktop token. A separate disposable LocalSystem task below queries the
# private service token, matching the production authority's caller. Debug
# privilege on a desktop process does not bypass the private token's DACL.
Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Security.Principal;
public static class GesherIdentityProbe {
    [StructLayout(LayoutKind.Sequential)] struct SidAndAttributes { public IntPtr Sid; public uint Attributes; }
    [StructLayout(LayoutKind.Sequential)] struct SecurityAttributes { public int Size; public IntPtr Descriptor; public int Inherit; }
    [StructLayout(LayoutKind.Sequential)] struct FileIdentity {
        public uint Attributes, CreationLow, CreationHigh, AccessLow, AccessHigh, WriteLow, WriteHigh;
        public uint Volume, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
    }
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll", SetLastError=true)] static extern bool GetFileInformationByHandle(IntPtr file, out FileIdentity identity);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern IntPtr OpenSCManager(string machine, string database, uint access);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern IntPtr OpenService(IntPtr manager, string name, uint access);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool CloseServiceHandle(IntPtr handle);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool CreateRestrictedToken(IntPtr token, uint flags, uint disableCount, [In] SidAndAttributes[] disabled, uint deleteCount, IntPtr deleted, uint restrictedCount, IntPtr restricted, out IntPtr result);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool ImpersonateLoggedOnUser(IntPtr token);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool RevertToSelf();
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern IntPtr CreateFile(string path, uint access, uint share, IntPtr security, uint creation, uint flags, IntPtr template);
    [DllImport("kernel32.dll", EntryPoint="CreateFileW", ExactSpelling=true, CharSet=CharSet.Unicode, SetLastError=true)] static extern IntPtr CreateProtectedFile(string path, uint access, uint share, ref SecurityAttributes security, uint creation, uint flags, IntPtr template);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool CreateDirectory(string path, ref SecurityAttributes security);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool ConvertStringSecurityDescriptorToSecurityDescriptor(string text, uint revision, out IntPtr descriptor, IntPtr size);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr memory);
    [DllImport("kernel32.dll", SetLastError=true)] static extern bool WriteFile(IntPtr file, byte[] bytes, uint count, out uint written, IntPtr overlapped);
    [DllImport("wtsapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool WTSQuerySessionInformation(IntPtr server, uint session, int info, out IntPtr value, out uint size);
    [DllImport("wtsapi32.dll")] static extern void WTSFreeMemory(IntPtr value);
    static IntPtr desktopToken;
    static void Require(bool result, string operation) {
        if (!result) {
            int error = Marshal.GetLastWin32Error();
            throw new Win32Exception(error, operation + " failed with Win32 " + error);
        }
    }
    static SecurityAttributes ProbeSecurity(bool directory, bool lowIntegrity = false) {
        IntPtr descriptor;
        string flags = directory ? "OICI" : "";
        Require(ConvertStringSecurityDescriptorToSecurityDescriptor(
            "O:BAG:BAD:P(A;" + flags + ";FA;;;SY)(A;" + flags + ";FA;;;BA)" +
                (lowIntegrity ? "S:(ML;OICI;NW;;;LW)" : ""),
            1, out descriptor, IntPtr.Zero), "ConvertStringSecurityDescriptorToSecurityDescriptor(test fixture)");
        return new SecurityAttributes { Size=Marshal.SizeOf(typeof(SecurityAttributes)), Descriptor=descriptor, Inherit=0 };
    }
    public static bool ServicePresent(string name) {
        IntPtr manager = OpenSCManager(null, null, 1);
        Require(manager != IntPtr.Zero, "OpenSCManager(actual fixture absence check)");
        try {
            IntPtr service = OpenService(manager, name, 4);
            if (service == IntPtr.Zero) {
                int error = Marshal.GetLastWin32Error();
                if (error == 1060) return false;
                if (error == 1072) return true; // Still registered, pending deletion; never absence.
                throw new Win32Exception(error, "OpenService(actual fixture absence check)");
            }
            Require(CloseServiceHandle(service), "CloseServiceHandle(actual fixture service)");
            return true;
        } finally { Require(CloseServiceHandle(manager), "CloseServiceHandle(actual fixture SCM)"); }
    }
    static string NativePath(string path) {
        // Production owner journal leaf names can exceed MAX_PATH. Preserve the
        // actual local absolute object for both positive and negative probes.
        string full = System.IO.Path.GetFullPath(path);
        if (full.Length < 3 || !Char.IsLetter(full[0]) || full[1] != ':' || full[2] != '\\')
            throw new InvalidOperationException("Expected an absolute local fixture path");
        return @"\\?\" + full;
    }
    public static string JournalIdentity(string path) {
        IntPtr file = CreateFile(NativePath(path), 0x80, 7, IntPtr.Zero, 3, 0x200000, IntPtr.Zero);
        Require(file != new IntPtr(-1), "Open actual retained production journal attributes");
        try {
            FileIdentity identity;
            Require(GetFileInformationByHandle(file, out identity), "Read actual retained production journal FileID");
            if ((identity.Attributes & 0x410) != 0 || identity.Links != 1) throw new InvalidOperationException("Journal is redirected or not single-link");
            return identity.Volume.ToString("X8") + ":" + identity.IndexHigh.ToString("X8") + identity.IndexLow.ToString("X8");
        } finally { CloseHandle(file); }
    }
    public static void CreatePrivateDirectory(string path, bool lowIntegrity = false) {
        var security = ProbeSecurity(true, lowIntegrity);
        try { Require(CreateDirectory(path, ref security), "CreateDirectory(protected test ancestor)"); }
        finally { LocalFree(security.Descriptor); }
    }
    public static void WritePrivateFile(string path, byte[] content) {
        var security = ProbeSecurity(false);
        IntPtr file;
        try {
            file = CreateProtectedFile(path, 0x40000000, 0, ref security, 1, 0, IntPtr.Zero);
            Require(file != new IntPtr(-1), "CreateFile(protected test helper/request, GENERIC_WRITE|CREATE_NEW)");
        } finally { LocalFree(security.Descriptor); }
        try {
            uint written;
            Require(WriteFile(file, content, (uint)content.Length, out written, IntPtr.Zero), "WriteFile(protected test helper/request)");
            if (written != content.Length) throw new Win32Exception(29, "Short protected test file write");
        } finally { CloseHandle(file); }
    }
    public static void InitializeDesktop() {
        IntPtr self;
        Require(OpenProcessToken(GetCurrentProcess(), 0xA, out self),
            "OpenProcessToken(desktop, TOKEN_QUERY|TOKEN_DUPLICATE=0xA)");
        try {
            var admin = new SecurityIdentifier(WellKnownSidType.BuiltinAdministratorsSid, null);
            var bytes = new byte[admin.BinaryLength]; admin.GetBinaryForm(bytes, 0);
            var sid = Marshal.AllocHGlobal(bytes.Length);
            try {
                Marshal.Copy(bytes, 0, sid, bytes.Length);
                Require(CreateRestrictedToken(self, 2, 1,
                    new[] { new SidAndAttributes { Sid=sid, Attributes=0 } },
                    0, IntPtr.Zero, 0, IntPtr.Zero, out desktopToken),
                    "CreateRestrictedToken(desktop, DISABLE_MAX_PRIVILEGE, Administrators deny-only)");
            } finally { Marshal.FreeHGlobal(sid); }
        } finally { CloseHandle(self); }
    }
    public static int OpenAsDesktop(string path, uint access) {
        Require(ImpersonateLoggedOnUser(desktopToken), "ImpersonateLoggedOnUser(filtered desktop)");
        try {
            IntPtr file = CreateFile(NativePath(path), access, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero);
            if (file == new IntPtr(-1)) return Marshal.GetLastWin32Error();
            CloseHandle(file); return 0;
        } finally { if (!RevertToSelf()) Environment.FailFast("RevertToSelf(filtered desktop) failed"); }
    }
    public static int CreateProbe(string path) {
        Require(ImpersonateLoggedOnUser(desktopToken), "ImpersonateLoggedOnUser(filtered desktop)");
        try {
            IntPtr file = CreateFile(path, 0x40000000, 7, IntPtr.Zero, 1, 0, IntPtr.Zero);
            if (file == new IntPtr(-1)) return Marshal.GetLastWin32Error();
            try {
                uint written;
                if (!WriteFile(file, new byte[] { 71, 83, 72 }, 3, out written, IntPtr.Zero)) return Marshal.GetLastWin32Error();
                return written == 3 ? 0 : 29;
            } finally { CloseHandle(file); }
        } finally { if (!RevertToSelf()) Environment.FailFast("RevertToSelf(filtered desktop) failed"); }
    }
    public static bool InteractiveSession(uint session) {
        if (session == 0) return false;
        IntPtr value; uint size;
        if (!WTSQuerySessionInformation(IntPtr.Zero, session, 8, out value, out size)) return false;
        bool active;
        try { active = size == 4 && Marshal.ReadInt32(value) == 0; }
        finally { WTSFreeMemory(value); }
        if (!active || !WTSQuerySessionInformation(IntPtr.Zero, session, 5, out value, out size)) return false;
        try { return size > 2 && !String.IsNullOrEmpty(Marshal.PtrToStringUni(value)); }
        finally { WTSFreeMemory(value); }
    }
    public static void Dispose() {
        if (desktopToken != IntPtr.Zero) CloseHandle(desktopToken);
        desktopToken = IntPtr.Zero;
    }
}
'@

function New-ProtectedProbeDirectory([string]$Path) {
    [GesherIdentityProbe]::CreatePrivateDirectory($Path, $false)
}

function Invoke-SystemIdentityProbe([string]$Operation, [uint32]$HolderProcessId,
    [string]$FixturePath = '', [uint32[]]$GuestProcessIds = @(), [string]$DesktopSid = '') {
    $probeName = 'GesherIdentityProbe-' + [guid]::NewGuid().ToString('N')
    # Program Files prevents an ordinary desktop process replacing an ancestor
    # while the SYSTEM task starts. The copied helper, request and result have
    # only SYSTEM/Administrators grants and trusted owners.
    $probeDirectory = Join-Path $env:ProgramFiles $probeName
    $nonce = [guid]::NewGuid().ToString('N')
    $registered = $false
    try {
        New-ProtectedProbeDirectory $probeDirectory
        $helperPath = Join-Path $probeDirectory 'probe.ps1'
        [GesherIdentityProbe]::WritePrivateFile($helperPath,
            [IO.File]::ReadAllBytes((Join-Path $PSScriptRoot 'UsbAuthorityIdentityProbe.ps1')))
        $requestPath = Join-Path $probeDirectory 'request.json'
        $resultPath = Join-Path $probeDirectory 'result.json'
        $requestBody = @{
            Nonce = $nonce
            Operation = $Operation
            HolderProcessId = $HolderProcessId
            FixturePath = $FixturePath
            GuestProcessIds = @($GuestProcessIds)
            DesktopSid = $DesktopSid
        } | ConvertTo-Json -Depth 4
        [GesherIdentityProbe]::WritePrivateFile($requestPath, [Text.Encoding]::UTF8.GetBytes($requestBody))
        foreach ($path in $probeDirectory, $helperPath, $requestPath) {
            Assert-ProtectedOwner $path
            Assert-DesktopDenied $path
        }
        # Register the SYSTEM task with its final owner/DACL atomically. A
        # desktop-owned default task followed by an ACL repair leaves a gap.
        $scheduler = New-Object -ComObject 'Schedule.Service'
        $scheduler.Connect()
        $taskFolder = $scheduler.GetFolder('\')
        $definition = $scheduler.NewTask(0)
        $definition.Principal.UserId = 'SYSTEM'
        $definition.Principal.LogonType = 5 # TASK_LOGON_SERVICE_ACCOUNT
        $definition.Principal.RunLevel = 1 # TASK_RUNLEVEL_HIGHEST
        $definition.Settings.ExecutionTimeLimit = 'PT60S'
        $definition.Settings.DisallowStartIfOnBatteries = $false
        $definition.Settings.StopIfGoingOnBatteries = $false
        $action = $definition.Actions.Create(0) # TASK_ACTION_EXEC
        $action.Path = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
        $action.Arguments = '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $helperPath + '" -Request "' + $requestPath + '"'
        $task = $taskFolder.RegisterTaskDefinition($probeName, $definition, 0x12, 'SYSTEM', $null, 5,
            'O:BAG:BAD:P(A;;GA;;;SY)(A;;GA;;;BA)') # TASK_CREATE | TASK_DONT_ADD_PRINCIPAL_ACE
        $registered = $true
        $taskSecurity = [Security.AccessControl.RawSecurityDescriptor]::new($task.GetSecurityDescriptor(5))
        if ($taskSecurity.Owner.Value -ne 'S-1-5-32-544' -or -not $taskSecurity.DiscretionaryAcl -or
            $taskSecurity.DiscretionaryAcl.Count -ne 2) { throw 'The disposable SYSTEM task has an unprotected owner or ACL.' }
        foreach ($ace in $taskSecurity.DiscretionaryAcl) {
            if ($ace.AceType -ne [Security.AccessControl.AceType]::AccessAllowed -or
                $ace.SecurityIdentifier.Value -notin 'S-1-5-18', 'S-1-5-32-544') {
                throw 'The disposable SYSTEM task has an untrusted grant.'
            }
        }
        $previousRun = (Get-ScheduledTaskInfo -TaskName $probeName).LastRunTime
        Start-ScheduledTask -TaskName $probeName
        $deadline = [DateTime]::UtcNow.AddSeconds(75)
        do {
            $state = (Get-ScheduledTask -TaskName $probeName).State
            $info = Get-ScheduledTaskInfo -TaskName $probeName
            if ((Test-Path -LiteralPath $resultPath) -and $state -notin 'Running', 'Queued' -and
                $info.LastRunTime -gt $previousRun -and $info.LastTaskResult -ne 267009) { break }
            if ([DateTime]::UtcNow -ge $deadline) {
                $taskResult = (Get-ScheduledTaskInfo -TaskName $probeName).LastTaskResult
                throw "The LocalSystem identity probe timed out (task state=$state, result=$taskResult)."
            }
            Start-Sleep -Milliseconds 100
        } while ($true)
        $result = Get-Content -LiteralPath $resultPath -Raw | ConvertFrom-Json
        $taskResult = (Get-ScheduledTaskInfo -TaskName $probeName).LastTaskResult
        if ($result.Nonce -cne $nonce -or -not $result.Success -or $taskResult -ne 0) {
            throw "LocalSystem identity probe failed (task result=$taskResult): $($result.Error)"
        }
        Write-Output $result
    } finally {
        try {
            if ($registered) {
                try {
                    Stop-ScheduledTask -TaskName $probeName -ErrorAction SilentlyContinue
                    $stopDeadline = [DateTime]::UtcNow.AddSeconds(10)
                    while ((Get-ScheduledTask -TaskName $probeName).State -in 'Running', 'Queued') {
                        if ([DateTime]::UtcNow -ge $stopDeadline) { throw 'The disposable identity probe did not stop.' }
                        Start-Sleep -Milliseconds 100
                    }
                } finally {
                    Unregister-ScheduledTask -TaskName $probeName -Confirm:$false
                    if (Get-ScheduledTask -TaskName $probeName -ErrorAction SilentlyContinue) {
                        throw 'The disposable LocalSystem identity-probe task was not removed.'
                    }
                }
            }
        } finally {
            if (Test-Path -LiteralPath $probeDirectory) { Remove-Item -LiteralPath $probeDirectory -Recurse -Force }
        }
    }
}

function Assert-DesktopDenied([string]$Path) {
    foreach ($right in [uint32]0x40000000, [uint32]0x00040000, [uint32]0x00010000) {
        $errorCode = [GesherIdentityProbe]::OpenAsDesktop($Path, $right)
        if ($errorCode -ne 5) { throw "Desktop token access $right to $Path returned $errorCode; expected ACCESS_DENIED." }
    }
}

function Stop-Authority {
    Stop-Service -Name $service
    $controller = Get-Service -Name $service
    try {
        $controller.WaitForStatus([ServiceProcess.ServiceControllerStatus]::Stopped, [TimeSpan]::FromSeconds(30))
    } finally { $controller.Dispose() }
}

function Read-SharedText([string]$Path) {
    $stream = [IO.FileStream]::new($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read,
        ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
    $reader = [IO.StreamReader]::new($stream)
    try { $reader.ReadToEnd() } finally { $reader.Dispose() }
}

function Read-ActualOwnerRecord([string]$Path) {
    # The production ProtectedOwnerRecord contains two uint32 fields followed
    # by fixed UTF-16 installation-owner and signing-digest arrays.
    $bytes = [IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -ne 212 -or [BitConverter]::ToUInt32($bytes, 0) -ne 0x47534f57 -or
        [BitConverter]::ToUInt32($bytes, 4) -ne 1 -or
        $bytes[80] -ne 0 -or $bytes[81] -ne 0 -or $bytes[210] -ne 0 -or $bytes[211] -ne 0) {
        throw 'The actual production owner journal has an invalid record.'
    }
    $owner = [Text.Encoding]::Unicode.GetString($bytes, 8, 72)
    $signer = [Text.Encoding]::Unicode.GetString($bytes, 82, 128)
    if ($owner -cnotmatch '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$' -or
        $signer -cnotmatch '^[0-9a-f]{64}$') {
        throw 'The actual production owner journal has invalid ownership fields.'
    }
    [pscustomobject]@{ Owner=$owner; Signer=$signer }
}

function Read-ActualJournalSnapshot([string]$ExpectedOwner) {
    $state = Join-Path $folder 'installation-state'
    $stateObject = Get-Item -LiteralPath $state -Force -ErrorAction Stop
    if (-not $stateObject.PSIsContainer -or ($stateObject.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw 'Production installation-state is missing or redirected.'
    }
    $entries = @(Get-ChildItem -LiteralPath $state -Recurse -Force -ErrorAction Stop)
    if ($entries.Count -gt 4096 -or @($entries | Where-Object { ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0 }).Count -ne 0) {
        throw 'Unexpected production installation-state tree in the disposable fixture.'
    }
    Assert-ProtectedOwner $state
    Assert-DesktopDenied $state
    foreach ($directory in @($entries | Where-Object PSIsContainer)) {
        Assert-ProtectedOwner $directory.FullName
        Assert-DesktopDenied $directory.FullName
    }
    # This original-APK launch is not a desktop-data migration. Its real
    # durable journal is ProtectedOwnerJournal's current/profile pair. Require
    # the admitted installation's actual records, plus any migration journals
    # that production created; never fabricate a migration to satisfy a name.
    $heads = @($entries | Where-Object { -not $_.PSIsContainer -and $_.Name -ceq 'current' })
    if ($heads.Count -ne 1) { throw 'Original APK startup did not publish exactly one production owner journal.' }
    $record = Read-ActualOwnerRecord $heads[0].FullName
    if ($record.Owner -cne $ExpectedOwner) { throw 'The production owner journal belongs to another installation.' }
    $profileName = "$($record.Owner).$($record.Signer).profile"
    $profiles = @($entries | Where-Object {
        -not $_.PSIsContainer -and $_.DirectoryName -ceq $heads[0].DirectoryName -and $_.Name -ceq $profileName
    })
    if ($profiles.Count -ne 1) { throw 'The actual admitted owner journal has no matching immutable profile record.' }
    $profile = Read-ActualOwnerRecord $profiles[0].FullName
    if ($profile.Owner -cne $record.Owner -or $profile.Signer -cne $record.Signer) {
        throw 'The production current and immutable profile journal records disagree.'
    }
    $journals = @($heads[0], $profiles[0]) + @($entries | Where-Object {
        -not $_.PSIsContainer -and $_.Name -cmatch '^(data-migration|package-identity)-[0-9a-f]+\.journal$'
    })
    foreach ($journal in $journals) {
        Assert-ProtectedOwner $journal.FullName
        Assert-DesktopDenied $journal.FullName
        [pscustomobject]@{ Path=$journal.FullName; Identity=[GesherIdentityProbe]::JournalIdentity($journal.FullName);
            Hash=(Get-FileHash -LiteralPath $journal.FullName -Algorithm SHA256).Hash;
            Security=(Get-Acl -LiteralPath $journal.FullName).Sddl }
    }
}

function Assert-ActualJournals($Snapshot) {
    foreach ($journal in $Snapshot) {
        if ([GesherIdentityProbe]::JournalIdentity($journal.Path) -cne $journal.Identity -or
            (Get-FileHash -LiteralPath $journal.Path -Algorithm SHA256).Hash -cne $journal.Hash -or
            (Get-Acl -LiteralPath $journal.Path).Sddl -cne $journal.Security) {
            throw 'Uninstall/reinstall changed a real production journal identity, bytes or security.'
        }
    }
}

function Wait-RetainedUninstalledState {
    $deadline = [DateTime]::UtcNow.AddSeconds(20)
    do {
        $present = [GesherIdentityProbe]::ServicePresent($service)
        $runtimePresent = [GesherIdentityProbe]::ServicePresent($runtimeService)
        $remaining = @(Get-ChildItem -LiteralPath $folder -Force -ErrorAction Stop)
        if (-not $present -and -not $runtimePresent -and $remaining.Count -eq 1 -and
            $remaining[0].Name -ceq 'installation-state' -and $remaining[0].PSIsContainer -and
            ($remaining[0].Attributes -band [IO.FileAttributes]::ReparsePoint) -eq 0) { return }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $deadline)
    throw 'Actual uninstall did not retire both services and leave only protected installation-state.'
}

function Test-RetainedStateReinstall($Snapshot) {
    Invoke-Setup $uninstall
    Wait-RetainedUninstalledState
    Assert-ActualJournals $Snapshot
    $unknown = Join-Path $folder ('unknown-retained-entry-' + [guid]::NewGuid().ToString('N'))
    try {
        [GesherIdentityProbe]::WritePrivateFile($unknown, [byte[]]@(71,83,72))
        Invoke-Setup $setupPath 'The existing protected authority could not be authenticated.'
        if (Test-Path -LiteralPath $exe) { throw 'Unknown retained entry authorized runtime replacement.' }
        Assert-ActualJournals $Snapshot
    } finally { if (Test-Path -LiteralPath $unknown) { Remove-Item -LiteralPath $unknown -Force } }
    foreach ($name in $service, $runtimeService) {
        & sc.exe create $name binPath= ('"' + [IO.Path]::GetFullPath($BrokerImage) + '" fixture-never-start') start= demand | Out-Null
        if ($LASTEXITCODE -ne 0) { throw 'Could not create the exact never-started SCM negative-control entry.' }
        try {
            if (-not [GesherIdentityProbe]::ServicePresent($name)) { throw 'SCM control entry was not actually registered.' }
            Invoke-Setup $setupPath 'Retained installation state requires both protected services to be absent.'
            if (Test-Path -LiteralPath $exe) { throw 'Existing SCM service authorized state-only runtime replacement.' }
            Assert-ActualJournals $Snapshot
        } finally {
            & sc.exe delete $name | Out-Null
            if ($LASTEXITCODE -ne 0) { throw 'Exact never-started SCM control entry could not be deleted.' }
            Wait-RetainedUninstalledState
        }
    }
    Invoke-Setup $setupPath
    Assert-ActualJournals $Snapshot
    $restored = Get-Service -Name $service -ErrorAction Stop
    try {
        $restored.WaitForStatus([ServiceProcess.ServiceControllerStatus]::Running, [TimeSpan]::FromSeconds(20))
    } finally { $restored.Dispose() }
    if (-not [GesherIdentityProbe]::ServicePresent($runtimeService)) {
        throw 'Actual state-only reinstall did not restore both real services.'
    }
    $status = & $nativeClient status 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0 -or $status.Trim() -cne 'stopped') {
        throw 'Reinstalled private authority did not accept the actual native desktop status client.'
    }
    Write-Output 'PASS: actual uninstall/reinstall retained production journal bytes, FileID and ACL; unknown entries and either existing SCM service refused replacement'
}

function Write-StartupEvidence([string]$Path) {
    # Startup evidence must not hide the original launch failure. Read only a
    # bounded record before uninstall removes the installed diagnostics file.
    try {
        if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return }
        $stream = [IO.FileStream]::new($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read,
            ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
        $reader = [IO.StreamReader]::new($stream)
        try {
            $buffer = [char[]]::new(4096)
            $length = $reader.Read($buffer, 0, $buffer.Length)
            if ($length -gt 0) {
                Write-Output ("--- protected startup evidence: " + [IO.Path]::GetFileName($Path))
                Write-Output ([string]::new($buffer, 0, $length))
            }
        } finally { $reader.Dispose() }
    } catch {
        Write-Output ("LIMITATION: could not read protected startup diagnostics: " + $_.Exception.Message)
    }
}

$setupPath = [IO.Path]::GetFullPath($Setup)
$outside = Start-Process -FilePath ([IO.Path]::GetFullPath($BrokerImage)) `
    -ArgumentList 'install-service' -PassThru -Wait -WindowStyle Hidden
if ($outside.ExitCode -ne 1 -or (Get-Service -Name $service -ErrorAction SilentlyContinue)) {
    throw 'The USB authority accepted service registration from an unprotected binary location.'
}

$redirected = Join-Path ([IO.Path]::GetTempPath()) ("gesher-usb-invalid-" + [guid]::NewGuid())
$wrongDir = Start-Process -FilePath $setupPath -PassThru -Wait -WindowStyle Hidden `
    -ArgumentList '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', ('/DIR="' + $redirected + '"')
if ($wrongDir.ExitCode -eq 0 -or (Test-Path -LiteralPath $redirected) -or
    (Test-Path -LiteralPath $folder) -or (Get-Service -Name $service -ErrorAction SilentlyContinue)) {
    throw 'The installer accepted a redirected service destination.'
}

$journalSnapshot = $null
try {
    Invoke-Setup $setupPath
    $translator = Join-Path $folder 'runtime\gesher_arm64.dll'
    $translatorSource = Join-Path (Split-Path -Parent ([IO.Path]::GetFullPath($BrokerImage))) 'gesher_arm64.dll'
    if ((Get-FileHash -LiteralPath $translator -Algorithm SHA256).Hash -cne
        (Get-FileHash -LiteralPath $translatorSource -Algorithm SHA256).Hash) {
        throw 'The protected runtime did not install the actual packaged ARM64 translator.'
    }
    $installedService = Get-Service -Name $service
    try {
        $installedService.WaitForStatus([ServiceProcess.ServiceControllerStatus]::Running, [TimeSpan]::FromSeconds(20))
    } finally { $installedService.Dispose() }
    $configuration = Get-CimInstance Win32_Service -Filter "Name='$service'"
    if (-not $configuration -or $configuration.PathName -ine ('"' + $exe + '" service') -or
        $configuration.StartMode -ne 'Auto' -or $configuration.StartName -ne 'LocalSystem' -or
        $configuration.State -ne 'Running') {
        throw "Unexpected initial configuration for $service"
    }
    # Exercise the production desktop client against the installed SYSTEM
    # endpoint before launching any realm. Its data access must not request
    # FILE_CREATE_PIPE_INSTANCE, which the authority deliberately denies.
    $nativeClient = Join-Path (Split-Path -Parent ([IO.Path]::GetFullPath($BrokerImage))) 'gesher-app.exe'
    $privateStatus = & $nativeClient status 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0 -or $privateStatus.Trim() -cne 'stopped') {
        throw "Installed private endpoint status failed (exit $LASTEXITCODE): $privateStatus"
    }
    Write-Output 'PASS: native desktop status client authenticated the installed private authority endpoint'
    $runtimeConfiguration = Get-CimInstance Win32_Service -Filter "Name='$runtimeService'"
    if (-not $runtimeConfiguration -or
        $runtimeConfiguration.PathName -ine ('"' + $exe + '" runtime-identity') -or
        $runtimeConfiguration.StartMode -ne 'Manual' -or
        $runtimeConfiguration.StartName -ine ('NT SERVICE\' + $runtimeService) -or
        $runtimeConfiguration.State -ne 'Stopped') {
        throw "Unexpected private account configuration for $runtimeService"
    }
    $runtimeAcl = Read-ServiceAcl $runtimeService
    foreach ($ace in $runtimeAcl.DiscretionaryAcl) {
        if ($ace.AceType -ne [Security.AccessControl.AceType]::AccessAllowed -or
            $ace.SecurityIdentifier.Value -notin @('S-1-5-18', 'S-1-5-32-544')) {
            throw 'The private account service has a non-administrative grant.'
        }
    }
    Assert-ProtectedOwner $folder
    Assert-ProtectedOwner $exe
    Assert-ProtectedOwner $uninstall
    foreach ($relative in 'dalvikvm.exe', 'binderd.exe', 'servicemanager.exe',
        'framework\x86_64\boot.art', 'system\framework\framework-res.apk',
        'libgesher_webview_bridge.so') {
        Assert-ProtectedOwner (Join-Path $folder "runtime\$relative")
    }
    if (Test-Path -LiteralPath (Join-Path $folder 'runtime\data')) {
        throw 'The runtime tree contains mutable Android data.'
    }
    $descriptor = Read-ServiceAcl
    $queryAccess = $false
    foreach ($ace in $descriptor.DiscretionaryAcl) {
        if ($ace.AceType -ne [Security.AccessControl.AceType]::AccessAllowed) { continue }
        if ($ace.SecurityIdentifier.Value -notin $trustedOwners -and ($ace.AccessMask -band 0x520D0172)) {
            throw 'An untrusted principal can modify or control the optional service.'
        }
        if ($ace.SecurityIdentifier.Value -eq 'S-1-5-11' -and ($ace.AccessMask -band 0x5) -eq 0x5) {
            $queryAccess = $true
        }
    }
    if (-not $queryAccess) { throw 'Authenticated users cannot query the optional service.' }
    # Represent a query-only AppContainer ACE left behind by an interrupted
    # bootstrap. Starting the authority must retire this exact ACE.
    Stop-Authority
    $stalePackage = [Security.Principal.SecurityIdentifier]::new('S-1-15-2-400-401-402-403-404-405-406')
    $staleAce = [Security.AccessControl.CommonAce]::new(
        [Security.AccessControl.AceFlags]::None,
        [Security.AccessControl.AceQualifier]::AccessAllowed, 0x5, $stalePackage, $false, $null)
    $descriptor.DiscretionaryAcl.InsertAce($descriptor.DiscretionaryAcl.Count, $staleAce)
    $testAcl = $descriptor.GetSddlForm([Security.AccessControl.AccessControlSections]::Access)
    & sc.exe sdset $service $testAcl | Out-Null
    if ($LASTEXITCODE -ne 0) { throw 'Could not set the isolated interrupted-bootstrap test ACL.' }
    Start-Service -Name $service
    $controller = Get-Service -Name $service
    try {
        $controller.WaitForStatus(
            [ServiceProcess.ServiceControllerStatus]::Running, [TimeSpan]::FromSeconds(20))
    } finally {
        $controller.Dispose()
    }
    $after = Read-ServiceAcl
    if ($after.DiscretionaryAcl | Where-Object { $_.SecurityIdentifier -eq $stalePackage }) {
        throw 'Service startup did not clear the stale bootstrap query grant.'
    }
    Start-Service -Name $runtimeService
    $holder = Get-Service -Name $runtimeService
    try {
        $holder.WaitForStatus([ServiceProcess.ServiceControllerStatus]::Running, [TimeSpan]::FromSeconds(20))
    } finally { $holder.Dispose() }
    $runtimeConfiguration = Get-CimInstance Win32_Service -Filter "Name='$runtimeService'"
    [GesherIdentityProbe]::InitializeDesktop()
    $expectedSid = ([Security.Principal.NTAccount]::new('NT SERVICE', $runtimeService)).Translate(
        [Security.Principal.SecurityIdentifier]).Value
    Assert-DesktopDenied $folder
    Assert-DesktopDenied $exe
    Assert-DesktopDenied (Join-Path $folder 'runtime\dalvikvm.exe')
    $securityNamespace = Join-Path $folder 'runtime\system\etc\security'
    $securityDirectory = Get-Item -LiteralPath $securityNamespace -Force -ErrorAction Stop
    if (-not $securityDirectory.PSIsContainer -or
        ($securityDirectory.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw 'The installed immutable system security namespace is missing or redirected.'
    }
    Assert-ProtectedOwner $securityNamespace
    Assert-DesktopDenied $securityNamespace
    Write-Output 'PASS: installed system security namespace exists with a trusted owner and denies desktop mutation'

    # The protected ancestor also denies desktop DELETE_CHILD. A fixture under
    # the desktop user's own temp directory would not prove deletion denial.
    New-ProtectedProbeDirectory $fixtureRoot
    $positive = Join-Path $fixtureRoot 'desktop-control'
    New-Item -ItemType Directory -Path $positive | Out-Null
    $acl = Get-Acl -LiteralPath $positive
    $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new(
        $identity.User, 'FullControl', 'ContainerInherit,ObjectInherit', 'None', 'Allow'))
    Set-Acl -LiteralPath $positive -AclObject $acl
    $controlError = [GesherIdentityProbe]::CreateProbe((Join-Path $positive 'written.bin'))
    if ($controlError -ne 0) { throw "Filtered desktop token control write failed: $controlError" }
    $privateFixture = Join-Path $fixtureRoot 'private-account'
    New-Item -ItemType Directory -Path $privateFixture | Out-Null
    $acl = [Security.AccessControl.DirectorySecurity]::new()
    $acl.SetAccessRuleProtection($true, $false)
    $acl.SetOwner([Security.Principal.SecurityIdentifier]::new('S-1-5-32-544'))
    foreach ($sid in 'S-1-5-18', 'S-1-5-32-544', $expectedSid) {
        $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new(
            [Security.Principal.SecurityIdentifier]::new($sid), 'FullControl',
            'ContainerInherit,ObjectInherit', 'None', 'Allow'))
    }
    Set-Acl -LiteralPath $privateFixture -AclObject $acl
    Assert-DesktopDenied $privateFixture
    $privateFile = Join-Path $privateFixture 'runtime-write.bin'
    if ([GesherIdentityProbe]::CreateProbe($privateFile) -ne 5) {
        throw 'An ordinary desktop token could create a file in the private-account fixture.'
    }
    $runtimeProbe = Invoke-SystemIdentityProbe 'WriteRuntimeFixture' ([uint32]$runtimeConfiguration.ProcessId) $privateFile
    $runtimeSid = $runtimeProbe.RuntimeSid
    if ($runtimeSid -ne $expectedSid -or $runtimeSid -eq $identity.User.Value) {
        throw 'The SCM runtime process does not have its distinct private TokenUser.'
    }
    if ($runtimeProbe.WriteError -ne 0 -or [IO.File]::ReadAllText($privateFile) -ne 'GSH') {
        throw "The real private SCM token could not write its NTFS fixture: $($runtimeProbe.WriteError)"
    }
    Assert-DesktopDenied $privateFile
    Write-Output 'PASS: actual SCM virtual TokenUser, protected installation ACLs, desktop denial and private-token write in isolated NTFS fixture'

    if ($CardWakeApk) {
        $apk = [IO.Path]::GetFullPath($CardWakeApk)
        $expectedHash = 'd0afc9864ab0dd1305537cc0f7e2e8e127c11a31cecb012a1e18e210eaf2b313'
        if ((Get-FileHash -LiteralPath $apk -Algorithm SHA256).Hash -ine $expectedHash) {
            throw 'The original CardWake APK does not match the pinned release asset.'
        }
        $session = [uint32][Diagnostics.Process]::GetCurrentProcess().SessionId
        if (-not [GesherIdentityProbe]::InteractiveSession($session)) {
            Write-Output "LIMITATION: no active WTS desktop for this Windows runner (session $session); original APK activity/window/WebView boot was not executed. Identity and ACL probes above were executed."
        } else {
            if ($privateRootExisted) { throw 'Original APK boot requires an empty disposable protected-data root.' }
            Stop-Authority
            $desktopSid = $identity.User.Value
            $freshAndroidRoot = Join-Path $privateRoot $desktopSid
            $freshData = Join-Path $freshAndroidRoot 'data'
            foreach ($path in $privateRoot, $freshAndroidRoot, $freshData) {
                [GesherIdentityProbe]::CreatePrivateDirectory($path, $true)
                $seedAcl = Get-Acl -LiteralPath $path
                if ($seedAcl.GetOwner([Security.Principal.SecurityIdentifier]).Value -ne 'S-1-5-32-544' -or
                    -not $seedAcl.AreAccessRulesProtected) {
                    throw 'The fixture must begin with an actual Administrators-owned protected private root.'
                }
                Assert-DesktopDenied $path
            }
            $legacyAppData = Join-Path $freshData 'data\com.cardwake.otgroot'
            $null = New-Item -ItemType Directory -Path $legacyAppData
            # GKS1, one synthetic AES record "old" with a 4-byte payload.
            $rawLegacy = [Convert]::FromBase64String('R0tTMQAAAAEAA29sZAEAAAAAAAAAAQADQUVTAAAABBEiM0QAAAAA')
            [IO.File]::WriteAllBytes((Join-Path $legacyAppData '.gesher-keystore'), $rawLegacy)
            [GesherIdentityProbe]::WritePrivateFile($launchStdout, [byte[]]@())
            [GesherIdentityProbe]::WritePrivateFile($launchStderr, [byte[]]@())
            $launch = Start-Process -FilePath $exe -ArgumentList ('launch-apk-no-media "' + $apk + '"') `
                -RedirectStandardOutput $launchStdout -RedirectStandardError $launchStderr -PassThru
            try {
                if (-not $launch.WaitForExit(120000)) {
                    $launch.Kill()
                    throw 'The elevated original-APK launch did not finish within its bounded readiness interval.'
                }
                foreach ($path in $privateRoot, $freshAndroidRoot, $freshData) {
                    $rootAcl = Get-Acl -LiteralPath $path
                    $systemOwned = $rootAcl.GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-18'
                    Write-Output "EVIDENCE: seeded private root SYSTEM owner=$systemOwned protected=$($rootAcl.AreAccessRulesProtected)"
                    if ($launch.ExitCode -eq 0 -and (-not $systemOwned -or -not $rootAcl.AreAccessRulesProtected)) {
                        throw 'The authority did not normalize the trusted imported root to SYSTEM without losing DACL protection.'
                    }
                    Assert-DesktopDenied $path
                }
                if ($launch.ExitCode -ne 0) { throw "Protected original APK native startup failed with Win32 status $($launch.ExitCode)." }
            } finally { $launch.Dispose() }
            $roots = @(Get-ChildItem -LiteralPath $privateRoot -Directory)
            if ($roots.Count -ne 1 -or $roots[0].FullName -ine $freshAndroidRoot) {
                throw 'Protected startup did not use the seeded desktop-private Android root.'
            }
            $androidRoot = $roots[0].FullName
            $package = 'com.cardwake.otgroot'
            $installationOwner = Read-ProtectedInstallationOwner $freshData $package $runtimeSid
            $generationName = "$package.$installationOwner"
            foreach ($relative in '', 'data', 'stage', 'tmp', 'tmp\server', (Join-Path 'tmp' $generationName)) {
                $path = if ($relative) { Join-Path $androidRoot $relative } else { $androidRoot }
                Assert-ProtectedOwner $path
                Assert-DesktopDenied $path
            }
            $staged = @(Get-ChildItem -LiteralPath (Join-Path $androidRoot 'stage') -Recurse -Filter '*.apk' -File)
            if ($staged.Count -ne 1 -or $staged[0].Name -ne 'base.apk' -or
                $staged[0].Directory.Name -ine $expectedHash -or
                (Get-FileHash -LiteralPath $staged[0].FullName -Algorithm SHA256).Hash -ine $expectedHash) {
                throw 'The authority did not retain the original exact APK in protected staging.'
            }
            Assert-DesktopDenied $staged[0].FullName
            $guestProcesses = @(Get-CimInstance Win32_Process | Where-Object {
                $_.ExecutablePath -ieq (Join-Path $folder 'runtime\dalvikvm.exe')
            })
            if ($guestProcesses.Count -lt 2) { throw 'Protected startup did not retain both system_server and the original app.' }
            $guestIds = @($guestProcesses | ForEach-Object { [uint32]$_.ProcessId })
            $guestProbe = Invoke-SystemIdentityProbe 'QueryGuestUsers' ([uint32]$runtimeConfiguration.ProcessId) '' $guestIds
            if ($guestProbe.RuntimeSid -ne $runtimeSid -or @($guestProbe.Guests).Count -ne $guestIds.Count) {
                throw 'The protected guest identity probe did not retain the expected private account and process set.'
            }
            foreach ($guest in $guestProbe.Guests) {
                if ($guest.UserSid -ne $runtimeSid -or [uint32]$guest.ProcessId -notin $guestIds) {
                    throw 'A protected Android guest is running under the desktop account.'
                }
            }
            $logDirectory = Join-Path $androidRoot 'logs'
            $deadline = [DateTime]::UtcNow.AddSeconds(90)
            $windowShown = $false
            $webViewLoaded = $false
            do {
                $appLog = @("$generationName.log", "$generationName.logcat") |
                    ForEach-Object {
                        $path = Join-Path $logDirectory $_
                        if (Test-Path -LiteralPath $path) { Read-SharedText $path }
                    }
                $body = $appLog -join "`n"
                if ($body -match 'FATAL EXCEPTION|WebView.*(?:unavailable|not available)|Unavailable WebView') {
                    throw 'The original APK reported a fatal error or unavailable WebView.'
                }
                $windowShown = $body -match 'first frame drawn \([1-9][0-9]* presented\), shown, hwnd 0x[1-9a-fA-F][0-9a-fA-F]*'
                $webViewLoaded = $body -match 'first page loaded: https://appassets\.androidplatform\.net/assets/www/index\.html'
                if ($windowShown -and $webViewLoaded) { break }
                if ((Get-Service -Name $service).Status -ne 'Running') { throw 'The protected authority exited before the original APK rendered.' }
                Start-Sleep -Milliseconds 200
            } while ([DateTime]::UtcNow -lt $deadline)
            if (-not $windowShown -or -not $webViewLoaded) {
                throw "Original CardWake UI readiness failed: shown frame=$windowShown, original asset WebView=$webViewLoaded."
            }
            $archiveProbe = Invoke-SystemIdentityProbe 'VerifyLegacyArchive' ([uint32]$runtimeConfiguration.ProcessId) '' $guestIds $desktopSid
            if (-not $archiveProbe.LegacyArchiveVerified) { throw 'The LocalSystem legacy archive probe did not attest the result.' }
            Write-Output 'PASS: protected launcher archived the exact legacy record and scrubbed the active store; the retained CardWake lowbox could read its store and was denied archive read and WRITE_DAC'
            if ((Get-FileHash -LiteralPath $apk -Algorithm SHA256).Hash -ine $expectedHash) { throw 'The original APK changed during execution.' }
            Write-Output 'PASS: original pinned CardWake APK, protected native boot, real desktop frame and original WebView asset load; production Android data rejects ordinary desktop writes'
            Write-Output 'LIMITATION: no storage grant was issued; physical reader/card, media write, disconnect, card replacement and real-card revocation were not exercised.'
            $journalSnapshot = @(Read-ActualJournalSnapshot $installationOwner)
        }
    } else {
        Write-Output 'LIMITATION: no original CardWake APK was supplied; protected ART/activity/WebView startup was not exercised.'
    }
    if ($journalSnapshot) {
        Test-RetainedStateReinstall $journalSnapshot
        # Exercise the ordinary persistent route in an owned profile. Cleanup
        # removes this fixture's fresh private data, while installation journals
        # deliberately survive uninstall: using the default profile would leave
        # a committed journal pointing at deleted data for the next installer.
        $desktopProfile = Join-Path $fixtureRoot 'desktop-client-profile'
        if (Test-Path -LiteralPath $desktopProfile) { throw 'Persistent client fixture requires a fresh owned profile.' }
        $defaultRealmName = 'desktop-e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855'
        $defaultRealm = Join-Path $privateRoot ($identity.User.Value + '\' + $defaultRealmName)
        $defaultState = Join-Path $folder ('installation-state\' + $identity.User.Value + '\' + $defaultRealmName)
        $defaultRealmExisted = Test-Path -LiteralPath $defaultRealm
        $defaultStateExisted = Test-Path -LiteralPath $defaultState
        $previousDesktopProfile = $env:GESHER_PROFILE
        try {
            $env:GESHER_PROFILE = $desktopProfile
            $installed = & $nativeClient install $apk 2>&1 | Out-String
            if ($LASTEXITCODE -ne 0) { throw "Actual persistent private installation failed: $installed" }
            $privateStatus = & $nativeClient status 2>&1 | Out-String
            if ($LASTEXITCODE -ne 0 -or $privateStatus.Trim() -cne 'ready') {
                throw "Persistent private installation did not retain a ready realm: $privateStatus"
            }
            Assert-ActualJournals $journalSnapshot
            Write-Output 'PASS: real desktop native launcher installed the original APK through the persistent private realm after reinstall'
            $liveGuestIds = @(Get-CimInstance Win32_Process | Where-Object {
                $_.ExecutablePath -ieq (Join-Path $folder 'runtime\dalvikvm.exe')
            } | ForEach-Object { [uint32]$_.ProcessId })
            $currentHolder = Get-CimInstance Win32_Service -Filter "Name='$runtimeService'"
            $privateTokenAccess = Invoke-SystemIdentityProbe 'QueryPrivateTokenAccess' ([uint32]$currentHolder.ProcessId) '' $liveGuestIds
            Write-Output ('Actual private-account guest token query: ' + ($privateTokenAccess.Guests | ConvertTo-Json -Compress))
            $launched = & $nativeClient launch com.cardwake.otgroot --window --detach 2>&1 | Out-String
            if ($LASTEXITCODE -ne 0 -or $launched -notmatch 'launched\s+com\.cardwake\.otgroot\s+\d+') {
                throw "Actual persistent private activity launch failed: $launched"
            }
            Write-Output 'PASS: native desktop operator launched the original installed APK through the persistent private realm'
            $longName = Join-Path ([IO.Path]::GetTempPath()) ('gesher-selected-' + [guid]::NewGuid().ToString('N') + '-' + ('x' * 100) + '.apk')
            try {
                [IO.File]::Copy($apk, $longName, $false)
                $installedLong = & $nativeClient install $longName 2>&1 | Out-String
                if ($LASTEXITCODE -ne 0) { throw "Actual long-name private installation failed: $installedLong" }
                Write-Output 'PASS: persistent installer retained the original APK bytes with a staging filename beyond MAX_PATH'
            } finally {
                if (Test-Path -LiteralPath $longName) { Remove-Item -LiteralPath $longName -Force }
            }
        } finally {
            $env:GESHER_PROFILE = $previousDesktopProfile
            if ((Test-Path -LiteralPath $defaultRealm) -ne $defaultRealmExisted -or
                (Test-Path -LiteralPath $defaultState) -ne $defaultStateExisted) {
                throw 'Persistent client fixture changed the ordinary default profile.'
            }
        }
        # A new private device with no legacy source must retain that decision
        # when desktop-only metadata appears later. Exercise the installed
        # service and original APK, under a separately owned disposable profile.
        $restartProfile = Join-Path $fixtureRoot 'initially-empty-profile'
        $priorProfile = $env:GESHER_PROFILE
        try {
            $env:GESHER_PROFILE = $restartProfile
            $lateData = Join-Path $restartProfile 'data'
            if (Test-Path -LiteralPath $restartProfile) { throw 'The empty-device regression requires a fresh owned profile.' }
            $newInstall = & $nativeClient install $apk 2>&1 | Out-String
            if ($LASTEXITCODE -ne 0) { throw "Empty private device installation failed: $newInstall" }
            $hash = [Security.Cryptography.SHA256]::Create()
            try { $digest = [BitConverter]::ToString($hash.ComputeHash([Text.Encoding]::Unicode.GetBytes($restartProfile.ToLowerInvariant()))).Replace('-', '').ToLowerInvariant() }
            finally { $hash.Dispose() }
            $realmName = 'desktop-' + $digest
            $stateRoot = Join-Path $folder ("installation-state\" + $identity.User.Value + '\' + $realmName)
            $records = @(Get-ChildItem -LiteralPath $stateRoot -File -Filter 'data-migration-*.journal')
            if ($records.Count -ne 1) { throw 'The empty device has no unique durable migration decision.' }
            $record = [IO.File]::ReadAllBytes($records[0].FullName)
            if ($record.Length -lt 16 -or [BitConverter]::ToUInt32($record, 0) -ne 0x314d4447 -or
                [BitConverter]::ToUInt32($record, 4) -ne 3 -or [BitConverter]::ToUInt32($record, 8) -ne 4 -or
                [BitConverter]::ToUInt32($record, 12) -ne 1) { throw 'Initial absence was not committed before application admission.' }
            $decisionHash = (Get-FileHash -LiteralPath $records[0].FullName).Hash
            $realm = Join-Path $privateRoot ($identity.User.Value + '\' + $realmName)
            $ownerPath = Join-Path $realm 'data\system\package-enabled-owners\com.cardwake.otgroot'
            $originalOwner = [IO.File]::ReadAllText($ownerPath)
            $stopped = & $nativeClient shutdown 2>&1 | Out-String
            if ($LASTEXITCODE -ne 0) { throw "Empty private device shutdown failed: $stopped" }
            [void][IO.Directory]::CreateDirectory($lateData)
            $lateMarker = Join-Path $lateData 'late-desktop-metadata.txt'
            [IO.File]::WriteAllText($lateMarker, 'Owned desktop-only restart regression')
            $restarted = & $nativeClient start 2>&1 | Out-String
            if ($LASTEXITCODE -ne 0) { throw "Late desktop metadata blocked private restart: $restarted" }
            $resumed = & $nativeClient launch com.cardwake.otgroot --window --detach 2>&1 | Out-String
            if ($LASTEXITCODE -ne 0 -or $resumed -notmatch 'launched\s+com\.cardwake\.otgroot\s+\d+') {
                throw "Original installed application did not survive private restart: $resumed"
            }
            if ([IO.File]::ReadAllText($ownerPath) -cne $originalOwner -or
                (Get-FileHash -LiteralPath $records[0].FullName).Hash -cne $decisionHash -or
                [IO.File]::ReadAllText($lateMarker) -cne 'Owned desktop-only restart regression' -or
                (Test-Path -LiteralPath (Join-Path $realm 'data\late-desktop-metadata.txt'))) {
                throw 'Restart replaced the private generation or imported later desktop metadata.'
            }
            Write-Output 'PASS: actual initially empty private device retained its committed generation and installed APK across late desktop metadata and restart'
        } finally {
            try {
                $stopped = & $nativeClient shutdown 2>&1 | Out-String
                if ($LASTEXITCODE -ne 0) { throw "Empty-device regression cleanup failed: $stopped" }
            } finally { $env:GESHER_PROFILE = $priorProfile }
        }
    }
    # Exercise the uninstall stop path with the service still running.
} finally {
    Write-StartupEvidence $launchStdout
    Write-StartupEvidence $launchStderr
    Write-StartupEvidence (Join-Path $folder 'protected-startup.log')
    if (Test-Path -LiteralPath $privateRoot) {
        Get-ChildItem -LiteralPath $privateRoot -Recurse -File -ErrorAction SilentlyContinue |
            Where-Object { $_.Extension -in '.log', '.logcat' } | ForEach-Object {
                Write-Output ("--- protected runtime evidence: " + $_.FullName)
                Get-Content -LiteralPath $_.FullName -Tail 150 -ErrorAction SilentlyContinue
            }
    }
    try {
        if (Test-Path -LiteralPath $uninstall -PathType Leaf) {
            Invoke-Setup $uninstall
        }
        if (Test-Path -LiteralPath $fixtureRoot) { Remove-Item -LiteralPath $fixtureRoot -Recurse -Force }
        if (-not $privateRootExisted -and (Test-Path -LiteralPath $privateRoot)) {
            $cleanup = Invoke-SystemIdentityProbe 'RemoveFreshFixtureRoot' 0 $privateRoot
            if (-not $cleanup.FreshRootRemoved) { throw 'SYSTEM did not remove the fresh fixture root.' }
        }
    } finally {
        [GesherIdentityProbe]::Dispose()
    }
}
$deadline = [DateTime]::UtcNow.AddSeconds(20)
while ($existing = Get-Service -Name $service -ErrorAction SilentlyContinue) {
    $existing.Dispose()
    if ([DateTime]::UtcNow -ge $deadline) { throw 'Uninstall left the optional service registered.' }
    Start-Sleep -Milliseconds 100
}
if (Get-Service -Name $runtimeService -ErrorAction SilentlyContinue) {
    throw 'Uninstall left the private runtime identity service registered.'
}
if (Test-Path -LiteralPath $exe) {
    throw 'Uninstall left the optional service or broker image behind.'
}
if ((Test-Path -LiteralPath $ordinary) -ne $ordinaryExisted) {
    throw 'The optional installer changed the ordinary installation.'
}
Write-Output 'PASS: optional USB authority installation, automatic start, restart, stop and uninstall'
