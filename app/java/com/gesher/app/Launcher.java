/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.app;

import android.app.ActivityManager;
import android.app.ActivityOptions;
import android.app.ActivityTaskManager;
import android.app.GesherAppProcess;
import android.app.IActivityManager;
import android.app.IActivityTaskManager;
import android.app.WaitResult;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.IPackageManager;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.net.Uri;
import android.os.ServiceManager;
import android.os.SystemClock;

import com.gesher.app.shell.AppShell;
import static com.gesher.app.locale.UiText.text;
import com.gesher.app.window.WindowMode;
import com.gesher.net.ProxySetting;
import com.gesher.server.Device;
import com.gesher.server.GesherService;
import com.gesher.server.MobileDataCommands;
import com.gesher.server.SpellCheckerCommands;
import com.gesher.server.SystemServer;
import com.gesher.server.Zygote;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Properties;

/**
 * {@code gesher-app}'s commands on the user's Gesher device (ADR 0026): one system server
 * shared by every launch, with installed packages and app processes it starts itself.
 *
 * <pre>
 *   Launcher [--build-prop FILE] [--framework-res FILE] COMMAND
 *     launch APK|PACKAGE [--activity CLASS] [--ez KEY true|false]...
 *            [--proxy host:port|socks5://host:port|direct|windows]
 *            [--window | --hidden-window | --headless [--keep-task]] [--detach | --wait]
 *                       install or update the APK, start its launcher activity through the
 *                       system server (am start -W) and show the app's output until the
 *                       app's process ends (--wait, the default). --detach: return once the
 *                       activity has started (its first frame drawn, or idle), exit code 0, and
 *                       leave the app running: what gesher-launch asks for
 *                       ($GESHER_LAUNCH_DETACH=1) when nobody reads the output (a Start menu
 *                       shortcut, a double-clicked .apk). Its windows are Win32 windows (--window, the
 *                       default, or $GESHER_APP_WINDOW): the app runs until they are
 *                       closed. --hidden-window: the same, never shown (tests read them
 *                       back). --headless: no windows; once the activity is idle its task
 *                       is removed (with --keep-task it runs until it finishes).
 *                       --proxy: the app's HTTP or SOCKS5 proxy for this launch (its next process)
 *     windows PACKAGE separate|shared
 *                       Whether the app's tasks are windows of their own, or share one
 *                       window (the default; ADR 0088), from the app's next start.
 *     keys PACKAGE touch [ANCHOR_X ANCHOR_Y RADIUS] | keys PACKAGE keys
 *                       The app's arrow keys as a touch joystick (percent of the window:
 *                       the anchor, default 20 75, and the radius of its shorter side,
 *                       default 12), or as DPAD keys (the default), from the app's next
 *                       start (docs/input.md).
 *     special-access PACKAGE [OP allow|deny]
 *                       (run by the Control Center) the installed app's special access
 *                       switches (All files access, Display over other apps...: the app-ops
 *                       Android's Settings shows for an app requesting them), one
 *                       "special-access TAB op TAB allowed|denied" line each; with OP, the
 *                       user's choice for that switch (com.gesher.server.SpecialAccess);
 *                       exits 3 without starting a device that is not running
 *     settings-closed TOKEN...
 *                       (run by the Control Center) the app details it showed for these
 *                       Settings requests closed: their apps get their results
 *     proxy [[PACKAGE] host:port|socks5://host:port|direct|windows]
 *                       Gesher's own proxy, over Windows' settings: for every app, or for
 *                       one package (windows: Windows' settings for it); no argument
 *                       shows them. App processes started from now on use it
 *     install APK [--desktop-shortcut]
 *                       install or update the package; --desktop-shortcut (gesher-launch's
 *                       install confirmation, when the user checks it): also a shortcut on
 *                       the user's desktop (AppShell.createDesktopLinkQuietly; not in portable
 *                       Gesher or with GESHER_SHORTCUTS=0)
 *     view PACKAGE URL  (run by an app's URL protocol, docs/installer.md) start the package's
 *                       activity for URL (ACTION_VIEW, BROWSABLE) in its task: an OAuth
 *                       redirect the Windows browser opened comes back to the app
 *     uninstall PACKAGE
 *     list              the installed packages (IPackageManager.getInstalledPackages)
 *     status            the device: its processes
 *     start             start the device (if it is not running)
 *     shutdown          stop the device: its app processes, the system server,
 *                       servicemanager and binderd
 *     shutdown-standalone
 *                       (installer maintenance) retire an existing desktop runtime
 *                       only when no independent standalone app is using its owner
 *     toast-activated   (run by COM) a click on an app's toast, given to the device
 *     apk-icon APK      (run by the .apk icon handler, gesher_shellext.dll) draw the APK's
 *                       app icon for Explorer without installing it (AppShell.apkIcon)
 *     apk-info APK OUT [SNAPSHOT_DIR]  (run by gesher-launch before it asks to install an APK opened from
 *                       Explorer) the APK's package, version, label and icon, and the
 *                       installed version, written to OUT as key=value lines, without
 *                       installing it (AppShell.apkInfo)
 * </pre>
 *
 * Every command but shutdown, status, apk-icon and apk-info starts the device if it does not run: binderd,
 * servicemanager and the system server ({@code --persistent}), detached (no console
 * window: they outlive the console), with a binder device of their own; it stops when shut
 * down, or after {@code $GESHER_IDLE_TIMEOUT} seconds (default 600) with no app in use (an
 * activity or a foreground service; ActivityTaskManagerService.idleSince).
 * Launchers find it through {@link Device}'s state file, under a mutex, and clean up after
 * a device whose system server is gone.
 */
public final class Launcher {
    static final String TAG = "gesher-app";
    /** How long a launcher waits for a starting system server's services. */
    private static final long READY_TIMEOUT_MS = 300_000;
    /**
     * Set by gesher-launch (compat/shell/gesher_launch.cc) when it has no output handles to
     * pass on: {@code launch} returns once the activity has started (as {@code --detach}).
     */
    static final String DETACH_ENV = "GESHER_LAUNCH_DETACH";
    /** {@link #DETACH_ENV} as this process got it (it is not handed on to the device). */
    private static boolean sDetachRequested;
    private static boolean sAttachedPrivateDevice;

    /** Fixed service-created operator only; this never creates a legacy device. */
    public static int runAttachedPrivateDevice(String[] arguments) throws Exception {
        if (!com.gesher.server.ProtectedRuntime.enabled()
                || android.os.Process.myUid() != android.os.Process.SHELL_UID
                || arguments.length == 0) throw new SecurityException("Private operator admission required");
        if (!java.util.Set.of("proxy", "windows", "special-access", "device-admin", "accounts",
                "settings-closed", "settings-shown", "spell-checker", "mobile-data", "app-isolation",
                "view", "toast-activated", "network-access", "desktop-settings").contains(arguments[0])) {
            throw new IllegalArgumentException("Unsupported private device command");
        }
        sAttachedPrivateDevice = true;
        try { return run(arguments); }
        finally { sAttachedPrivateDevice = false; }
    }

    /**
     * Set by gesher-launch and the Control Center for gesher-app.ps1. PowerShell passes
     * the Unicode path as --launch-error-file, after the main class, so it crosses the
     * VM's wide-argument adapter rather than the narrow CRT environment. The option is
     * not among the VM arguments copied to a newly started device.
     */
    static final String ERROR_FILE_ENV = "GESHER_LAUNCH_ERROR_FILE";
    /** The caller-owned file receives the failure reason as UTF-8. */
    private static String sErrorFile;

    /**
     * The launch intent, as a launcher makes it: MAIN/LAUNCHER for {@code requested}, or,
     * without one, for the activity {@link #launchComponent} chooses (Google's MAIN/INFO
     * "Google" entry, not its earlier "Voice Search" alias). With nothing to choose, the
     * package alone, so the system server reports that nothing resolves.
     */
    public static Intent launchIntent(IPackageManager pm, String pkg, String requested)
            throws android.os.RemoteException {
        Intent intent = new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        if (requested != null) {
            String cls = requested.startsWith(".") ? pkg + requested
                    : requested.indexOf('.') < 0 ? pkg + "." + requested : requested;
            return intent.setComponent(new ComponentName(pkg, cls));
        }
        ComponentName launch = launchComponent(pm, pkg);
        return launch != null ? intent.setComponent(launch) : intent.setPackage(pkg);
    }

