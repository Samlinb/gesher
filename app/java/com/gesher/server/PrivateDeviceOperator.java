/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.app.ActivityManager;
import android.app.IActivityTaskManager;
import android.content.Intent;
import android.content.pm.IPackageManager;
import android.content.pm.PackageInfo;
import android.os.Process;
import android.os.ServiceManager;
import android.os.SystemClock;
import com.gesher.app.Launcher;
import com.gesher.app.Main;
import com.gesher.app.window.WindowMode;
import com.gesher.net.ProxySetting;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/** Fixed installed service-created shell entry; never an application-selected main class. */
public final class PrivateDeviceOperator {
    private PrivateDeviceOperator() {}

    private static String field(String value) {
        return Base64.getEncoder().encodeToString(value.getBytes(java.nio.charset.StandardCharsets.UTF_8));
    }
    private static String packageName(String value) {
        if (value == null || value.length() > 255 ||
                !value.matches("[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+")) {
            throw new IllegalArgumentException("Invalid package name");
        }
        return value;
    }
    private static GesherService.Client service() throws Exception {
        long end = SystemClock.uptimeMillis() + 30_000;
        do {
            GesherService.Client result = GesherService.Client.find();
            if (result != null) return result;
            SystemClock.sleep(20);
        } while (SystemClock.uptimeMillis() < end);
        throw new IllegalStateException("Private Android service is unavailable");
    }
    private static IPackageManager packages() {
        IPackageManager result = IPackageManager.Stub.asInterface(ServiceManager.getService("package"));
        if (result == null) throw new IllegalStateException("Private package service is unavailable");
        return result;
    }
    private static String install(GesherService.Client service, List<String> paths, boolean explicit)
            throws Exception {
        return install(service, paths, explicit, null, null, null, false);
    }
    private static String install(GesherService.Client service, List<String> paths, boolean explicit,
            String confirmedPackage, String confirmedVersion, String confirmedDigest, boolean desktop)
            throws Exception {
        if (paths.isEmpty() || paths.size() > 128) throw new IllegalArgumentException("Invalid APK set");
        Path bundle = null;
        try {
            String source = paths.get(0);
            if (paths.size() > 1) {
                Path directory = Path.of(Device.dataDir(), "system", "private-operator-inputs");
                Files.createDirectories(directory);
                bundle = Files.createTempFile(directory, "package-", ".apks");
                try (ZipOutputStream archive = new ZipOutputStream(Files.newOutputStream(bundle))) {
                    for (int i = 0; i < paths.size(); ++i) {
                        Path input = Path.of(paths.get(i));
                        if (!Files.isRegularFile(input, LinkOption.NOFOLLOW_LINKS))
                            throw new IllegalArgumentException("APK source is not a regular file");
                        archive.putNextEntry(new ZipEntry("part-" + i + ".apk"));
                        try (var stream = Files.newInputStream(input, LinkOption.NOFOLLOW_LINKS)) {
                            stream.transferTo(archive);
                        }
                        archive.closeEntry();
                    }
                }
                source = bundle.toString();
            }
            String[] installed = confirmedPackage == null ? service.install(source, explicit)
                    : service.installConfirmed(source, confirmedPackage, Long.parseLong(confirmedVersion), confirmedDigest);
            if (installed == null || installed.length < 4) throw new IllegalStateException("Invalid install receipt");
            packageName(installed[0]);
            if (confirmedPackage != null && (!confirmedPackage.equals(installed[0]) || !confirmedVersion.equals(installed[3])))
                throw new IllegalStateException("Installed result differs from the confirmed package generation");
            // Public package metadata only. No log, CE path or secret is returned.
            System.out.println("installed\t" + installed[0] + "\t" + field(installed[1]) + "\t" + installed[3] + "\tdesktop=" + (desktop ? "1" : "0"));
            return installed[0];
        } finally { if (bundle != null) Files.deleteIfExists(bundle); }
    }
    private static int launch(GesherService.Client service, List<String> args) throws Exception {
        if (args.isEmpty()) throw new IllegalArgumentException("Missing launch target");
        String target = args.get(0);
        String pkg = Files.isRegularFile(Path.of(target), LinkOption.NOFOLLOW_LINKS)
                ? install(service, List.of(target), false) : packageName(target);
        String activity = null, shortcut = null, window = WindowMode.WINDOW, proxy = null;
        boolean wait = false, keep = true;
        Intent extras = new Intent();
        for (int i = 1; i < args.size(); ++i) {
            String option = args.get(i);
            switch (option) {
                case "--activity": activity = args.get(++i); break;
                case "--shortcut": shortcut = args.get(++i); break;
                case "--window": window = WindowMode.WINDOW; break;
                case "--hidden-window": window = WindowMode.HIDDEN; break;
                case "--headless": window = WindowMode.HEADLESS; keep = false; break;
                case "--keep-task": keep = true; break;
                case "--wait": wait = true; break;
                case "--detach": wait = false; break;
                case "--proxy":
                    proxy = ProxySetting.parse(args.get(++i));
                    if (proxy == null) throw new IllegalArgumentException("Invalid proxy setting");
                    break;
                case "--ez": {
                    String name = args.get(++i), value = args.get(++i);
                    if (!value.equals("true") && !value.equals("false"))
                        throw new IllegalArgumentException("Invalid boolean extra");
                    extras.putExtra(name, Boolean.parseBoolean(value));
                    break;
                }
                default: throw new IllegalArgumentException("Unsupported private launch option: " + option);
            }
        }
        if (shortcut != null && (activity != null || extras.getExtras() != null))
            throw new IllegalArgumentException("Shortcut and activity overrides cannot be combined");
        PackageInfo installed = packages().getPackageInfo(pkg, 0L, 0);
        if (installed == null) {
            // Fixed public outcomes only. Private diagnostics stay on stderr.
            System.out.println("launch-failed\tmissing-package");
            throw new IllegalArgumentException("Package is not installed");
        }
        service.setWindowMode(pkg, window);
        service.setProxy(pkg, proxy);
        GesherService.LaunchResult launch;
        if (shortcut != null) launch = service.startShortcutAndWait(pkg, shortcut);
        else {
            Intent intent = Launcher.launchIntent(packages(), pkg, activity);
            if (activity == null) intent.addFlags(Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED);
            intent.putExtras(extras);
            launch = service.startActivityAndWait(intent);
        }
        if (launch == null || launch.result.result < ActivityManager.START_SUCCESS || launch.result.timeout ||
                launch.taskId < 0 || launch.exitReceipt == null) {
            System.out.println("launch-failed\tnot-ready");
            throw new IllegalStateException("Private activity did not become ready");
        }
        if (!keep) {
            IActivityTaskManager tasks = IActivityTaskManager.Stub.asInterface(ServiceManager.getService("activity_task"));
            if (tasks == null || !tasks.removeTask(launch.taskId))
                throw new IllegalStateException("Headless launch task could not be removed");
        }
        System.out.println("launched\t" + pkg + "\t" + launch.taskId);
        if (!wait) return 0;
        for (;;) {
            GesherService.LaunchExit exit = service.launchExit(launch.exitReceipt);
            if (exit.hasExitCode) {
                System.out.println("exited\t" + pkg + "\t" + exit.exitCode);
                return exit.exitCode;
            }
            if (exit.state == GesherService.EXIT_UNAVAILABLE)
                throw new IllegalStateException("Launched process identity is no longer available");
            SystemClock.sleep(100);
        }
    }
    public static void main(String[] arguments) {
        int result = 1;
        try {
            if (arguments.length < 1 || arguments.length > 129) throw new IllegalArgumentException("Invalid command");
            String root = System.getenv("ANDROID_ROOT");
            if (root == null) throw new IllegalStateException("Missing private runtime root");
            java.io.PrintStream desktopOutput = System.out;
            System.setOut(System.err);
            try { Main.bootstrap("gesher-private-device", root + "/build.prop", root + "/framework/framework-res.apk"); }
            finally { System.setOut(desktopOutput); }
            if (!ProtectedRuntime.enabled() || Process.myUid() != Process.SHELL_UID)
                throw new SecurityException("Private operator requires service-created shell admission");
            int operation = Integer.parseInt(arguments[0]);
            List<String> args = new ArrayList<>(Arrays.asList(arguments).subList(1, arguments.length));
            GesherService.Client service = service();
            switch (operation) {
                case 1: case 2:
                    if (!args.isEmpty()) throw new IllegalArgumentException("Unexpected status arguments");
                    System.out.println(service.status()); result = 0; break;
                case 3:
                    if (!args.isEmpty()) throw new IllegalArgumentException("Unexpected list arguments");
                    for (Object object : packages().getInstalledPackages(0L, 0).getList()) {
                        PackageInfo pkg = (PackageInfo) object;
                        System.out.println("package\t" + pkg.packageName + "\t" + pkg.getLongVersionCode());
                    }
                    result = 0; break;
                case 4: {
                    boolean desktop = args.remove("--desktop-shortcut");
                    String confirmedPackage = null, confirmedVersion = null, confirmedDigest = null;
                    int confirmation = args.indexOf("--confirmed");
                    if (confirmation >= 0) {
                        if (confirmation != 1 || args.size() != 5) throw new IllegalArgumentException("Invalid install confirmation");
                        confirmedPackage = packageName(args.get(2)); confirmedVersion = args.get(3); confirmedDigest = args.get(4);
                        long version = Long.parseLong(confirmedVersion);
                        if (version < 0 || !Long.toString(version).equals(confirmedVersion) || !confirmedDigest.matches("[0-9a-f]{64}"))
                            throw new IllegalArgumentException("Invalid confirmed package generation");
                        args = new ArrayList<>(args.subList(0, 1));
                    }
                    install(service, args, true, confirmedPackage, confirmedVersion, confirmedDigest, desktop); result = 0; break;
                }
                case 5: result = launch(service, args); break;
                case 6:
                    if (args.size() != 1) throw new IllegalArgumentException("Missing uninstall package");
                    result = service.uninstall(packageName(args.get(0))) ? 0 : 2;
                    break;
                case 7:
                    if (args.size() != 1) throw new IllegalArgumentException("Missing clear-data package");
                    service.privateData("clear", packageName(args.get(0))); result = 0; break;
                case 8: {
                    if (args.size() != 1) throw new IllegalArgumentException("Missing backup package");
                    String pkg = packageName(args.get(0));
                    String snapshot = service.privateData("snapshot", pkg);
                    try (var input = Files.newInputStream(Path.of(snapshot), LinkOption.NOFOLLOW_LINKS);
                         var output = new FileOutputStream(FileDescriptor.out)) {
                        input.transferTo(output);
                        output.flush();
                    } finally { service.privateData("finish-snapshot", snapshot); }
                    result = 0; break;
                }
                case 9:
                    if (!args.isEmpty()) throw new IllegalArgumentException("Unexpected shutdown arguments");
                    service.shutdown("explicit private desktop shutdown"); result = 0; break;
                case 10: result = Launcher.runAttachedPrivateDevice(args.toArray(String[]::new)); break;
                case 11:
                    if (args.size() != 1) throw new IllegalArgumentException("Missing public package name");
                    System.out.print(service.publicShell(args.get(0).startsWith("@") ? args.get(0) : packageName(args.get(0)))); result = 0; break;
                case 15: {
                    if (args.size() != 1) throw new IllegalArgumentException("Missing isolation package name");
                    String name = packageName(args.get(0));
                    System.out.println("app-isolation\t" + name + "\t" + service.appIsolation(name, "status"));
                    result = 0; break;
                }
                case 16: {
                    if (args.size() != 1) throw new IllegalArgumentException("Expected one device admin package");
                    boolean active;
                    try {
                        active = service.deviceAdmin(packageName(args.get(0)), false);
                    } catch (UnsupportedOperationException unavailable) {
                        result = 4; break; // Same unavailable-service status as Launcher.deviceAdmin.
                    }
                    System.out.println("device-admin\t" + (active ? "active" : "inactive"));
                    result = 0; break;
                }
                default: throw new IllegalArgumentException("Unknown private command");
            }
        } catch (Throwable failure) {
            // Diagnostic details stay in the private stderr log. The desktop
            // reply is a status, never an application's private log stream.
            System.err.println("Private device operation failed: " + failure);
        }
        System.out.flush();
        System.exit(result);
    }
}
