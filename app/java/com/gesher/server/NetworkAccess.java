/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.File;
import java.io.IOException;
import java.util.Properties;

/** Installation-bound Windows network grants; Android INTERNET is always required. */
final class NetworkAccess {
    private NetworkAccess() {}
    static final String HOST_CAPABILITY = "gesherHostLoopback";
    private static File file() { return new File(Device.dataDir(), "system/network-access.properties"); }
    private static String key(ApkPackage pkg, String kind) { return pkg.packageName + "." + kind; }
    private static synchronized boolean granted(ApkPackage pkg, String kind) {
        Properties values;
        try { values = PrivateStateFile.read(file().toPath()); }
        catch (IOException malformed) { throw new IllegalStateException("Cannot read private network policy", malformed); }
        return values != null && pkg.enabledStateOwner().equals(values.getProperty(key(pkg, kind)));
    }
    static boolean localNetwork(ApkPackage pkg) { return granted(pkg, "lan"); }
    static boolean hostLoopback(ApkPackage pkg) { return granted(pkg, "localhost"); }
    static String status(ApkPackage pkg) {
        return "lan=" + (localNetwork(pkg) ? "1" : "0") + " localhost=" + (hostLoopback(pkg) ? "1" : "0");
    }
    static String change(String name, String operation, Installer installer,
            PackageManagerService packages, ActivityTaskManagerService activities) throws IOException {
        if (installer == null || !SystemServer.isProtectedDevice())
            throw new UnsupportedOperationException("Network settings require the installed protected runtime");
        if (name == null || name.length() > 255 ||
                !name.matches("[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+"))
            throw new IllegalArgumentException("Invalid package name");
        synchronized (installer) {
            ApkPackage pkg = packages.get(name);
            if (pkg == null || packages.isRemovalPending(name) || pkg.uid() < android.os.Process.FIRST_APPLICATION_UID)
                throw new IllegalArgumentException("No current installed package");
            if ("status".equals(operation)) return status(pkg);
            String kind;
            boolean allow;
            switch (operation) {
                case "lan-allow": kind = "lan"; allow = true; break;
                case "lan-deny": kind = "lan"; allow = false; break;
                case "localhost-allow": kind = "localhost"; allow = true; break;
                case "localhost-deny": kind = "localhost"; allow = false; break;
                default: throw new IllegalArgumentException("Unknown network access setting");
            }
            if (allow && !pkg.parsed.getRequestedPermissions().contains(android.Manifest.permission.INTERNET))
                throw new SecurityException("The application did not request INTERNET");
            activities.withStoppedProtectedInstallation(pkg, () -> {
                // Old token capabilities and broker lanes cannot outlive revocation.
                if (!Zygote.changeProtectedInstallation(pkg, true))
                    throw new IOException("Cannot retire existing network authority");
                try {
                    synchronized (NetworkAccess.class) {
                        Properties values = PrivateStateFile.read(file().toPath());
                        if (values == null) values = new Properties();
                        if (allow) values.setProperty(key(pkg, kind), pkg.enabledStateOwner());
                        else values.remove(key(pkg, kind));
                        PrivateStateFile.write(file().toPath(), values);
                    }
                } finally {
                    if (!Zygote.changeProtectedInstallation(pkg, false))
                        throw new IOException("Cannot resume the installation after network policy change");
                }
            });
            return status(pkg);
        }
    }
}