    /**
     * The activity PackageManager.getLaunchIntentForPackage starts: the first MAIN/INFO
     * match, else the first MAIN/LAUNCHER one; null when neither resolves.
     */
    public static ComponentName launchComponent(IPackageManager pm, String pkg)
            throws android.os.RemoteException {
        for (String category : new String[] {Intent.CATEGORY_INFO, Intent.CATEGORY_LAUNCHER}) {
            Intent query = new Intent(Intent.ACTION_MAIN).addCategory(category).setPackage(pkg);
            List<ResolveInfo> found = pm.queryIntentActivities(query, null, 0L, 0).getList();
            if (found != null && !found.isEmpty() && found.get(0).activityInfo != null) {
                ActivityInfo a = found.get(0).activityInfo;
                return new ComponentName(a.packageName, a.name);
            }
        }
        return null;
    }

    private Launcher() {
    }

    /**
     * The failure as a user can act on it, for the installer's refusals
     * (com.gesher.server.Installer's INSTALL_FAILED_* codes); null for others.
     */
    static String describeFailure(Throwable t) {
        for (Throwable c = t; c != null; c = c.getCause()) {
            String m = c.getMessage();
            if (m == null) continue;
            int at = m.indexOf("INSTALL_FAILED_");
            if (at < 0) continue;
            m = m.substring(at);
            int colon = m.indexOf(':');
            String code = colon < 0 ? m.trim() : m.substring(0, colon).trim();
            String detail = colon < 0 ? "" : m.substring(colon + 1).trim();
            switch (code) {
                case "INSTALL_FAILED_UPDATE_INCOMPATIBLE":
                    return text("install_update_incompatible", detail);
                case "INSTALL_FAILED_BAD_SIGNATURE":
                    return text("install_bad_signature", detail);
                case "INSTALL_FAILED_BAD_SPLIT_SIGNATURE":
                    return text("install_bad_split_signature", detail);
                case "INSTALL_FAILED_MISSING_SPLIT":
                    return text("install_missing_split", detail);
                case "INSTALL_FAILED_NO_MATCHING_ABIS": {
                    // Installer includes the filename and ZIP entry ABI names in its
                    // diagnostic. Either can contain our delimiters: translate the
                    // structured form only when the boundary is unambiguous.
                    String marker = " has native code only for ";
                    int hasNative = detail.indexOf(marker);
                    int supported = detail.lastIndexOf("; Gesher runs ");
                    if (hasNative > 0 && hasNative == detail.lastIndexOf(marker)
                            && supported > hasNative + marker.length()) {
                        String name = detail.substring(0, hasNative);
                        String abis = detail.substring(hasNative + marker.length(), supported);
                        if (abis.matches("[A-Za-z0-9_-]+(?:, [A-Za-z0-9_-]+)*")) {
                            return text("install_no_matching_abis", name, abis);
                        }
                    }
                    // A missing or unfamiliar detail does not establish a filename,
                    // an ABI, or its bitness. Preserve it without inventing any.
                    return text("install_no_matching_abis_details", detail.isEmpty() ? code : detail);
                }
                case "INSTALL_FAILED_BAD_DEX_METADATA":
                    // Its text already says what is wrong.
                    return detail.isEmpty() ? code : detail;
                default:
                    // Others name only the package or file: the code says what failed.
                    return m.trim();
            }
        }
        return null;
    }

    /** Writes the failure for gesher-launch or the Control Center to show; best effort. */
    private static void reportFailure(String message) {
        if (sErrorFile == null || sErrorFile.isEmpty() || message == null) return;
        try {
            Files.write(new File(sErrorFile).toPath(), message.getBytes(StandardCharsets.UTF_8));
        } catch (Throwable ignored) {
            // The message box is a convenience; the failure is on stderr already.
        }
    }

    private static void log(String message) {
        Main.log(message);
    }

    public static void main(String[] args) {
        int code;
        try {
            // The trusted host launcher is the shell, not an Android application.
            android.system.Os.setenv("GESHER_BINDER_UID", "2000", true);
            // gesher-launch's request is this launcher's only: a device this launcher
            // starts must not inherit it.
            sDetachRequested = "1".equals(System.getenv(DETACH_ENV));
            if (sDetachRequested) android.system.Os.unsetenv(DETACH_ENV);
            android.system.Os.unsetenv(ERROR_FILE_ENV);
            code = run(args);
        } catch (Throwable t) {
            System.out.flush();
            String message = describeFailure(t);
            System.err.println(TAG + ": " + (message != null ? message : text("failed", t)));
            t.printStackTrace();
            reportFailure(message != null ? message
                    : t.getMessage() != null ? t.getMessage() : String.valueOf(t));
            code = 1;
        }
        System.out.flush();
        System.err.flush();
        System.exit(code);
    }

    private static int run(String[] args) throws Exception {
        String buildProp = null;
        String frameworkRes = null;
        int i = 0;
        for (; i < args.length && args[i].startsWith("--"); i++) {
            switch (args[i]) {
                case "--build-prop": buildProp = args[++i]; break;
                case "--framework-res": frameworkRes = args[++i]; break;
                case "--launch-error-file": sErrorFile = args[++i]; break;
                default: return usage();
            }
        }
        if (i >= args.length) return usage();
        String command = args[i++];
        List<String> rest = new ArrayList<>();
        for (; i < args.length; i++) rest.add(args[i]);

        String androidRoot = System.getenv("ANDROID_ROOT");
        if (androidRoot == null || androidRoot.isEmpty()) androidRoot = "/system";
        if (buildProp == null) buildProp = androidRoot + "/build.prop";
        if (frameworkRes == null) frameworkRes = androidRoot + "/framework/framework-res.apk";
        // The service-created private operator has already bootstrapped this
        // process. In particular, its main Looper must not be prepared twice.
        if (!sAttachedPrivateDevice) Main.bootstrap(TAG, buildProp, frameworkRes);

        switch (command) {
            case "network-access": {
                if (rest.size() < 1 || rest.size() > 2) return usage();
                ensureDevice(true);
                System.out.println("network-access\t" + rest.get(0) + "\t" +
                        gesher().networkAccess(rest.get(0), rest.size() == 1 ? "status" : rest.get(1)));
                return 0;
            }
            case "launch": return launch(rest, false, buildProp, frameworkRes);
            case "launch-scoped": return launch(rest, true, buildProp, frameworkRes);
            case "cohost-owner": {
                if (!protectedRequested() || !rest.isEmpty()) return usage();
                ensureCohostOwner();
                return 0;
            }
            case "launch-cohost": {
                if (!protectedRequested() || rest.isEmpty()) return usage();
                return launchCohost(rest);
            }
            case "protected-launch": {
                if (rest.size() != 1) return usage();
                com.gesher.server.ProtectedRuntime.launch(rest.get(0));
                return 0;
            }
            case "install": {
                boolean desktopShortcut = rest.remove("--desktop-shortcut");
                String confirmedPackage = null;
                String confirmedVersion = null;
                String confirmedInputs = null;
                if (rest.size() == 5 && "--confirmed".equals(rest.get(1))) {
                    confirmedPackage = rest.get(2);
                    confirmedVersion = rest.get(3);
                    confirmedInputs = rest.get(4);
                } else if (rest.size() != 1) {
                    return usage();
                }
                ensureDevice(true);
                String pkg = install(gesher(), rest.get(0), true, confirmedPackage, confirmedVersion,
                        confirmedInputs);
                // Asked for by the user (gesher-launch's install confirmation): a failure is
                // printed, but the package is installed all the same.
                if (desktopShortcut) AppShell.createDesktopLinkQuietly(pkg);
                return 0;
            }
            case "uninstall": {
                if (rest.size() != 1) return usage();
                ensureDevice(true);
                // Its Start menu shortcut (and the desktop shortcut the user asked for) and
                // URL protocols, recorded in its data directory, which goes too.
                Properties shortcut = AppShell.shortcutOf(rest.get(0));
                Properties protocols = AppShell.urlProtocolsOf(rest.get(0));
                boolean removed = gesher().uninstall(rest.get(0));
                log(text(removed ? "uninstalled" : "not_installed", rest.get(0)));
                if (removed) {
                    AppShell.unregisterQuietly(rest.get(0), shortcut);
                    AppShell.unregisterUrlProtocolsQuietly(rest.get(0), protocols);
                }
                return removed ? 0 : 1;
            }
            case "list": return list();
            case "desktop-settings": {
                if (rest.size() < 2 || rest.size() > 3) return usage();
                if (!java.util.Set.of("camera", "storage").contains(rest.get(0))) return usage();
                gesher().privateData("desktop-" + rest.get(0), String.join("|", rest.subList(1, rest.size())));
                return 0;
            }
            case "proxy": return proxy(rest);
            case "spell-checker":
                ensureDevice(true);
                return SpellCheckerCommands.run(rest);
            case "mobile-data":
                ensureDevice(true);
                return MobileDataCommands.run(rest);
            case "windows": return windows(rest);
            case "app-isolation": {
                if (rest.isEmpty() || rest.size() > 2) return usage();
                String operation = rest.size() == 1 ? "status" : rest.get(1);
                if (!List.of("status", "isolated", "unisolated").contains(operation)) return usage();
                ensureDevice(true);
                String state = gesher().appIsolation(rest.get(0), operation);
                System.out.println("app-isolation\t" + rest.get(0) + "\t" + state);
                return "cancelled".equals(state) ? 1223 : 0;
            }
            case "keys": return keys(rest);
            case "special-access": return specialAccess(rest);
            case "device-admin": return deviceAdmin(rest);
            case "accounts": return accounts(rest);
            case "settings-closed": return settingsClosed(rest, false);
            case "settings-shown": return settingsClosed(rest, true);
            case "view": {
                if (rest.size() != 2) return usage();
                return view(rest.get(0), rest.get(1));
            }
            case "start": {
                ensureDevice(true);
                log(gesher().status());
                return 0;
            }
            case "status": {
                if (ensureDevice(false) == null) {
                    log(text("no_device"));
                    return 0;
                }
                log(gesher().status());
                return 0;
            }
            case "sync-shortcuts": return syncShortcuts();
            case "shutdown": return shutdown();
            case "shutdown-standalone": {
                if (!rest.isEmpty() || sAttachedPrivateDevice) return usage();
                return shutdownStandalone();
            }
            case "toast-activated": return toastActivated();
            case "apk-icon": {
                // Not on the device: the APK is read here, not installed.
                if (rest.size() != 1) return usage();
                return AppShell.apkIcon(new File(rest.get(0)));
            }
            case "apk-info": {
                // Not on the device either: gesher-launch asks before it installs anything.
                if (rest.size() != 2 && rest.size() != 3) return usage();
                File apk = new File(rest.get(0));
                if (!apk.isFile()) throw new IllegalArgumentException(text("no_file", rest.get(0)));
                File snapshot = rest.size() == 3 ? new File(rest.get(2)) : null;
                AppShell.apkInfo(apk, new File(rest.get(1)), snapshot);
                return 0;
            }
            default: return usage();
        }
    }

