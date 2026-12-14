# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Windows host hardware readings for the Android-inspired launcher.
# No simulated battery/network values; failures return an unavailable state.
if (-not ('Gesher.AndroidHostStatus' -as [type])) {
    Add-Type -ReferencedAssemblies @('System.dll') -TypeDefinition @'
using System;
using System.Net.NetworkInformation;
using System.Runtime.InteropServices;

namespace Gesher {
    public static class AndroidHostStatus {
        [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)]
        private struct WlanInterfaceInfo {
            public Guid InterfaceGuid;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst=256)]
            public string Description;
            public int State;
        }
        [StructLayout(LayoutKind.Sequential)]
        private struct Ssid {
            public uint Length;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst=32)]
            public byte[] Bytes;
        }
        [StructLayout(LayoutKind.Sequential)]
        private struct Association {
            public Ssid Ssid;
            public int BssType;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst=6)]
            public byte[] Mac;
            public int PhyType;
            public uint PhyIndex;
            public uint SignalQuality;
            public uint RxRate;
            public uint TxRate;
        }
        [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)]
        private struct Connection {
            public int InterfaceState;
            public int ConnectionMode;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst=256)]
            public string ProfileName;
            public Association Association;
        }
        [DllImport("wlanapi.dll")]
        private static extern uint WlanOpenHandle(uint version, IntPtr reserved, out uint negotiated, out IntPtr handle);
        [DllImport("wlanapi.dll")]
        private static extern uint WlanEnumInterfaces(IntPtr handle, IntPtr reserved, out IntPtr interfaces);
        [DllImport("wlanapi.dll")]
        private static extern uint WlanQueryInterface(IntPtr handle, ref Guid id, int opcode, IntPtr reserved,
            out int length, out IntPtr data, out int valueType);
        [DllImport("wlanapi.dll")]
        private static extern void WlanFreeMemory(IntPtr pointer);
        [DllImport("wlanapi.dll")]
        private static extern uint WlanCloseHandle(IntPtr handle, IntPtr reserved);

        public static int WifiSignalPercent() {
            IntPtr handle = IntPtr.Zero, interfaces = IntPtr.Zero;
            try {
                uint negotiated;
                if (WlanOpenHandle(2, IntPtr.Zero, out negotiated, out handle) != 0) return -1;
                if (WlanEnumInterfaces(handle, IntPtr.Zero, out interfaces) != 0 || interfaces == IntPtr.Zero) return -1;
                int count = Math.Min(32, Math.Max(0, Marshal.ReadInt32(interfaces)));
                int itemSize = Marshal.SizeOf(typeof(WlanInterfaceInfo));
                for (int i = 0; i < count; ++i) {
                    var itemPtr = IntPtr.Add(interfaces, 8 + itemSize * i);
                    var item = (WlanInterfaceInfo)Marshal.PtrToStructure(itemPtr, typeof(WlanInterfaceInfo));
                    if (item.State != 1) continue;
                    IntPtr data = IntPtr.Zero;
                    try {
                        int size, kind;
                        var id = item.InterfaceGuid;
                        if (WlanQueryInterface(handle, ref id, 7, IntPtr.Zero, out size, out data, out kind) != 0
                            || data == IntPtr.Zero || size < Marshal.SizeOf(typeof(Connection))) continue;
                        var value = (Connection)Marshal.PtrToStructure(data, typeof(Connection));
                        if (value.InterfaceState == 1)
                            return Math.Min(100, (int)value.Association.SignalQuality);
                    } finally {
                        if (data != IntPtr.Zero) WlanFreeMemory(data);
                    }
                }
            } catch (Exception) { return -1; }
            finally {
                if (interfaces != IntPtr.Zero) WlanFreeMemory(interfaces);
                if (handle != IntPtr.Zero) WlanCloseHandle(handle, IntPtr.Zero);
            }
            return -1;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct BluetoothFindParams { public uint Size; }
        [DllImport("bthprops.cpl", SetLastError=true)]
        private static extern IntPtr BluetoothFindFirstRadio(ref BluetoothFindParams parameters, out IntPtr radio);
        [DllImport("bthprops.cpl", SetLastError=true)]
        private static extern bool BluetoothFindRadioClose(IntPtr handle);
        [DllImport("kernel32.dll", SetLastError=true)]
        private static extern bool CloseHandle(IntPtr handle);

        public static bool HasBluetoothRadio() {
            IntPtr radio = IntPtr.Zero, iterator = IntPtr.Zero;
            try {
                var args = new BluetoothFindParams { Size = (uint)Marshal.SizeOf(typeof(BluetoothFindParams)) };
                iterator = BluetoothFindFirstRadio(ref args, out radio);
                return iterator != IntPtr.Zero;
            } catch (Exception) { return false; }
            finally {
                if (radio != IntPtr.Zero) CloseHandle(radio);
                if (iterator != IntPtr.Zero) BluetoothFindRadioClose(iterator);
            }
        }

        public static bool HasActiveEthernet() {
            try {
                foreach (var n in NetworkInterface.GetAllNetworkInterfaces()) {
                    if (n.OperationalStatus != OperationalStatus.Up) continue;
                    if (n.NetworkInterfaceType == NetworkInterfaceType.Ethernet ||
                        n.NetworkInterfaceType == NetworkInterfaceType.GigabitEthernet ||
                        n.NetworkInterfaceType == NetworkInterfaceType.FastEthernetFx ||
                        n.NetworkInterfaceType == NetworkInterfaceType.FastEthernetT)
                        return true;
                }
            } catch (Exception) { }
            return false;
        }

        public static bool HasActiveWireless() {
            try {
                foreach (var n in NetworkInterface.GetAllNetworkInterfaces())
                    if (n.OperationalStatus == OperationalStatus.Up &&
                        n.NetworkInterfaceType == NetworkInterfaceType.Wireless80211)
                        return true;
            } catch (Exception) { }
            return false;
        }
    }
}
'@
}
Add-Type -AssemblyName System.Windows.Forms

