# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Background action execution; dot-sourced by the panel in its existing scope.
# Requires $here and GesherUiLanguage; returns the existing PowerShell/Handle/Disposed worker.
# UI ownership, completion and close policy remain in gesher-control-panel.ps1.

# Installs an APK through gesher-app.ps1; on failure throws the panel's message with the
# reason com.gesher.app.Launcher wrote to GESHER_LAUNCH_ERROR_FILE (for example a
# different signing key than the installed app's), not only "failed".
function Install-PanelApk([string] $file, [string] $displayName) {
    $errorFile = $null
    try { $errorFile = [System.IO.Path]::GetTempFileName() } catch { }
    $previous = $env:GESHER_LAUNCH_ERROR_FILE
    if ($errorFile) { $env:GESHER_LAUNCH_ERROR_FILE = $errorFile }
    else { Remove-Item Env:GESHER_LAUNCH_ERROR_FILE -ErrorAction SilentlyContinue }
    $reason = ''
    try {
        & (Join-Path $here 'gesher-app.ps1') install "$file"
        $code = $LASTEXITCODE
    } finally {
        if ($null -eq $previous) { Remove-Item Env:GESHER_LAUNCH_ERROR_FILE -ErrorAction SilentlyContinue }
        else { $env:GESHER_LAUNCH_ERROR_FILE = $previous }
        # Also when gesher-app.ps1 throws: the temporary file never stays behind.
        if ($errorFile) {
            try { $reason = [System.IO.File]::ReadAllText($errorFile, [System.Text.Encoding]::UTF8).Trim() } catch { }
            Remove-Item -LiteralPath $errorFile -Force -ErrorAction SilentlyContinue
        }
    }
    if ($code -ne 0) {
        $message = Get-GesherText 'cp_install_failed' @($displayName)
        if ($reason) { $message += "`n`n" + $reason }
        throw $message
    }
}