    private static int launchCohost(List<String> arguments) throws Exception {
        File apk = new File(arguments.get(0)).getAbsoluteFile();
        if (!apk.isFile()) throw new IllegalArgumentException(text("no_file", apk));
        String data = null;
        List<String> options = new ArrayList<>();
        for (int i = 1; i < arguments.size(); ++i) {
            String option = arguments.get(i);
            if ("--system-server".equals(option)) return usage();
            if ("--data-dir".equals(option)) {
                if (++i >= arguments.size()) return usage();
                String path = arguments.get(i);
                if (path.startsWith("\\\\") || path.startsWith("//")
                        || path.length() > 2 && path.charAt(1) == ':') {
                    path = Zygote.fromWindowsPath(path);
                }
                data = new File(path).getAbsolutePath();
            } else {
                options.add(option);
                int values = switch (option) {
                    case "--activity", "--build-prop", "--framework-res", "--display" -> 1;
                    case "--ez" -> 2;
                    default -> 0;
                };
                while (values-- > 0) {
                    if (++i >= arguments.size()) return usage();
                    options.add(arguments.get(i));
                }
            }
        }
        ensureCohostOwner();
        return com.gesher.server.CohostOwnerService.launch(apk.getPath(), data, options);
    }

    /**
     * {@code toast-activated [-Embedding]}: what COM runs for Gesher's toast activator when
     * no Gesher process serves it (the installer's LocalServer32; hwsvc2, ADR 0051): a click
     * on an app's toast after the device stopped. Serves the activator for that one
     * activation, then starts the device (if it does not run) and hands it the click, which
     * sends the notification's content (or action) intent.
     */
    private static int toastActivated() throws Exception {
        int hr = com.gesher.server.WindowsHost.registerToastActivator(true);
        if (hr != 0) {
            log(text("toast_not_registered", String.format("0x%08x", hr)));
            return 1;
        }
        log(text("toast_serving", com.gesher.server.WindowsHost.TOAST_ACTIVATOR_CLSID));
        String[] a = com.gesher.server.WindowsHost.waitActivation(60_000);
        com.gesher.server.WindowsHost.revokeToastActivator();
        if (a == null) {
            log(text("toast_timeout"));
            return 1;
        }
        log(text("toast_click", a[0], a[3]));
        ensureDevice(true);
        gesher().toastActivated(a[0], a[3]);
        log(text("toast_sent"));
        return 0;
    }

    /**
     * {@code proxy [[PACKAGE] host:port|socks5://host:port|direct|windows]}: Gesher's own proxy for every app,
     * or for one package, over Windows' settings (com.gesher.net.ProxySetting); no
     * argument shows the saved settings. App processes started from now on use it.
     */
    private static int proxy(List<String> args) throws Exception {
        if (args.size() > 2) return usage();
        if (args.isEmpty()) {
            Properties p = ProxySetting.load();
            if (p.isEmpty()) log(text("proxy_windows"));
            for (String key : new java.util.TreeSet<>(p.stringPropertyNames())) {
                log((key.equals("proxy") ? text("every_app") : key.substring(6)) + ": "
                        + p.getProperty(key));
            }
            return 0;
        }
        String pkg = args.size() == 2 ? args.get(0) : null;
        String value = ProxySetting.parse(args.get(args.size() - 1));
        if (value == null) {
            log(text("proxy_invalid", args.get(args.size() - 1)));
            return usage();
        }
        ProxySetting.save(pkg, value);
        log(text("proxy_saved", pkg == null ? text("every_app") : pkg, value));
        return 0;
    }

    /**
     * {@code windows PACKAGE separate|shared}: whether the app's tasks are windows of their
     * own or share one (the default; ADR 0088), from its next start.
     */
    private static int windows(List<String> args) throws Exception {
        if (args.size() != 2) return usage();
        String pkg = args.get(0);
        boolean separate;
        switch (args.get(1)) {
            case "separate": separate = true; break;
            case "shared": separate = false; break;
            default: return usage();
        }
        com.gesher.app.window.AppWindows.save(pkg, separate);
        log(text(separate ? "windows_separate_saved" : "windows_shared_saved", pkg));
        return 0;
    }

    /**
     * {@code keys PACKAGE touch [ANCHOR_X ANCHOR_Y RADIUS]|keys}: the app's arrow keys as a
     * touch joystick, or as DPAD keys (the default), saved for the app's next start.
     */
    private static int keys(List<String> args) throws Exception {
        if (args.size() < 2) return usage();
        String pkg = args.get(0);
        com.gesher.app.input.ArrowTouchSetting.Value value;
        if ("keys".equals(args.get(1)) && args.size() == 2) {
            value = new com.gesher.app.input.ArrowTouchSetting.Value(false, 0, 0, 0);
        } else if ("touch".equals(args.get(1)) && (args.size() == 2 || args.size() == 5)) {
            int x = com.gesher.app.input.ArrowTouchSetting.DEFAULT_ANCHOR_X;
            int y = com.gesher.app.input.ArrowTouchSetting.DEFAULT_ANCHOR_Y;
            int r = com.gesher.app.input.ArrowTouchSetting.DEFAULT_RADIUS;
            if (args.size() == 5) {
                try {
                    x = Integer.parseInt(args.get(2));
                    y = Integer.parseInt(args.get(3));
                    r = Integer.parseInt(args.get(4));
                } catch (NumberFormatException e) {
                    return usage();
                }
                if (!com.gesher.app.input.ArrowTouchSetting.Value.valid(x, y, r)) return usage();
            }
            value = new com.gesher.app.input.ArrowTouchSetting.Value(true, x, y, r);
        } else {
            return usage();
        }
        com.gesher.app.input.ArrowTouchSetting.save(pkg, value);
        log(value.enabled ? text("keys_touch_saved", pkg, value.anchorX, value.anchorY, value.radius)
                : text("keys_dpad_saved", pkg));
        return 0;
    }