function Get-AndroidHostSnapshot {
    $status = [System.Windows.Forms.SystemInformation]::PowerStatus
    $battery = $null
    $charging = $false
    $pluggedIn = $false
    $hasBattery = (($status.BatteryChargeStatus -band
        [System.Windows.Forms.BatteryChargeStatus]::NoSystemBattery) -eq 0)
    if ($hasBattery -and $status.BatteryLifePercent -ge 0 -and
        $status.BatteryLifePercent -le 1) {
        $battery = [Math]::Max(0,[Math]::Min(100,[int][Math]::Round(
            $status.BatteryLifePercent * 100)))
        $charging = ($status.BatteryChargeStatus -band [System.Windows.Forms.BatteryChargeStatus]::Charging) -ne 0
        $pluggedIn = $status.PowerLineStatus -eq
            [System.Windows.Forms.PowerLineStatus]::Online
    }
    $wifi = [Gesher.AndroidHostStatus]::WifiSignalPercent()
    $network = if ($wifi -ge 0) { 'wifi' }
        elseif ([Gesher.AndroidHostStatus]::HasActiveEthernet()) { 'ethernet' }
        elseif ([Gesher.AndroidHostStatus]::HasActiveWireless()) { 'unknown-wifi' }
        else { 'offline' }
    return [PSCustomObject]@{
        BatteryPercent = $battery
        Charging = $charging
        PluggedIn = $pluggedIn
        BatteryAvailable = ($null -ne $battery)
        WifiSignal = $wifi
        Network = $network
        BluetoothRadio = [Gesher.AndroidHostStatus]::HasBluetoothRadio()
    }
}

# Only the display preference is persisted. Windows controls the actual battery.
function Get-AndroidUiPreferences([string]$profile) {
    $file = if ($script:PrivateDesktop) {
        Join-Path $profile 'public-shell/desktop/android-ui.properties'
    } else { Join-Path $profile 'data/system/android-ui.properties' }
    $showPercent = $false
    if (Test-Path -LiteralPath $file -PathType Leaf) {
        try {
            foreach ($line in [IO.File]::ReadAllLines($file)) {
                if ($line.Trim() -eq 'battery_percentage=true') { $showPercent = $true }
            }
        } catch { }
    }
    return [PSCustomObject]@{
        File = $file
        ShowBatteryPercent = $showPercent
    }
}

function Set-AndroidBatteryPreference([string]$path, [bool]$show) {
    $folder = Split-Path -Parent $path
    [IO.Directory]::CreateDirectory($folder) | Out-Null
    $tmp = $path + '.' + [Guid]::NewGuid().ToString('N') + '.tmp'
    try {
        [IO.File]::WriteAllText($tmp,
            ('battery_percentage=' + $(if ($show) { 'true' } else { 'false' }) + [Environment]::NewLine),
            [Text.UTF8Encoding]::new($false))
        Move-Item -LiteralPath $tmp -Destination $path -Force
    } finally {
        if (Test-Path -LiteralPath $tmp -PathType Leaf) {
            Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
        }
    }
}
