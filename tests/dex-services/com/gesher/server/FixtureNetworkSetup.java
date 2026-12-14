/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.Manifest;
import android.content.pm.IPackageManager;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.os.ServiceManager;
import com.gesher.app.Main;
import java.io.StringReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.Properties;
import java.util.UUID;

/** Explicit desktop-network consent for one installed APK in the owned Web3 fixture. */
public final class FixtureNetworkSetup {
    private static void require(boolean value, String why) {
        if (!value) throw new AssertionError(why);
    }

    public static void main(String[] args) throws Exception {
        require(args.length == 3 && (args[0].equals("grant") || args[0].equals("clear")),
                "Pass grant|clear, exact fixture data root and installed package");
        System.loadLibrary("android_runtime");
        Path data = new java.io.File(Device.dataDir()).getCanonicalFile().toPath();
        require(data.equals(new java.io.File(args[1]).getCanonicalFile().toPath())
                && data.getFileName().toString().equals("data-web3"), "Wrong isolated Web3 profile");
        Properties state = Device.read(Device.stateFile());
        require(state != null && "true".equals(state.getProperty(Device.STATE_PROTECTED))
                && Device.alive(state, Device.BINDERD) && Device.alive(state, Device.SYSTEM_SERVER),
                "Live owner-authenticated fixture device required");
        android.system.Os.setenv("GESHER_BINDER", state.getProperty(Device.STATE_DEVICE), true);
        String root = System.getenv("ANDROID_ROOT");
        Main.bootstrap("fixture-network", root + "/build.prop", root + "/framework/framework-res.apk");
        require(Zygote.nativePrepareProtectedOperator(Device.pid(state, Device.BINDERD),
                Device.startTime(state, Device.BINDERD)), "Fixture network owner-shell admission failed");
        android.os.IBinder binder = ServiceManager.getService("package");
        require(binder != null && binder.getClass().getName().equals("android.os.BinderProxy"),
                "Actual remote installed package service required");
        IPackageManager packages = IPackageManager.Stub.asInterface(binder);
        String name = args[2];
        require(name.matches("[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+"),
                "Invalid installed fixture package name");
        PackageInfo installed = packages.getPackageInfo(name, PackageManager.GET_PERMISSIONS, 0);
        require(installed != null && name.equals(installed.packageName) && installed.applicationInfo != null
                && installed.applicationInfo.uid >= android.os.Process.FIRST_APPLICATION_UID
                && packages.getPackageUid(name, 0, 0) == installed.applicationInfo.uid
                && installed.requestedPermissions != null
                && Arrays.asList(installed.requestedPermissions).contains(Manifest.permission.INTERNET),
                "Current ordinary installed INTERNET subject required");
        GesherService.Client control = GesherService.Client.find();
        require(control != null, "Actual owner control service unavailable");
        Properties metadata = new Properties();
        metadata.load(new StringReader(control.publicShell(name)));
        String owner = UUID.fromString(metadata.getProperty("owner", "")).toString();
        require(name.equals(metadata.getProperty("package")), "Installed network subject changed");
        Path marker = data.resolve("system/package-enabled-owners").resolve(name);
        require(Files.isRegularFile(marker, LinkOption.NOFOLLOW_LINKS) && Files.size(marker) == 36
                && owner.equals(Files.readString(marker, StandardCharsets.US_ASCII)),
                "Service-authenticated installation differs from the fixture's existing owner marker");
        Path file = data.resolve("system/network-access.properties");
        Properties values = PrivateStateFile.read(file);
        String lan = name + ".lan", host = name + ".localhost";
        if (args[0].equals("grant")) {
            require(values == null || values.isEmpty(), "Fixture must not replace another network policy");
            // The actual owner control path stops/revokes the previous process
            // generation, commits these choices and restores launch admission.
            control.networkAccess(name, "lan-allow");
            require(owner.equals(Files.readString(marker, StandardCharsets.US_ASCII)), "Installation changed during LAN consent");
            control.networkAccess(name, "localhost-allow");
            Properties readback = PrivateStateFile.read(file);
            require(readback != null && readback.size() == 2 && owner.equals(readback.getProperty(lan))
                    && owner.equals(readback.getProperty(host)), "Explicit fixture network consent was not durable");
        } else if (values != null) {
            // An interrupted grant may have committed only its first choice.
            // Never clear another subject or an unrelated policy row.
            require(values.size() <= 2 && values.entrySet().stream().allMatch(entry ->
                    (lan.equals(entry.getKey()) || host.equals(entry.getKey())) && owner.equals(entry.getValue())),
                    "Cleanup may revoke only this fixture's exact consent rows");
            control.networkAccess(name, "lan-deny");
            require(owner.equals(Files.readString(marker, StandardCharsets.US_ASCII)), "Installation changed during LAN revocation");
            control.networkAccess(name, "localhost-deny");
            Properties readback = PrivateStateFile.read(file);
            require(readback != null && readback.isEmpty(), "Fixture network consent cleanup failed");
        }
        require(owner.equals(Files.readString(marker, StandardCharsets.US_ASCII)), "Installation changed during fixture consent");
        System.out.println("FixtureNetworkSetup " + args[0] + " UID " + installed.applicationInfo.uid
                + " package " + name + " installation " + owner + " LAN and PC localhost");
        System.out.flush();
        System.exit(0);
    }
}