    /**
     * {@code special-access PACKAGE [OP allow|deny]}: the app's special access switches, or
     * the user's choice for one (the Control Center's App info). One line per switch on
     * standard output: {@code special-access}, the op's public name and {@code allowed} or
     * {@code denied}, separated by tabs. The device checks the package and the op.
     */
    private static int deviceAdmin(List<String> args) throws Exception {
        if (args.size() != 1 && (args.size() != 2 || !"revoke".equals(args.get(1)))) return usage();
        if (ensureDevice(false) == null) return 3;
        try {
            boolean active = gesher().deviceAdmin(args.get(0), args.size() == 2);
            System.out.println("device-admin\t" + (active ? "active" : "inactive"));
            return 0;
        } catch (UnsupportedOperationException unavailable) {
            log(unavailable.getMessage()); return 4;
        } catch (IllegalArgumentException | IllegalStateException | SecurityException failure) {
            log(failure.getMessage()); return 1;
        }
    }

    private static int specialAccess(List<String> args) throws Exception {
        if (args.size() != 1 && args.size() != 3 && args.size() < 6) return usage();
        if (args.size() >= 3 && !"allow".equals(args.get(2)) && !"deny".equals(args.get(2))) {
            return usage();
        }
        // The Control Center asks while it shows an app's details: it never waits for a
        // device to start (an app's request means the device is running).
        if (ensureDevice(false) == null) {
            log(text("no_device"));
            return 3;
        }
        return specialAccess(gesher(), args, System.out);
    }

    /**
     * The device's part of {@code special-access}: 0 and the rows; 1 when the device refuses
     * the request (its message logged); 4 when the running device predates the command.
     */
    static int specialAccess(GesherService.Client gesher, List<String> args,
            java.io.PrintStream out) throws Exception {
        String[] rows;
        try {
            boolean visit = args.size() >= 6;
            rows = args.size() == 1 ? gesher.specialAccess(args.get(0))
                    : new String[] {gesher.setSpecialAccess(args.get(0), args.get(1),
                            "allow".equals(args.get(2)), visit ? Integer.parseInt(args.get(3)) : 0,
                            visit ? Long.parseLong(args.get(4)) : 0,
                            visit ? args.subList(5, args.size()).toArray(new String[0]) : new String[0])};
        } catch (UnsupportedOperationException e) {
            log(e.getMessage());
            return 4;
        } catch (IllegalArgumentException | IllegalStateException | SecurityException e) {
            log(e.getMessage());
            return 1;
        }
        for (String row : rows) out.println("special-access\t" + row);
        out.flush();
        return 0;
    }

    /**
     * {@code accounts [list | remove TYPE NAME]}: lists saved accounts ({@code account TAB type
     * TAB name}) or removes one on explicit host request.
     */
    private static int accounts(List<String> args) throws Exception {
        boolean list = args.isEmpty() || (args.size() == 1 && ("list".equals(args.get(0)) || "list-encoded".equals(args.get(0))));
        boolean remove = args.size() == 3 && ("remove".equals(args.get(0)) || "remove-encoded".equals(args.get(0)));
        if (!list && !remove) return usage();
        ensureDevice(true);
        return accounts(gesher(), args, System.out);
    }

    static int accounts(GesherService.Client gesher, List<String> args,
            java.io.PrintStream out) throws Exception {
        try {
            if (args.size() == 3 && ("remove".equals(args.get(0)) || "remove-encoded".equals(args.get(0)))) {
                boolean encoded = "remove-encoded".equals(args.get(0));
                String type = encoded ? decodeAccountField(args.get(1)) : args.get(1);
                String name = encoded ? decodeAccountField(args.get(2)) : args.get(2);
                if (!gesher.removeAccount(type, name)) {
                    log(text("account_not_found", name));
                    return 1;
                }
                out.println("account-removed");
                out.flush();
                return 0;
            }
            boolean encoded = args.size() == 1 && "list-encoded".equals(args.get(0));
            for (String row : gesher.listAccounts()) {
                if (encoded) out.println("account64\t" + row);
                else {
                    String[] fields = row.split("\\t", -1);
                    if (fields.length != 2) throw new IllegalStateException("Invalid account row");
                    out.println("account\t" + decodeAccountField(fields[0]) + "\t" + decodeAccountField(fields[1]));
                }
            }
            out.flush();
            return 0;
        } catch (UnsupportedOperationException e) {
            log(e.getMessage());
            return 4;
        } catch (IllegalArgumentException | IllegalStateException | SecurityException e) {
            log(e.getMessage());
            return 1;
        }
    }

    /** Internal panel transport is ASCII so Windows console code pages cannot change identity. */
    private static String decodeAccountField(String value) {
        try {
            return java.nio.charset.StandardCharsets.UTF_8.newDecoder()
                    .onMalformedInput(java.nio.charset.CodingErrorAction.REPORT)
                    .onUnmappableCharacter(java.nio.charset.CodingErrorAction.REPORT)
                    .decode(java.nio.ByteBuffer.wrap(java.util.Base64.getDecoder().decode(value))).toString();
        } catch (java.nio.charset.CharacterCodingException e) {
            throw new IllegalArgumentException("Invalid account encoding", e);
        }
    }

    /**
     * {@code settings-closed TOKEN...}: (run by the Control Center) the app details it showed
     * for these Settings requests closed, so the apps that asked get their results
     * (com.gesher.server.SettingsResults). Never starts a device.
     */
    private static int settingsClosed(List<String> args, boolean shown) throws Exception {
        if (args.isEmpty()) return usage();
        boolean visit = shown || !args.get(0).matches("[0-9a-f]{32}");
        if (visit && args.size() < 3) return usage();
        int pid;
        long startedAt;
        try {
            pid = visit ? Integer.parseInt(args.get(0)) : 0;
            startedAt = visit ? Long.parseLong(args.get(1)) : 0;
        } catch (NumberFormatException malformed) {
            return usage();
        }
        List<String> tokens = visit ? args.subList(2, args.size()) : args;
        for (String token : tokens) {
            if (!token.matches("[0-9a-f]{32}")) return usage();
        }
        if (ensureDevice(false) == null) {
            log(text("no_device"));
            return 3;
        }
        try {
            // The device takes at most 32 tokens a call (SettingsResults.MAX_PENDING).
            GesherService.Client gesher = gesher();
            for (int from = 0; from < tokens.size(); from += 32) {
                String[] batch = tokens.subList(from, Math.min(tokens.size(), from + 32))
                        .toArray(new String[0]);
                if (visit) gesher.reportSettingsVisit(shown, pid, startedAt, batch);
                else gesher.settingsScreensClosed(batch);
            }
        } catch (UnsupportedOperationException e) {
            log(e.getMessage());
            return 4;
        }
        return 0;
    }

    private static int usage() {
        System.err.println(text("usage") + "gesher-app launch APK|PACKAGE [--activity CLASS] [--ez KEY"
                + " true|false]... [--proxy host:port|socks5://host:port|direct|windows]"
                + " [--window | --hidden-window | --headless [--keep-task]] [--detach | --wait]"
                + " | proxy [[PACKAGE] host:port|socks5://host:port|direct|windows] | windows PACKAGE separate|shared"
                + " | keys PACKAGE touch [ANCHOR_X ANCHOR_Y RADIUS]|keys"
                + " | special-access PACKAGE [OP allow|deny] | accounts [list | remove TYPE NAME] | install APK [--desktop-shortcut] | uninstall PACKAGE | view PACKAGE URL | list | status | start"
                + " | protected-launch APK | shutdown | apk-icon APK | apk-info APK OUT [SNAPSHOT_DIR]"
                + " | app-isolation PACKAGE [isolated|unisolated]"
                + " | spell-checker list|use COMPONENT|automatic|enable|disable|language ID"
                + " | " + MobileDataCommands.USAGE);
        return 2;
    }

    // --- the device --------------------------------------------------------------------

    /**
     * Finds the running device, or starts one ({@code start}), and makes this process use
     * its binder device. Returns its state, or null when none runs and {@code start} is
     * false.
     */
    static Properties ensureDevice(boolean start) throws Exception {
        if (sAttachedPrivateDevice) {
            // Discovery is already sealed by the native operator bootstrap. A
            // stale/missing private state is an error, never a new user-token VM.
            Properties state = Device.read(Device.stateFile());
            if (state == null || !protectedDevice(state) || GesherService.Client.find() == null)
                throw new IllegalStateException("The private service device is unavailable");
            return state;
        }
        long lock = Zygote.lock(Device.lockName(), (int) (2 * READY_TIMEOUT_MS));
        if (lock == 0) throw new IllegalStateException(text("cannot_lock", Device.lockName()));
        try {
            Properties state = Device.read(Device.stateFile());
            if (state != null) {
                String name = state.getProperty(Device.STATE_DEVICE);
                if (Device.alive(state, Device.SYSTEM_SERVER) && waitReady(state)) {
                    if (start && protectedRequested()) requireProtectedDevice(state);
                    use(state);
                    log(text("connected", name, Device.pid(state, Device.SYSTEM_SERVER)));
                    return state;
                }
                // Crashed or killed, or never got ready: what is left of it goes.
                log(text("cleaning", name));
                Device.killLeftovers(state);
                Device.stateFile().delete();
                Device.readyFile().delete();
            }
            if (!start) return null;
            state = readyCohostOwner();
            if (state != null) {
                use(state);
                com.gesher.server.CohostOwnerService.promote();
                if (!waitReady(state)) {
                    throw new IllegalStateException("The protected policy owner could not publish the device");
                }
                Device.write(Device.stateFile(), state);
                Device.cohostOwnerFile().delete();
                Device.cohostOwnerReadyFile().delete();
                return state;
            }
            state = startDevice(false);
            use(state);
            return state;
        } finally {
            Zygote.unlock(lock);
        }
    }