# One background owner runs profile mutations. Arguments are data and no WPF
# objects enter its runspace. The helper host and every process it starts run in
# one job, so the user can stop the operation (setting the worker's Cancel event):
# the job's processes end, and the private device service, which watches its
# caller, ends the start or operator it was running for them (as when the user
# closes gesher-launch's progress window). Work the service, Android's system
# server or an elevated helper had already begun may still complete. Desktop
# entries a stopped install or uninstall may have left behind are reconciled
# afterwards, within a bounded time, and only on a device that is already
# running: reconciling never starts the device the user just stopped.
function New-PanelActionWorker([string] $operation, $request) {
    $powerShell = [PowerShell]::Create()
    $cancel = [Threading.ManualResetEvent]::new($false)
    # How long a stopped uninstall waits for Android to finish removing the package.
    if (-not $script:PanelStopSettleMs) { $script:PanelStopSettleMs = 10000 }
    try {
        $work = {
            param($here, $operation, $request, $installDefinition, $language)
            $ErrorActionPreference = 'Stop'
            $ProgressPreference = 'SilentlyContinue'
            # This process already has the panel's chosen display language.
            # Reuse it without compiling a native language reader, and without
            # changing GESHER_LOCALES (which also configures Android apps).
            $env:GESHER_PANEL_UI_LANGUAGE = $language
            # Includes nested microG staging helpers. Bound transport waits; only
            # the user's stop (the owner's job) ends a helper before it finishes.
            $PSDefaultParameterValues = @{ 'Invoke-WebRequest:TimeoutSec' = 120 }
            . (Join-Path $here 'gesher-ui.ps1')
            $script:GesherUiLanguage = $language
            # Trusted source from this panel, shared with the synchronous helper
            # contracts. No path, label or package is interpolated into source.
            . ([scriptblock]::Create("function Install-PanelApk {`n$installDefinition`n}"))
            function Invoke-PanelApp([string[]] $arguments) {
                $global:LASTEXITCODE = 0
                & (Join-Path $here 'gesher-app.ps1') @arguments 6>$null | Out-Null
                if ($LASTEXITCODE -ne 0) {
                    $message = Get-GesherText 'cp_action_failed' @($LASTEXITCODE)
                    # ERROR_INVALID_DRIVE also has other causes; offer the
                    # documented import recovery without guessing a drive or retrying.
                    if ($LASTEXITCODE -eq 15 -and $arguments.Count -eq 1 -and $arguments[0] -eq 'start') {
                        $message += "`n`n" + (Get-GesherText 'cp_start_drive_help')
                    }
                    # ERROR_SERVICE_DOES_NOT_EXIST: the machine-wide protected
                    # runtime (GesherUsbAuthority/GesherProtectedRuntime) is not registered.
                    if ($LASTEXITCODE -eq 1060) {
                        $message += "`n`n" + (Get-GesherText 'cp_protected_runtime_missing')
                    }
                    throw $message
                }
            }
            # The dashboard's own state read (Get-PrivateDeviceStatus): it never
            # starts the device, unlike list or sync-shortcuts.
            function Test-PanelDeviceReady {
                try {
                    $global:LASTEXITCODE = 0
                    $reply = (& (Join-Path $here 'gesher-app.exe') status 6>$null | Out-String).Trim()
                    return ($LASTEXITCODE -eq 0 -and $reply -ceq 'ready')
                } catch { return $false }
            }
            $failures = [Collections.Generic.List[string]]::new()
            try {
                switch ($operation) {
                    'Device' { Invoke-PanelApp @([string]$request.Command) }
                    'Microg' {
                        Invoke-PanelApp @('shutdown')
                        $global:LASTEXITCODE = 0
                        if ($request.Enable) {
                            & (Join-Path $here 'gesher-app-microg.ps1') -AutoDownload 6>$null | Out-Null
                        } else {
                            & (Join-Path $here 'gesher-app-microg.ps1') -Disable 6>$null | Out-Null
                        }
                        if ($LASTEXITCODE -ne 0) { throw (Get-GesherText 'cp_action_failed' @($LASTEXITCODE)) }
                        Invoke-PanelApp @('start')
                    }
                    'Install' {
                        foreach ($file in $request.Files) {
                            try {
                                Install-PanelApk ([string]$file) ([IO.Path]::GetFileName([string]$file)) 6>$null | Out-Null
                            } catch { $failures.Add($_.Exception.Message) }
                        }
                    }
                    'Store' {
                        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
                        $storeApk = Join-Path ([IO.Path]::GetTempPath()) 'AuroraStore-4.8.5.apk'
                        if (-not (Test-Path -LiteralPath $storeApk)) {
                            # A fixed name: a stopped download's bytes are replaced by the next one.
                            $temporary = $storeApk + '.partial'
                            try {
                                Invoke-WebRequest -Uri 'https://auroraoss.com/downloads/AuroraStore/Release/AuroraStore-4.8.5.apk' -OutFile $temporary -UseBasicParsing -TimeoutSec 120
                                Move-Item -LiteralPath $temporary -Destination $storeApk -Force
                            } finally {
                                if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary -Force }
                            }
                        }
                        Install-PanelApk $storeApk 'Aurora Store' 6>$null | Out-Null
                    }
                    'Uninstall' {
                        $global:LASTEXITCODE = 0
                        & (Join-Path $here 'gesher-app.ps1') uninstall ([string]$request.Package) 6>$null | Out-Null
                        if ($LASTEXITCODE -ne 0) { throw (Get-GesherText 'cp_uninstall_failed' @([string]$request.Label)) }
                    }
                    'AppIsolation' {
                        $global:LASTEXITCODE = 0
                        & (Join-Path $here 'gesher-app.ps1') app-isolation ([string]$request.Package) ([string]$request.Mode) 6>$null | Out-Null
                        if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 1223) {
                            throw (Get-GesherText 'cp_action_failed' @($LASTEXITCODE))
                        }
                    }
                    # After a stopped install: the service may have committed a package whose
                    # Start menu entry and panel record were not yet written. A stopped device
                    # has none to write; its next start synchronizes every package.
                    # Android may still be committing it: synchronize again after SettleMs.
                    'ReconcileInstall' {
                        if (Test-PanelDeviceReady) {
                            Invoke-PanelApp @('sync-shortcuts')
                            Start-Sleep -Milliseconds ([int]$request.SettleMs)
                            if (Test-PanelDeviceReady) { Invoke-PanelApp @('sync-shortcuts') }
                        }
                    }
                    # After a stopped uninstall: Android may still be removing the package
                    # (the system server finishes what it began). Remove that one desktop entry
                    # once the device's own list no longer has the package; keep it while the
                    # package stays installed. Without a running device nothing was removed.
                    'ReconcileUninstall' {
                        $package = [string]$request.Package
                        $deadline = [DateTime]::UtcNow.AddMilliseconds([int]$request.SettleMs)
                        # Read before every list: a device that stopped meanwhile stays stopped.
                        while (Test-PanelDeviceReady) {
                            $global:LASTEXITCODE = 0
                            $listed = @(& (Join-Path $here 'gesher-app.ps1') list 6>$null)
                            if ($LASTEXITCODE -ne 0) { throw (Get-GesherText 'cp_action_failed' @($LASTEXITCODE)) }
                            $installed = @($listed | Where-Object { $fields = ([string]$_).Split("`t"); $fields.Count -ge 2 -and
                                $fields[0] -ceq 'package' -and $fields[1] -ceq $package }).Count -gt 0
                            if (-not $installed) {
                                $global:LASTEXITCODE = 0
                                & (Join-Path $here 'gesher-app.exe') public-shell-helper remove $package ([string]$request.PublicShell) 6>$null | Out-Null
                                if ($LASTEXITCODE -ne 0) { throw (Get-GesherText 'cp_action_failed' @($LASTEXITCODE)) }
                                break
                            }
                            if ([DateTime]::UtcNow -ge $deadline) { break }
                            Start-Sleep -Milliseconds 1000
                        }
                    }
                    default { throw 'Unknown dashboard operation.' }
                }
            } catch { $failures.Add($_.Exception.Message) }
            [PSCustomObject]@{ Errors = $failures.ToArray() }
        }
        $owner = {
            param($body, $here, $operation, $request, $installDefinition, $language, $cancel, $publicShell, $settleMs)
            $ErrorActionPreference = 'Stop'
            # ConsoleHost preserves the packaged helpers' native stderr semantics.
            # A bare PowerShell API runspace turns even successful ART diagnostics
            # into terminating errors under ErrorActionPreference=Stop.
            # Declare Unicode Win32 entry points in memory. Runtime CodeDOM compilation
            # uses ANSI-dependent native temporary-path code on some .NET Framework builds.
            # Sequential value types keep pointer-size-dependent layout with the CLR marshaler.
            function Initialize-PanelActionNative {
                if ('Gesher.PanelActionNative' -as [type]) { return }
                $name = [Reflection.AssemblyName]::new('Gesher.PanelActionNative')
                if ($PSVersionTable.PSEdition -eq 'Core') {
                    $assembly = [Reflection.Emit.AssemblyBuilder]::DefineDynamicAssembly($name, [Reflection.Emit.AssemblyBuilderAccess]::Run)
                } else {
                    $assembly = [AppDomain]::CurrentDomain.DefineDynamicAssembly($name, [Reflection.Emit.AssemblyBuilderAccess]::Run)
                }
                $module=$assembly.DefineDynamicModule('Native')
                function Define-Struct([string] $name, $fields) {
                    $builder=$module.DefineType($name,[Reflection.TypeAttributes]'Public,Sealed,SequentialLayout',[ValueType])
                    foreach($name in $fields.Keys) { $null=$builder.DefineField($name,$fields[$name],[Reflection.FieldAttributes]::Public) }
                    $builder.CreateType()
                }
                $security=Define-Struct 'Gesher.PanelActionSecurity' ([ordered]@{Length=[int];Descriptor=[IntPtr];Inherit=[int]})
                $startup=Define-Struct 'Gesher.PanelActionStartup' ([ordered]@{
                    Size=[int];Reserved=[IntPtr];Desktop=[IntPtr];Title=[IntPtr]
                    X=[int];Y=[int];Width=[int];Height=[int];CharsX=[int];CharsY=[int];Fill=[int];Flags=[int]
                    Show=[int16];ReservedSize=[int16];ReservedBytes=[IntPtr];Input=[IntPtr];Output=[IntPtr];Error=[IntPtr]
                })
                $extended=Define-Struct 'Gesher.PanelActionExtendedStartup' ([ordered]@{Startup=$startup;Attributes=[IntPtr]})
                $process=Define-Struct 'Gesher.PanelActionProcessInfo' ([ordered]@{Process=[IntPtr];Thread=[IntPtr];ProcessId=[uint32];ThreadId=[uint32]})
                $builder=$module.DefineType('Gesher.PanelActionNative',[Reflection.TypeAttributes]'Public,Abstract,Sealed')
                $lastError = $builder.DefineField('LastError', [int], [Reflection.FieldAttributes]'Public,Static')
                $threadStatic = [Reflection.Emit.CustomAttributeBuilder]::new([ThreadStaticAttribute].GetConstructor(@()), [object[]]@())
                $lastError.SetCustomAttribute($threadStatic)
                $getLastError = [Runtime.InteropServices.Marshal].GetMethod('GetLastWin32Error')
                $constructor=[Runtime.InteropServices.DllImportAttribute].GetConstructor(@([string]))
                $fields=[Reflection.FieldInfo[]]@([Runtime.InteropServices.DllImportAttribute].GetField('CharSet'),[Runtime.InteropServices.DllImportAttribute].GetField('SetLastError'),[Runtime.InteropServices.DllImportAttribute].GetField('EntryPoint'))
                foreach($signature in @(
                    @{Name='CreateFileW';Return=[IntPtr];Parameters=[Type[]]@([string],[uint32],[uint32],$security.MakeByRefType(),[uint32],[uint32],[IntPtr])},
                    @{Name='InitializeProcThreadAttributeList';Return=[bool];Parameters=[Type[]]@([IntPtr],[int],[uint32],[IntPtr].MakeByRefType())},
                    @{Name='UpdateProcThreadAttribute';Return=[bool];Parameters=[Type[]]@([IntPtr],[uint32],[IntPtr],[IntPtr],[IntPtr],[IntPtr],[IntPtr])},
                    @{Name='DeleteProcThreadAttributeList';Return=[void];Parameters=[Type[]]@([IntPtr])},
                    @{Name='CreateProcessW';Return=[bool];Parameters=[Type[]]@([string],[Text.StringBuilder],[IntPtr],[IntPtr],[bool],[uint32],[IntPtr],[string],$extended.MakeByRefType(),$process.MakeByRefType())},
                    @{Name='WaitForSingleObject';Return=[uint32];Parameters=[Type[]]@([IntPtr],[uint32])},
                    @{Name='WaitForMultipleObjects';Return=[uint32];Parameters=[Type[]]@([uint32],[IntPtr[]],[bool],[uint32])},
                    @{Name='GetExitCodeProcess';Return=[bool];Parameters=[Type[]]@([IntPtr],[uint32].MakeByRefType())},
                    @{Name='CreateJobObjectW';Return=[IntPtr];Parameters=[Type[]]@([IntPtr],[IntPtr])},
                    @{Name='AssignProcessToJobObject';Return=[bool];Parameters=[Type[]]@([IntPtr],[IntPtr])},
                    @{Name='TerminateJobObject';Return=[bool];Parameters=[Type[]]@([IntPtr],[uint32])},
                    @{Name='TerminateProcess';Return=[bool];Parameters=[Type[]]@([IntPtr],[uint32])},
                    @{Name='ResumeThread';Return=[uint32];Parameters=[Type[]]@([IntPtr])},
                    @{Name='CloseHandle';Return=[bool];Parameters=[Type[]]@([IntPtr])}
                )) {
                    $values=[object[]]@([Runtime.InteropServices.CharSet]::Unicode,$true,$signature.Name)
                    $attribute=[Reflection.Emit.CustomAttributeBuilder]::new($constructor,[object[]]@('kernel32.dll'),$fields,$values)
                    $native=$builder.DefineMethod(('Native'+$signature.Name),[Reflection.MethodAttributes]'Private,Static,PinvokeImpl',$signature.Return,$signature.Parameters)
                    $native.SetCustomAttribute($attribute)
                    $native.SetImplementationFlags([Reflection.MethodImplAttributes]::PreserveSig)
                    # PowerShell's binder can invoke other APIs before a later
                    # GetLastWin32Error call. Preserve this call's error in managed
                    # IL before crossing that boundary, isolated per native thread.
                    $method=$builder.DefineMethod($signature.Name,[Reflection.MethodAttributes]'Public,Static',$signature.Return,$signature.Parameters)
                    $il=$method.GetILGenerator()
                    for($argument=0;$argument -lt $signature.Parameters.Count;$argument++) {
                        $il.Emit([Reflection.Emit.OpCodes]::Ldarg,[int16]$argument)
                    }
                    $il.Emit([Reflection.Emit.OpCodes]::Call,$native)
                    $result=$null
                    if($signature.Return -ne [void]) {
                        $result=$il.DeclareLocal($signature.Return)
                        $il.Emit([Reflection.Emit.OpCodes]::Stloc,$result)
                    }
                    $il.Emit([Reflection.Emit.OpCodes]::Call,$getLastError)
                    $il.Emit([Reflection.Emit.OpCodes]::Stsfld,$lastError)
                    if($result) { $il.Emit([Reflection.Emit.OpCodes]::Ldloc,$result) }
                    $il.Emit([Reflection.Emit.OpCodes]::Ret)
                }
                $null=$builder.CreateType()
            }

            # Runs the helper host in a job of its own. A $cancel event set (or $timeout
            # elapsed) ends every process of the job; Stopped then says which.
            function Invoke-PanelActionNative([string] $executable,[string] $entry,[string] $here,[IntPtr] $cancel=[IntPtr]::Zero,[uint32] $timeout=[uint32]::MaxValue) {
                Initialize-PanelActionNative
                $security=[Gesher.PanelActionSecurity]::new()
                $security.Length=[Runtime.InteropServices.Marshal]::SizeOf([type][Gesher.PanelActionSecurity])
                $security.Inherit=1
                $inputHandle=[IntPtr]::Zero; $outputHandle=[IntPtr]::Zero; $attributes=[IntPtr]::Zero; $handles=[IntPtr]::Zero
                $initialized=$false; $job=[IntPtr]::Zero
                $process=[Gesher.PanelActionProcessInfo]::new()
                function Throw-NativeFailure {
                    $errorCode=[Gesher.PanelActionNative]::LastError
                    throw [ComponentModel.Win32Exception]::new($errorCode)
                }
                # The suspended host has run nothing yet: end it before reporting the failure.
                function Stop-SuspendedHost {
                    $errorCode=[Gesher.PanelActionNative]::LastError
                    $null=[Gesher.PanelActionNative]::TerminateProcess($process.Process,1)
                    $null=[Gesher.PanelActionNative]::WaitForSingleObject($process.Process,[uint32]::MaxValue)
                    throw [ComponentModel.Win32Exception]::new($errorCode)
                }
                function Valid([IntPtr] $handle) { $handle -ne [IntPtr]::Zero -and $handle -ne [IntPtr]::new(-1) }
                try {
                    $inputHandle=[Gesher.PanelActionNative]::CreateFileW('NUL',2147483648,3,[ref]$security,3,0,[IntPtr]::Zero)
                    if(-not (Valid $inputHandle)) { Throw-NativeFailure }
                    $outputHandle=[Gesher.PanelActionNative]::CreateFileW('NUL',1073741824,3,[ref]$security,3,0,[IntPtr]::Zero)
                    if(-not (Valid $outputHandle)) { Throw-NativeFailure }
                    $size=[IntPtr]::Zero
                    $null=[Gesher.PanelActionNative]::InitializeProcThreadAttributeList([IntPtr]::Zero,1,0,[ref]$size)
                    if($size -eq [IntPtr]::Zero) { Throw-NativeFailure }
                    $attributes=[Runtime.InteropServices.Marshal]::AllocHGlobal($size)
                    if(-not [Gesher.PanelActionNative]::InitializeProcThreadAttributeList($attributes,1,0,[ref]$size)) { Throw-NativeFailure }
                    $initialized=$true
                    $handles=[Runtime.InteropServices.Marshal]::AllocHGlobal(2*[IntPtr]::Size)
                    [Runtime.InteropServices.Marshal]::WriteIntPtr($handles,0,$inputHandle)
                    [Runtime.InteropServices.Marshal]::WriteIntPtr($handles,[IntPtr]::Size,$outputHandle)
                    if(-not [Gesher.PanelActionNative]::UpdateProcThreadAttribute($attributes,0,[IntPtr]::new(0x20002),$handles,[IntPtr]::new(2*[IntPtr]::Size),[IntPtr]::Zero,[IntPtr]::Zero)) { Throw-NativeFailure }
                    $startup=[Gesher.PanelActionStartup]::new()
                    $startup.Size=[Runtime.InteropServices.Marshal]::SizeOf([type][Gesher.PanelActionExtendedStartup])
                    $startup.Flags=0x100; $startup.Input=$inputHandle; $startup.Output=$outputHandle; $startup.Error=$outputHandle
                    $extended=[Gesher.PanelActionExtendedStartup]::new()
                    $extended.Startup=$startup; $extended.Attributes=$attributes
                    $command=[Text.StringBuilder]::new('"'+$executable+'" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "'+$entry+'"')
                    # CREATE_SUSPENDED until the host is in its job, so nothing it starts is outside it.
                    if(-not [Gesher.PanelActionNative]::CreateProcessW($executable,$command,[IntPtr]::Zero,[IntPtr]::Zero,$true,0x08080004,[IntPtr]::Zero,$here,[ref]$extended,[ref]$process)) { Throw-NativeFailure }
                    # The job makes the operation stoppable as a whole. Where Windows refuses
                    # one, the operation still runs, and a stop can end only its host.
                    $job=[Gesher.PanelActionNative]::CreateJobObjectW([IntPtr]::Zero,[IntPtr]::Zero)
                    if((Valid $job) -and -not [Gesher.PanelActionNative]::AssignProcessToJobObject($job,$process.Process)) {
                        $null=[Gesher.PanelActionNative]::CloseHandle($job); $job=[IntPtr]::Zero
                    }
                    if([Gesher.PanelActionNative]::ResumeThread($process.Thread) -eq [uint32]::MaxValue) { Stop-SuspendedHost }
                    $null=[Gesher.PanelActionNative]::CloseHandle($process.Thread); $process.Thread=[IntPtr]::Zero
                    $waits=[IntPtr[]]@($process.Process)
                    if($cancel -ne [IntPtr]::Zero) { $waits=[IntPtr[]]@($process.Process,$cancel) }
                    $wait=[Gesher.PanelActionNative]::WaitForMultipleObjects([uint32]$waits.Count,$waits,$false,$timeout)
                    $stopped=$null
                    if($wait -eq 1 -or $wait -eq 0x102) {
                        $stopped=if($wait -eq 1) { 'cancelled' } else { 'timeout' }
                        # ERROR_CANCELLED, as the service reports a caller that went away.
                        $ended=if(Valid $job) { [Gesher.PanelActionNative]::TerminateJobObject($job,1223) } else { [Gesher.PanelActionNative]::TerminateProcess($process.Process,1223) }
                        if(-not $ended) { Throw-NativeFailure }
                        $wait=[Gesher.PanelActionNative]::WaitForSingleObject($process.Process,[uint32]::MaxValue)
                    }
                    if($wait -ne 0) { Throw-NativeFailure }
                    $code=[uint32]0
                    if(-not [Gesher.PanelActionNative]::GetExitCodeProcess($process.Process,[ref]$code)) { Throw-NativeFailure }
                    return [PSCustomObject]@{ Code=[int][BitConverter]::ToInt32([BitConverter]::GetBytes($code),0); Stopped=$stopped }
                } finally {
                    if(Valid $process.Thread) { $null=[Gesher.PanelActionNative]::CloseHandle($process.Thread) }
                    if(Valid $process.Process) { $null=[Gesher.PanelActionNative]::CloseHandle($process.Process) }
                    # No kill-on-close: closing the job never ends a host that ran to its end.
                    if(Valid $job) { $null=[Gesher.PanelActionNative]::CloseHandle($job) }
                    if($initialized) { [Gesher.PanelActionNative]::DeleteProcThreadAttributeList($attributes) }
                    if($attributes -ne [IntPtr]::Zero) { [Runtime.InteropServices.Marshal]::FreeHGlobal($attributes) }
                    if($handles -ne [IntPtr]::Zero) { [Runtime.InteropServices.Marshal]::FreeHGlobal($handles) }
                    if(Valid $inputHandle) { $null=[Gesher.PanelActionNative]::CloseHandle($inputHandle) }
                    if(Valid $outputHandle) { $null=[Gesher.PanelActionNative]::CloseHandle($outputHandle) }
                }
            }
            # One helper host run: its result, or Stopped when the job was ended first.
            function Invoke-PanelActionHost([string] $operation, $request, [IntPtr] $stop, [uint32] $timeout) {
                $directory = Join-Path ([IO.Path]::GetTempPath()) ('gesher-panel-action-' + [guid]::NewGuid().ToString('N'))
                $null = [IO.Directory]::CreateDirectory($directory)
                $configuration = Join-Path $directory 'request.json'
                $resultPath = Join-Path $directory 'result.json'
                $entry = Join-Path $directory 'action.ps1'
                try {
                    $data = @{ Body = $body; Here = $here; Operation = $operation; Request = $request
                        InstallDefinition = $installDefinition; Language = $language }
                    [IO.File]::WriteAllText($configuration, ($data | ConvertTo-Json -Depth 8), [Text.UTF8Encoding]::new($true))
                    $hostScript = @'
$ErrorActionPreference = 'Stop'
$resultPath = Join-Path $PSScriptRoot 'result.json'
try {
    $config = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'request.json')) | ConvertFrom-Json
    $result = & ([scriptblock]::Create($config.Body)) $config.Here $config.Operation $config.Request $config.InstallDefinition $config.Language
    [IO.File]::WriteAllText($resultPath, ($result | ConvertTo-Json -Depth 4), [Text.UTF8Encoding]::new($true))
} catch {
    [IO.File]::WriteAllText($resultPath, ([PSCustomObject]@{ Errors = @($_.Exception.Message) } | ConvertTo-Json), [Text.UTF8Encoding]::new($true))
    exit 1
}
'@
                    [IO.File]::WriteAllText($entry, $hostScript, [Text.UTF8Encoding]::new($true))
                    $executable = Join-Path ([Environment]::GetFolderPath('System')) 'WindowsPowerShell/v1.0/powershell.exe'
                    $run = Invoke-PanelActionNative $executable $entry $here $stop $timeout
                    # A stopped host's result file, if any, may be incomplete: never read it.
                    if ($run.Stopped) { return [PSCustomObject]@{ Stopped = $run.Stopped } }
                    $exitCode = $run.Code
                    if (-not [IO.File]::Exists($resultPath)) { throw "Dashboard operation exited without a result (exit code $exitCode)." }
                    [IO.File]::ReadAllText($resultPath) | ConvertFrom-Json
                } finally {
                    # Only this owner's three known files and empty directory are
                    # removed, after its native process has exited. No recursive delete.
                    foreach ($path in $entry, $configuration, $resultPath) { [IO.File]::Delete($path) }
                    [IO.Directory]::Delete($directory, $false)
                }
            }
            $result = Invoke-PanelActionHost $operation $request $cancel.SafeWaitHandle.DangerousGetHandle() ([uint32]::MaxValue)
            if (-not $result.Stopped) { return $result }
            # Stopped by the user. Reconcile the desktop entries a stopped install or
            # uninstall may have left behind; bounded, and not itself stoppable.
            $reconcile = $null
            if ($operation -in 'Install', 'Store') {
                # Android may still commit the package after this reconciliation has
                # looked: the next device start synchronizes every package again.
                if ($publicShell) { try { [IO.File]::Delete((Join-Path $publicShell '.packages-synced-v1')) } catch { } }
                $reconcile = @{ Operation = 'ReconcileInstall'; Request = @{ SettleMs = [int]$settleMs }; Timeout = [int]$settleMs + 60000 }
            } elseif ($operation -eq 'Uninstall' -and $publicShell) {
                $reconcile = @{ Operation = 'ReconcileUninstall'; Timeout = [int]$settleMs + 30000
                    Request = @{ Package = [string]$request.Package; PublicShell = [string]$publicShell; SettleMs = [int]$settleMs } }
            }
            if ($reconcile) {
                try { $null = Invoke-PanelActionHost $reconcile.Operation $reconcile.Request ([IntPtr]::Zero) ([uint32]$reconcile.Timeout) } catch { }
            }
            [PSCustomObject]@{ Errors = @(); Cancelled = $true }
        }
        $null = $powerShell.AddScript($owner.ToString()).AddArgument($work.ToString()).AddArgument($here).AddArgument($operation).
            AddArgument($request).AddArgument((Get-Command Install-PanelApk).Definition).AddArgument($script:GesherUiLanguage).
            AddArgument($cancel).AddArgument($script:PublicShellRoot).AddArgument($script:PanelStopSettleMs)
        $handle = $powerShell.BeginInvoke()
        # The owner waits on Cancel's handle: it is disposed with the worker, never before.
        return [PSCustomObject]@{ PowerShell = $powerShell; Handle = $handle; Disposed = $false; Cancel = $cancel }
    } catch {
        $powerShell.Dispose()
        $cancel.Dispose()
        throw
    }
}