    private static Properties readyCohostOwner() throws IOException {
        Properties state = Device.read(Device.cohostOwnerFile());
        if (state == null) return null;
        if (protectedDevice(state) && Device.alive(state, Device.SYSTEM_SERVER)
                && waitReady(state, Device.cohostOwnerReadyFile())) return state;
        Device.killLeftovers(state);
        Device.cohostOwnerFile().delete();
        Device.cohostOwnerReadyFile().delete();
        return null;
    }

    private static Properties ensureCohostOwner() throws Exception {
        long lock = Zygote.lock(Device.lockName(), (int) (2 * READY_TIMEOUT_MS));
        if (lock == 0) throw new IllegalStateException(text("cannot_lock", Device.lockName()));
        try {
            Properties state = Device.read(Device.stateFile());
            if (state != null && Device.alive(state, Device.SYSTEM_SERVER) && waitReady(state)) {
                requireProtectedDevice(state);
            } else {
                if (state != null) {
                    Device.killLeftovers(state);
                    Device.stateFile().delete();
                    Device.readyFile().delete();
                }
                state = readyCohostOwner();
                if (state == null) state = startDevice(true);
            }
            use(state);
            return state;
        } finally {
            Zygote.unlock(lock);
        }
    }

    /** Waits until the system server of {@code state} has registered its services. */
    private static boolean waitReady(Properties state) throws IOException {
        return waitReady(state, Device.readyFile());
    }

    private static boolean waitReady(Properties state, File ready) throws IOException {
        String pid = String.valueOf(Device.pid(state, Device.SYSTEM_SERVER));
        long deadline = SystemClock.uptimeMillis() + READY_TIMEOUT_MS;
        long sleepMs = 25;
        while (SystemClock.uptimeMillis() < deadline) {
            if (ready.isFile() && pid.equals(new String(Files.readAllBytes(ready.toPath()),
                    StandardCharsets.UTF_8).trim())) {
                return true;
            }
            if (!Device.alive(state, Device.SYSTEM_SERVER)) return false;
            SystemClock.sleep(sleepMs);
            sleepMs = Math.min(200, sleepMs * 2);
        }
        return false;
    }

    /** Binder calls of this process go to the device's binderd. */
    private static void use(Properties state) throws Exception {
        if (protectedDevice(state) && !Zygote.nativePrepareProtectedOperator(
                Device.pid(state, Device.BINDERD), Device.startTime(state, Device.BINDERD))) {
            throw new IllegalStateException("Could not verify the protected Binder device");
        }
        android.system.Os.setenv("GESHER_BINDER", state.getProperty(Device.STATE_DEVICE), true);
    }

    private static boolean protectedRequested() {
        return "appcontainer-trusted".equals(System.getenv("GESHER_SANDBOX"));
    }

    private static boolean protectedDevice(Properties state) {
        return "true".equals(state.getProperty(Device.STATE_PROTECTED));
    }

    private static void requireProtectedDevice(Properties state) {
        if (!protectedDevice(state)) {
            // Older servers have no atomic idle-only retirement request. Their
            // shutdown event can terminate apps, so leave the live device alone.
            throw new IllegalStateException("A legacy Gesher device is still running. Finish its apps"
                    + " and let it stop, or run gesher-app shutdown before trying again.");
        }
    }

    private static Properties startDevice(boolean cohostOwner) throws Exception {
        String name = cohostOwner ? "gesher-cohost-" + java.util.UUID.randomUUID()
                : "gesher-" + Long.toString(System.currentTimeMillis(), 36);
        File logs = Device.logsDir();
        if (cohostOwner) logs = new File(logs, "cohost-owner");
        File stateFile = cohostOwner ? Device.cohostOwnerFile() : Device.stateFile();
        File readyFile = cohostOwner ? Device.cohostOwnerReadyFile() : Device.readyFile();
        logs.mkdirs();
        String exe = Zygote.exePath();
        String dir = exe.substring(0, exe.lastIndexOf('\\') + 1);
        List<String> env = List.of("GESHER_BINDER=" + name);
        for (String log : new String[] {"binderd.log", "servicemanager.log",
                "system_server.log"}) {
            new File(logs, log).delete();
        }
        // Logs written before credential redaction, once, before any process of the
        // device runs (docs/logging.md).
        int scrubbed = LogRedaction.scrubLogs(logs);
        if (scrubbed > 0) log("redacted credentials in " + scrubbed + " earlier log file(s)");
        log(text("device_starting", name, logs));
        Properties state = new Properties();
        state.setProperty(Device.STATE_DEVICE, name);
        state.setProperty(Device.STATE_SHUTDOWN_EVENT, Device.shutdownEventName());
        state.setProperty("started", String.valueOf(System.currentTimeMillis()));
        File binderLog = new File(logs, "binderd.log");
        File managerLog = new File(logs, "servicemanager.log");
        File serverLog = new File(logs, "system_server.log");
        String binderCommand = Zygote.quote(dir + "binderd.exe") + " " + name;
        String managerCommand = Zygote.quote(dir + "servicemanager.exe");
        String vm = Zygote.vmCommandLine(Launcher.class.getName());
        String idle = System.getenv("GESHER_IDLE_TIMEOUT");
        List<String> args = new ArrayList<>(List.of("--persistent"));
        if (idle != null && !idle.isEmpty()) {
            args.add("--idle-timeout");
            args.add(idle);
        }
        int binderd;
        int servicemanager;
        int server;
        if (cohostOwner || protectedRequested()) {
            args.add("--protected-launch");
            if (cohostOwner) args.add("--cohost-owner");
            int[] children = Zygote.startProtectedDevice(name, List.of(binderCommand,
                    managerCommand, Zygote.commandLine(vm, SystemServer.class.getName(), args)),
                    List.of(binderLog, managerLog, serverLog), env);
            binderd = children[0];
            servicemanager = children[1];
            server = children[2];
            state.setProperty(Device.STATE_PROTECTED, "true");
            record(state, Device.BINDERD, binderd);
            record(state, Device.SERVICEMANAGER, servicemanager);
        } else {
            binderd = Zygote.spawn(binderCommand, env, binderLog.getPath(), true);
            record(state, Device.BINDERD, binderd);
            if (!Zygote.waitForBinder(name, binderd, 30_000)) {
                int code = Zygote.exitCode(binderd);
                Zygote.kill(binderd);
                printTail(binderLog, 40);
                throw new IllegalStateException(text("binder_handshake", name, code));
            }
            log(text("binder_ready", name, binderd));
            servicemanager = Zygote.spawn(managerCommand, env, managerLog.getPath(), true);
            record(state, Device.SERVICEMANAGER, servicemanager);
            Device.write(stateFile, state);
            args.add("--adopt");
            args.add(binderd + "," + servicemanager);
            server = Zygote.spawn(Zygote.commandLine(vm, SystemServer.class.getName(), args),
                    env, serverLog.getPath(), true);
        }
        record(state, Device.SYSTEM_SERVER, server);
        Device.write(stateFile, state);
        if (!waitReady(state, readyFile)) {
            Device.killLeftovers(state);
            stateFile.delete();
            printTail(new File(logs, "system_server.log"), 40);
            throw new IllegalStateException(text("server_not_ready", name, new File(logs, "system_server.log")));
        }
        log(text("device_started", name, binderd, servicemanager, server));
        return state;
    }

    private static void record(Properties state, String name, int pid) {
        state.setProperty(name, String.valueOf(pid));
        state.setProperty(name + ".start", String.valueOf(Zygote.startTime(pid)));
    }

    /** The device's gesher service, waited for (it is registered with the others). */
    private static GesherService.Client gesher() {
        long sleepMs = 20;
        long deadline = SystemClock.uptimeMillis() + 30_000;
        while (SystemClock.uptimeMillis() < deadline) {
            GesherService.Client c = GesherService.Client.find();
            if (c != null) return c;
            SystemClock.sleep(sleepMs);
            sleepMs = Math.min(100, sleepMs * 2);
        }
        throw new IllegalStateException(text("no_service"));
    }

    private static int shutdown() throws Exception {
        long lock = Zygote.lock(Device.lockName(), (int) (2 * READY_TIMEOUT_MS));
        try {
            Properties state = Device.read(Device.stateFile());
            if (state == null) {
                log(text("no_device"));
                return 0;
            }
            String name = state.getProperty(Device.STATE_DEVICE);
            if (Device.alive(state, Device.SYSTEM_SERVER)) {
                Zygote.signalEvent(state.getProperty(Device.STATE_SHUTDOWN_EVENT,
                        Device.shutdownEventName()));
                long deadline = SystemClock.uptimeMillis() + 30_000;
                while (Device.alive(state, Device.SYSTEM_SERVER)
                        && SystemClock.uptimeMillis() < deadline) {
                    Properties owner = Device.read(Device.cohostOwnerFile());
                    if (owner != null && !Device.stateFile().exists()
                            && Device.pid(owner, Device.SYSTEM_SERVER) == Device.pid(state, Device.SYSTEM_SERVER)
                            && Device.startTime(owner, Device.SYSTEM_SERVER)
                                    == Device.startTime(state, Device.SYSTEM_SERVER)) {
                        log(text("device_stopped", name));
                        return 0;
                    }
                    SystemClock.sleep(200);
                }
            }
            Device.killLeftovers(state);
            Device.stateFile().delete();
            Device.readyFile().delete();
            log(text("device_stopped", name));
            return 0;
        } finally {
            Zygote.unlock(lock);
        }
    }

    private static boolean sameStandaloneState(Properties left, Properties right) {
        if (!java.util.Objects.equals(left.getProperty(Device.STATE_DEVICE),
                right.getProperty(Device.STATE_DEVICE))) return false;
        for (String name : List.of(Device.SYSTEM_SERVER, Device.SERVICEMANAGER, Device.BINDERD)) {
            if (Device.pid(left, name) != Device.pid(right, name)
                    || Device.startTime(left, name) != Device.startTime(right, name)) return false;
        }
        return true;
    }

    /** Never starts a device or terminates a PID from a desktop-writable state file. */
    private static int shutdownStandalone() throws Exception {
        long lock = Zygote.lock(Device.lockName(), (int) (2 * READY_TIMEOUT_MS));
        if (lock == 0) throw new IllegalStateException(text("cannot_lock", Device.lockName()));
        try {
            List<File> records = List.of(Device.stateFile(), Device.cohostOwnerFile());
            Properties state = null;
            for (File file : records) {
                if (!file.exists()) continue;
                Properties current = Device.read(file);
                if (current == null) throw new IOException("Cannot read standalone runtime state: " + file);
                String name = current.getProperty(Device.STATE_DEVICE);
                if (name == null || name.isEmpty()) throw new IOException("Incomplete standalone runtime state: " + file);
                for (String process : List.of(Device.SYSTEM_SERVER, Device.SERVICEMANAGER, Device.BINDERD)) {
                    if (Device.pid(current, process) <= 0 || Device.startTime(current, process) <= 0) {
                        throw new IOException("Missing standalone process identity: " + process + " in " + file);
                    }
                }
                if (state != null && !sameStandaloneState(state, current)) {
                    throw new IOException("Conflicting standalone runtime records; neither was stopped");
                }
                state = current;
            }
            if (state == null) {
                log(text("no_device"));
                return 0;
            }
            requireProtectedDevice(state);
            for (String process : List.of(Device.SYSTEM_SERVER, Device.SERVICEMANAGER, Device.BINDERD)) {
                long observed = Zygote.startTime(Device.pid(state, process));
                if (observed <= 0 || observed != Device.startTime(state, process)) {
                    throw new IllegalStateException("Cannot verify the standalone process lifetime: " + process);
                }
            }
            // This authenticates the existing broker by its recorded process
            // lifetime. Neither ensureDevice nor promotion belongs in maintenance.
            use(state);
            com.gesher.server.CohostOwnerService.retire();
            // StartTime returns zero for inaccessible as well as exited processes.
            // The installer retains the exact Windows process objects before this
            // request and waits on them afterward. Do not claim exit or erase its
            // evidence here merely because a later process query fails.
            System.out.println("standalone-retirement\taccepted\t" + state.getProperty(Device.STATE_DEVICE));
            return 0;
        } finally {
            Zygote.unlock(lock);
        }
    }

    // --- packages ----------------------------------------------------------------------

    private static String install(GesherService.Client gesher, String apk) throws Exception {
        return install(gesher, apk, false);
    }

    private static String install(GesherService.Client gesher, String apk, boolean explicitInstall)
            throws Exception {
        return install(gesher, apk, explicitInstall, null, null, null);
    }

    private static String install(GesherService.Client gesher, String apk, boolean explicitInstall,
            String confirmedPackage, String confirmedVersion, String confirmedInputs)
            throws Exception {
        File f = new File(apk);
        if (!f.isFile()) throw new IllegalArgumentException(text("no_file", apk));
        String[] r = confirmedPackage == null ? gesher.install(f.getAbsolutePath(), explicitInstall)
                : gesher.installConfirmed(f.getAbsolutePath(), confirmedPackage,
                        Long.parseLong(confirmedVersion), confirmedInputs);
        if (confirmedPackage != null && (r == null || r.length < 4
                || !confirmedPackage.equals(r[0]) || !confirmedVersion.equals(r[3]))) {
            throw new IllegalStateException("Installation result does not match the confirmed package "
                    + confirmedPackage + " (version " + confirmedVersion + ")");
        }
        switch (r[1]) {
            case "unchanged":
                log(text("unchanged", r[0], r[2]));
                break;
            default:
                log(text("updated".equals(r[1]) ? "updated" : "installed", r[0], r[3], r[2]));
        }
        // Its Start menu shortcut and URL protocols (docs/installer.md), made or updated.
        AppShell.registerQuietly(r[0], r[2], !"unchanged".equals(r[1]));
        AppShell.registerUrlProtocolsQuietly(r[0], r[2], !"unchanged".equals(r[1]));
        // The APK file shows the app's icon in Explorer (gesher_shellext.dll).
        if (confirmedPackage == null) AppShell.rememberApkQuietly(r[0], f);
        return r[0];
    }

    private static int list() throws Exception {
        ensureDevice(true);
        gesher();
        IPackageManager pm = IPackageManager.Stub.asInterface(
                ServiceManager.getService("package"));
        @SuppressWarnings("unchecked")
        List<PackageInfo> packages = pm.getInstalledPackages(0, 0).getList();
        log(text(packages.size() == 1 ? "package_count_one" : "package_count", packages.size()));
        for (PackageInfo p : packages) {
            // getPackageInfo for each, as `pm dump` asks.
            PackageInfo full = pm.getPackageInfo(p.packageName, PackageManager.GET_ACTIVITIES
                    | PackageManager.GET_SERVICES | PackageManager.GET_PROVIDERS, 0);
            System.out.println(text("package_details", p.packageName, p.versionName,
                    p.getLongVersionCode(), p.applicationInfo.sourceDir, count(full.activities),
                    count(full.services), count(full.providers)));
        }
        return 0;
    }

    private static int syncShortcuts() throws Exception {
        ensureDevice(true);
        gesher();
        IPackageManager pm = IPackageManager.Stub.asInterface(
                ServiceManager.getService("package"));
        @SuppressWarnings("unchecked")
        List<PackageInfo> packages = pm.getInstalledPackages(0, 0).getList();
        int count = 0;
        for (PackageInfo p : packages) {
            if (p.applicationInfo != null && p.applicationInfo.sourceDir != null) {
                String codePath = new File(p.applicationInfo.sourceDir).getParent();
                String targetPath = codePath != null ? codePath : p.applicationInfo.sourceDir;
                AppShell.registerQuietly(p.packageName, targetPath, false);
                AppShell.registerUrlProtocolsQuietly(p.packageName, targetPath, false);
                count++;
            }
        }
        log("processed " + count + " packages for shortcut synchronization");
        return 0;
    }

    private static int count(Object[] a) {
        return a == null ? 0 : a.length;
    }

    // --- launching ---------------------------------------------------------------------

    /**
     * {@code view PACKAGE URL}: what an app's URL protocol runs (AppShell), as a browser on
     * Android starts the activity of a BROWSABLE link: ACTION_VIEW of {@code url} in the
     * package. It goes into the package's task when it has one (ActivityOptions'
     * launch task), so that an OAuth redirect reaches the activity that waits for it (AppAuth's
     * RedirectUriReceiverActivity hands it down with CLEAR_TOP); a package that does not run
     * is started in windows, as a launch. Returns once the activity is started.
     */
    private static int view(String pkg, String url) throws Exception {
        ensureDevice(true);
        GesherService.Client gesher = gesher();
        IPackageManager pm = IPackageManager.Stub.asInterface(
                ServiceManager.getService("package"));
        if (pm.getPackageInfo(pkg, 0L, 0) == null) {
            log(text("not_installed_url", pkg, url));
            reportFailure(text("not_installed_url", pkg, url));
            return 1;
        }
        Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(url))
                .addCategory(Intent.CATEGORY_BROWSABLE)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                .setPackage(pkg);
        IActivityTaskManager atm = ActivityTaskManager.getService();
        ActivityManager.RunningTaskInfo task = GesherAppProcess.taskOf(atm, pkg);
        android.os.Bundle options = null;
        if (task != null) {
            ActivityOptions o = ActivityOptions.makeBasic();
            o.setLaunchTaskId(task.taskId);
            options = o.toBundle();
        } else if (!running(ActivityManager.getService(), pkg)) {
            gesher.setWindowMode(pkg, WindowMode.fromEnvironment(WindowMode.WINDOW));
        }
        log(text("start_intent", intent.toShortString(false, true, true, false)
                + (task != null ? text("in_task", task.taskId) : "")));
        WaitResult result = atm.startActivityAndWait(null /* caller: the launcher */,
                "com.gesher.launcher", null, intent, null, null, null, 0, 0, null, options, 0);
        String outcome = text("start_result", result.result,
                result.who != null ? result.who.flattenToShortString() : text("no_new_activity"),
                result.timeout ? text("timed_out") : "");
        log(outcome);
        // START_SUCCESS, or a delivery to a running activity (START_DELIVERED_TO_TOP).
        if (result.result >= ActivityManager.START_SUCCESS) return 0;
        reportFailure(text("start_failed", intent) + "\n" + outcome);
        return 1;
    }

    private record ScopedDevice(Properties state) implements AutoCloseable {
        @Override public void close() {
            try {
                GesherService.Client client = GesherService.Client.find();
                if (client != null) {
                    client.shutdown("temporary launcher completed");
                    long deadline = SystemClock.uptimeMillis() + 10_000;
                    while (Device.alive(state, Device.SYSTEM_SERVER)
                            && SystemClock.uptimeMillis() < deadline) SystemClock.sleep(100);
                }
            } catch (Exception ignored) {
                // The native job also ends with the exact launcher.
            } finally {
                Device.killLeftovers(state);
                Zygote.finishScopedStandardStreams();
            }
        }
    }

    private static ScopedDevice startScopedDevice(String apk, String buildProp,
            String frameworkRes, String display, boolean strict) throws Exception {
        File parent = Device.logsDir();
        parent.mkdirs();
        File logs = Files.createTempDirectory(parent.toPath(), "scoped-device-").toFile();
        String name = logs.getName();
        String exe = Zygote.exePath();
        String dir = exe.substring(0, exe.lastIndexOf('\\') + 1);
        List<String> env = new ArrayList<>(List.of("GESHER_BINDER=" + name,
                "GESHER_LOGS=" + logs.getPath()));
        if (display != null) env.add("GESHER_DISPLAY=" + display);
        List<String> args = new ArrayList<>(List.of("--protected-launch", "--build-prop",
                buildProp, "--framework-res", frameworkRes, apk));
        if (strict) {
            args.add("--strict-services");
            env.add("GESHER_APP_STRICT_SERVICES=1");
        }
        String vm = Zygote.vmCommandLine(Launcher.class.getName());
        int[] children;
        try {
            children = Zygote.startProtectedDevice(name, List.of(
                    Zygote.quote(dir + "binderd.exe") + " " + name,
                    Zygote.quote(dir + "servicemanager.exe"),
                    Zygote.commandLine(vm, SystemServer.class.getName(), args)),
                    List.of(new File(logs, "binderd.log"), new File(logs, "servicemanager.log"),
                            new File(logs, "system_server.log")), env, true);
        } catch (Exception failure) {
            Zygote.finishScopedStandardStreams();
            throw failure;
        }
        Properties state = new Properties();
        state.setProperty(Device.STATE_DEVICE, name);
        state.setProperty(Device.STATE_PROTECTED, "true");
        record(state, Device.BINDERD, children[0]);
        record(state, Device.SERVICEMANAGER, children[1]);
        record(state, Device.SYSTEM_SERVER, children[2]);
        try {
            if (!waitReady(state, new File(logs, "ready"))) {
                File serverLog = new File(logs, "system_server.log");
                printTail(serverLog, 40);
                throw new IllegalStateException(text("server_not_ready", name, serverLog));
            }
            use(state);
            return new ScopedDevice(state);
        } catch (Exception failure) {
            Device.killLeftovers(state);
            Zygote.finishScopedStandardStreams();
            throw failure;
        }
    }

    private static int launch(List<String> args, boolean scoped, String buildProp,
            String frameworkRes) throws Exception {
        String apk = null;
        String activity = null;
        String shortcutId = null;
        boolean keepTask = false;
        boolean detach = !scoped && sDetachRequested;
        String proxy = null;
        String display = null;
        boolean strict = false;
        String windowMode = scoped ? WindowMode.HEADLESS : WindowMode.fromEnvironment(WindowMode.WINDOW);
        Map<String, Boolean> extras = new LinkedHashMap<>();
        for (int i = 0; i < args.size(); i++) {
            String a = args.get(i);
            switch (a) {
                case "--activity": activity = args.get(++i); break;
                case "--shortcut": shortcutId = args.get(++i); break;
                case "--keep-task": keepTask = true; break;
                case "--detach": detach = true; break;
                case "--wait": detach = false; break;
                case "--proxy": {
                    proxy = ProxySetting.parse(args.get(++i));
                    if (proxy == null) {
                        log(text("proxy_invalid", "--proxy " + args.get(i)));
                        return usage();
                    }
                    break;
                }
                case "--window": windowMode = WindowMode.WINDOW; break;
                case "--hidden-window": windowMode = WindowMode.HIDDEN; break;
                case "--headless": windowMode = WindowMode.HEADLESS; break;
                case "--display": {
                    if (!scoped) return usage();
                    DeviceProfile.parseAndSet(args.get(++i));
                    display = DeviceProfile.describe();
                    break;
                }
                case "--strict-services": {
                    if (!scoped) return usage();
                    strict = true;
                    break;
                }
                case "--build-prop": {
                    if (!scoped) return usage();
                    buildProp = args.get(++i);
                    break;
                }
                case "--framework-res": {
                    if (!scoped) return usage();
                    frameworkRes = args.get(++i);
                    break;
                }
                case "--data-dir": {
                    if (!scoped) return usage();
                    if (++i >= args.size()) return usage();
                    log("--data-dir ignored: the system server's package manager sets the data directory");
                    break;
                }
                case "--ez": {
                    String key = args.get(++i);
                    extras.put(key, Boolean.parseBoolean(args.get(++i)));
                    break;
                }
                default:
                    if (a.startsWith("-") || apk != null) return usage();
                    apk = a;
            }
        }
        if (apk == null) return usage();
        if (shortcutId != null && (activity != null || !extras.isEmpty())) return usage();
        if (scoped && (detach || shortcutId != null || !new File(apk).isFile())) return usage();
        if (scoped) apk = new File(apk).getAbsolutePath();
        try (ScopedDevice temporary = scoped
                ? startScopedDevice(apk, buildProp, frameworkRes, display, strict) : null) {
            return launchActivity(temporary, apk, activity, shortcutId, keepTask, detach,
                    proxy, windowMode, extras);
        }
    }

    private static int launchActivity(ScopedDevice temporary, String apk, String activity,
            String shortcutId, boolean keepTask, boolean detach, String proxy, String windowMode,
            Map<String, Boolean> extras) throws Exception {
        Properties state = temporary == null ? ensureDevice(true) : temporary.state();
        GesherService.Client gesher = gesher();
        // An APK is installed or updated first; a package name (a Start menu shortcut's
        // `launch <package>`) must be installed.
        String pkg;
        if (temporary != null) {
            IPackageManager pm = IPackageManager.Stub.asInterface(ServiceManager.getService("package"));
            pkg = null;
            for (Object entry : pm.getInstalledPackages(0L, 0).getList()) {
                PackageInfo info = (PackageInfo) entry;
                if (info.applicationInfo != null && apk.equals(info.applicationInfo.sourceDir)) {
                    pkg = info.packageName;
                    break;
                }
            }
            if (pkg == null) throw new IllegalStateException("Temporary device did not admit " + apk);
        } else if (new File(apk).isFile()) {
            pkg = install(gesher, apk);
        } else {
            pkg = apk;
            IPackageManager pm = IPackageManager.Stub.asInterface(
                    ServiceManager.getService("package"));
            PackageInfo pinfo = pm.getPackageInfo(pkg, 0L, 0);
            if (pinfo == null) {
                log(text("not_installed_hint", pkg));
                reportFailure(text("not_installed_hint", pkg));
                return 1;
            }
            if (pinfo.applicationInfo != null && pinfo.applicationInfo.sourceDir != null) {
                String codePath = new File(pinfo.applicationInfo.sourceDir).getParent();
                String targetPath = codePath != null ? codePath : pinfo.applicationInfo.sourceDir;
                AppShell.registerQuietly(pkg, targetPath, false);
                AppShell.registerUrlProtocolsQuietly(pkg, targetPath, false);
            }
            log(text("launching", pkg));
        }

        Intent intent = null;
        if (shortcutId != null) {
            IPackageManager shortcutPm = IPackageManager.Stub.asInterface(ServiceManager.getService("package"));
            PackageInfo publisher = shortcutPm.getPackageInfo(pkg, 0L, 0);
            String identity = com.gesher.server.ApkPackage.parse(publisher.applicationInfo.sourceDir).codeIdentity();
            intent = AppShell.dynamicShortcutIntent(pkg, shortcutId, identity);
        }
        if (intent == null) {
            intent = launchIntent(IPackageManager.Stub.asInterface(
                    ServiceManager.getService("package")), pkg, activity);
            if (activity == null && shortcutId == null) {
                // LauncherApps uses task reset for the app icon, honoring the root's
                // and its activities' manifest policy when a matching task is reopened.
                intent.addFlags(Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED);
            }
        } else {
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        }
        for (Map.Entry<String, Boolean> e : extras.entrySet()) {
            intent.putExtra(e.getKey(), (boolean) e.getValue());
        }

        // Its windows: the system server starts its process with them (ADR 0029). With
        // windows, the app runs until the user closes them (the task stays).
        gesher.setWindowMode(pkg, windowMode);
        if (!WindowMode.HEADLESS.equals(windowMode)) keepTask = true;
        log(text("windows", pkg, windowMode));
        // Its proxy: this launch's, else the saved settings (gesher-app proxy).
        gesher.setProxy(pkg, proxy);
        if (proxy != null) {
            log(text("proxy_launch", pkg, proxy, running(ActivityManager.getService(), pkg)
                    ? text("next_process") : ""));
        }

        // The app's output: its process appends to the package's log (not copied when
        // nobody reads it: detached).
        Tail tail = temporary == null && !detach ? new Tail(Device.packageLog(pkg)) : null;
        if (tail != null) tail.start();
        try {
            if (shortcutId == null) log(text("start_intent", intent.toShortString(false, true, true, false)));
            IActivityTaskManager atm = ActivityTaskManager.getService();
            GesherService.LaunchResult launch = shortcutId == null ? gesher.startActivityAndWait(intent)
                    : gesher.startShortcutAndWait(pkg, shortcutId);
            WaitResult result = launch.result;
            log(text("start_result", result.result,
                    result.who != null ? result.who.flattenToShortString() : text("no_activity"),
                    result.timeout ? text("timed_out") : "") + ", " + result.totalTime + " ms");
            boolean failed = !ActivityManager.isStartResultSuccessful(result.result)
                    || (detach && result.timeout);
            // Waiting for the app (not detached), a launch canceled because its process
            // died before the activity was ready still has that process's real exit
            // status: follow it below, as for any other exit, rather than a generic failure.
            if (failed && !detach && result.result == ActivityManager.START_CANCELED
                    && launch.exitReceipt != null && launch.taskId >= 0
                    && processObserved(gesher, launch)) {
                failed = false;
            }
            if (failed) {
                throw new IllegalStateException(text("start_failed", intent));
            }
            if (launch.exitReceipt == null || launch.taskId < 0) {
                throw new IllegalStateException(text("launch_not_identified"));
            }
            if (!keepTask) {
                log(text("remove_task", launch.taskId,
                        result.who != null ? result.who.flattenToShortString() : pkg));
                atm.removeTask(launch.taskId);
            }
            if (detach) {
                // The activity is up (startActivityAndWait waited until it drew its
                // first frame, or was idle). The app's process belongs to the device
                // (its system server started it and follows it), not to this launcher:
                // nothing here keeps it, and the device's idle timeout counts app
                // processes only.
                log(text("detached", pkg, Device.packageLog(pkg)));
                return 0;
            }
            // Follow only this resolved launch's retained process generation. Another
            // package sibling or a newer same-name process must not supply its result.
            GesherService.LaunchExit terminal = null;
            int consecutiveFailures = 0;
            while (true) {
                try {
                    GesherService.LaunchExit status = gesher.launchExit(launch.exitReceipt);
                    consecutiveFailures = 0;
                    if (status.hasExitCode) {
                        terminal = status;
                        break;
                    }
                    if (status.state == GesherService.EXIT_UNAVAILABLE) break;
                } catch (Throwable t) {
                    consecutiveFailures++;
                    if (state != null && !Device.alive(state, Device.SYSTEM_SERVER)) {
                        log(text("server_stopped"));
                        break;
                    }
                    if (consecutiveFailures >= 5) {
                        log(text("server_lost", t.getMessage()));
                        break;
                    }
                    SystemClock.sleep(300);
                    continue;
                }
                SystemClock.sleep(300);
            }
            if (tail != null) tail.finish();
            if (terminal == null) {
                if (state != null && !Device.alive(state, Device.SYSTEM_SERVER)) {
                    log(text("server_unexpected"));
                } else {
                    log(text("no_exit_code", pkg));
                }
                return 1;
            }
            int exit = terminal.exitCode;
            log(text("process_ended", pkg, exit));
            if (exit != 0) {
                log(text("process_failed", exit));
                return 1;
            }
            log(text("done"));
            return 0;
        } finally {
            if (tail != null) tail.finish();
        }
    }

    /** Whether the launch's own process generation was really started (it runs or has exited). */
    private static boolean processObserved(GesherService.Client gesher, GesherService.LaunchResult launch) {
        try {
            int state = gesher.launchExit(launch.exitReceipt).state;
            return state == GesherService.EXIT_RUNNING || state == GesherService.EXIT_FINISHED;
        } catch (Throwable t) {
            return false;
        }
    }

    private static boolean running(IActivityManager am, String pkg) throws Exception {
        if (am == null) return false;
        List<ActivityManager.RunningAppProcessInfo> processes = am.getRunningAppProcesses();
        if (processes == null) return false;
        for (ActivityManager.RunningAppProcessInfo p : processes) {
            if (pkg.equals(p.processName)) return true;
        }
        return false;
    }

    /** Copies what is appended to a file to stdout, from its length when started. */
    private static final class Tail extends Thread {
        private final File mFile;
        private final long mStart;
        private volatile boolean mDone;

        Tail(File file) {
            super("tail " + file.getName());
            setDaemon(true);
            mFile = file;
            mStart = file.length();
        }

        @Override
        public void run() {
            long offset = mStart;
            byte[] buffer = new byte[16 * 1024];
            LogLines lines = new LogLines(System.out);
            while (true) {
                boolean last = mDone;
                long length = mFile.length();
                if (length < offset) {
                    offset = 0;  // a new log
                    lines.reset();
                }
                if (length > offset) {
                    try (InputStream in = new FileInputStream(mFile)) {
                        in.skip(offset);
                        for (int n; (n = in.read(buffer)) > 0; ) {
                            lines.write(buffer, 0, n);
                            offset += n;
                        }
                    } catch (IOException e) {
                        // try again
                    }
                }
                if (last) { lines.finish(); return; }
                SystemClock.sleep(150);
            }
        }

        /** Copies the rest and stops. */
        void finish() {
            if (!isAlive()) return;
            mDone = true;
            try {
                join(5000);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
    }

    private static void printTail(File file, int lines) {
        try {
            for (String l : LogLines.readTail(file, lines)) {
                System.err.println("  " + l);
            }
        } catch (IOException e) {
            // no log
        }
    }
}
