/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.app.shell;

import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.ShortcutInfo;

import com.android.internal.pm.pkg.component.ParsedActivity;
import com.android.internal.pm.pkg.component.ParsedIntentInfo;
import com.gesher.app.HostInstallSnapshot;
import com.gesher.app.Main;
import static com.gesher.app.locale.UiText.text;
import com.gesher.app.locale.UiText;
import com.gesher.app.locale.UiMessages;
import com.gesher.server.ApkPackage;
import com.gesher.server.Device;
import com.gesher.server.Zygote;

import java.io.File;
import java.util.Iterator;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Properties;
import java.util.Set;

/**
 * Installed apps as Windows apps (docs/installer.md, ADR 0028): each package with a launcher
 * activity gets a Start menu shortcut, {@code <Programs>\Gesher Apps\<label>.lnk}, that runs
 * {@code gesher-app launch <package>}, with the app's label and icon ({@link AppIcon}, a .ico
 * in the package's data directory) and an AppUserModelID of its own, {@link
 * #appUserModelId}; the system server gives the package's processes the same ID ({@link
 * #ENV_APP_USER_MODEL_ID}), so their windows group under the shortcut on the taskbar.
 *
 * <p>{@code gesher-app install} and launches make or update the shortcut ({@link
 * #registerQuietly}), {@code gesher-app uninstall} removes it ({@link #unregisterQuietly});
 * uninstalling Gesher removes the whole folder (gesher.iss). What a shortcut belongs to is
 * recorded in {@code <data dir>/gesher-shell/shortcut.properties}, next to {@code icon.ico}.
 *
 * <p>Only when the user asks for one ({@code gesher-app install --desktop-shortcut}, the
 * install confirmation's checkbox), the app also gets a desktop shortcut, the same link in
 * the user's Desktop folder ({@link #createDesktopLinkQuietly}), recorded as {@code
 * desktop_link}. Later launches keep the record but never make the link again (the user may
 * have deleted it); uninstalling the package removes the recorded link ({@link
 * #unregisterQuietly}), and so does uninstalling Gesher (gesher.iss). Portable Gesher and
 * {@code GESHER_SHORTCUTS=0} make none.
 *
 * <p>The custom schemes of a package's BROWSABLE VIEW filters (an OAuth redirect, as AppAuth's
 * RedirectUriReceiverActivity declares one) become per-user URL protocols that run {@code
 * gesher-launch view <package> "%1"} ({@link #registerUrlProtocolsQuietly}): a URL the Windows
 * browser opens comes back to the app as ACTION_VIEW. They are recorded in {@code
 * url-protocols.properties} and removed with the package ({@link
 * #unregisterUrlProtocolsQuietly}).
 */
public final class AppShell {
    /** The Start menu folder of the apps, under the user's Programs folder. */
    public static final String FOLDER = text("apps_folder");
    /**
     * The AppUserModelID an app process sets for itself (SetCurrentProcessExplicitAppUserModelID,
     * {@link #applyProcessAppUserModelId}): the system server puts it in the environment of the
     * processes it starts for a package.
     */
    public static final String ENV_APP_USER_MODEL_ID = "GESHER_APP_USER_MODEL_ID";
    /** {@code GESHER_SHORTCUTS=0}: no Start menu shortcuts (and no URL protocols). */
    public static final String ENV_SHORTCUTS = "GESHER_SHORTCUTS";
    /** Set by marker-aware launchers: no persistent integration with the host profile. */
    private static boolean portableMode() {
        return "1".equals(System.getenv("GESHER_PORTABLE"));
    }

    private static final String TAG = "gesher-app";
    private static final String RECORD = "shortcut.properties";
    private static final String ICON = "icon.ico";
    /**
     * Written next to the window icon for a package without an enabled MAIN/LAUNCHER activity,
     * removed when it has one: the Control Center offers "Launch" only for packages a launcher
     * would list (tools/package/gesher-control-panel.ps1).
     */
    private static final String NO_LAUNCHER = "no-launcher-activity";

    private AppShell() {
    }

    private static void log(String message) {
        System.out.println(TAG + ": " + message);
        System.out.flush();
    }

    /**
     * The package's AppUserModelID: {@code Gesher.App.<package>} (at most 128 characters, as
     * Windows requires; a longer one ends with a hash of the package name).
     */
    public static String appUserModelId(String packageName) {
        String id = "Gesher.App." + packageName;
        if (id.length() > 128) {
            id = id.substring(0, 119) + "." + String.format("%08x", packageName.hashCode());
        }
        return id;
    }

    /**
     * In an app process: sets the process's AppUserModelID from {@link #ENV_APP_USER_MODEL_ID},
     * before it shows a window, and logs it. Does nothing without it.
     */
    public static void applyProcessAppUserModelId(String tag) {
        String id = System.getenv(ENV_APP_USER_MODEL_ID);
        if (id == null || id.isEmpty()) return;
        try {
            int hr = Shell.setProcessAppUserModelId(id);
            System.out.println(tag + ": Windows AppUserModelID " + Shell.processAppUserModelId()
                    + (hr != 0 ? String.format(" (HRESULT 0x%08x)", hr) : ""));
        } catch (Throwable t) {
            System.out.println(tag + ": Windows AppUserModelID " + id + " not set: " + t);
        }
        System.out.flush();
    }

    /** Parses only existing APK resources/manifests, using the normal APK-set inspector. */
    public static void publicIdentify(File apk, java.nio.file.Path output) throws Exception {
        String packageName;
        try (IconApks inputs = IconApks.open(apk)) {
            packageName = ApkPackage.declaredPackageName(new File(inputs.base));
        }
        if (packageName == null || packageName.length() > 255 || ApkPackage.PLATFORM_PACKAGE.equals(packageName)
                || !packageName.matches("[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+"))
            throw new IllegalArgumentException("Invalid package identity");
        java.nio.file.Files.writeString(output, packageName, java.nio.charset.StandardCharsets.UTF_8,
                java.nio.file.StandardOpenOption.WRITE, java.nio.file.StandardOpenOption.TRUNCATE_EXISTING,
                java.nio.file.StandardOpenOption.CREATE, java.nio.file.LinkOption.NOFOLLOW_LINKS);
    }

    /** Complete only installed-version fields from the authenticated private service's public receipt. */
    public static void completeInstalledApkInfo(java.nio.file.Path report, java.nio.file.Path receipt) throws Exception {
        byte[] factsBytes, metadataBytes;
        try (var input = java.nio.file.Files.newInputStream(report, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
            factsBytes = input.readNBytes(65537);
        }
        try (var input = java.nio.file.Files.newInputStream(receipt, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
            metadataBytes = input.readNBytes(4 * 1024 * 1024 + 1);
        }
        if (factsBytes.length > 65536 || metadataBytes.length > 4 * 1024 * 1024)
            throw new IllegalArgumentException("Excessive public package report");
        Properties metadata = new Properties();
        metadata.load(new java.io.StringReader(new String(metadataBytes, java.nio.charset.StandardCharsets.UTF_8)));
        StringBuilder result = new StringBuilder(); String pkg = null;
        for (String line : new String(factsBytes, java.nio.charset.StandardCharsets.UTF_8).split("\n")) {
            if (line.startsWith("package=")) {
                if (pkg != null) throw new IllegalArgumentException("Duplicate inspected package");
                pkg = line.substring(8);
            }
            if (!line.startsWith("installed_version_code=") && !line.startsWith("installed_version_name="))
                result.append(line).append('\n');
        }
        if (pkg == null || !pkg.equals(metadata.getProperty("package")) ||
                !"Gesher public shell v1".equals(metadata.getProperty("format")))
            throw new IllegalArgumentException("Installed metadata does not match the inspected package");
        if (!"false".equals(metadata.getProperty("installed"))) {
            String code = metadata.getProperty("version_code");
            long version = Long.parseLong(code);
            if (version < 0 || !Long.toString(version).equals(code)) throw new IllegalArgumentException("Invalid installed version");
            result.append("installed_version_code=").append(code).append('\n');
            result.append("installed_version_name=").append(metadata.getProperty("version_name", "").replace('\r', ' ').replace('\n', ' ')).append('\n');
        }
        java.nio.file.Files.write(report, result.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8),
                java.nio.file.StandardOpenOption.WRITE, java.nio.file.StandardOpenOption.TRUNCATE_EXISTING,
                java.nio.file.LinkOption.NOFOLLOW_LINKS);
    }

    /** Public package resources only; no data path, host path or private state is exported. */
    public static String publicMetadata(ApkPackage pkg, String installationOwner) throws java.io.IOException {
        ActivityInfo launcher = launcherActivity(pkg);
        AppIcon icon = AppIcon.load(pkg.apkPath, pkg.applicationInfo(0), launcher);
        byte[] bytes = icon.hasImages() ? icon.ico() : new byte[0];
        if (bytes.length > 2 * 1024 * 1024) throw new java.io.IOException("Public package icon is too large");
        Properties metadata = new Properties();
        metadata.setProperty("format", "Gesher public shell v1");
        metadata.setProperty("package", pkg.packageName);
        metadata.setProperty("owner", java.util.UUID.fromString(installationOwner).toString());
        metadata.setProperty("label", icon.label);
        metadata.setProperty("version_code", Long.toString(pkg.versionCode()));
        metadata.setProperty("version_name", pkg.parsed.getVersionName() == null ? "" : pkg.parsed.getVersionName());
        metadata.setProperty("launcher", Boolean.toString(launcher != null));
        metadata.setProperty("schemes", String.join(",", customSchemes(pkg)));
        metadata.setProperty("icon", java.util.Base64.getEncoder().encodeToString(bytes));
        java.io.StringWriter output = new java.io.StringWriter();
        metadata.store(output, "Public installed package resources");
        String result = output.toString();
        if (result.length() > 4 * 1024 * 1024) throw new java.io.IOException("Public package metadata is too large");
        return result;
    }

    /** Applies a service-authenticated public receipt in the desktop user's profile. */
    static void registerPublic(Properties metadata, boolean desktop) throws Exception {
        if (publicShellCache == null || !"Gesher public shell v1".equals(metadata.getProperty("format")))
            throw new IllegalArgumentException("Invalid public package metadata");
        String pkg = metadata.getProperty("package", "");
        if (pkg.length() > 255 || !pkg.matches("[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+"))
            throw new IllegalArgumentException("Invalid package name");
        String owner = java.util.UUID.fromString(metadata.getProperty("owner", "")).toString();
        String label = metadata.getProperty("label", pkg), launcher = metadata.getProperty("launcher", "");
        if (label.length() > 4096 || !(launcher.equals("true") || launcher.equals("false")))
            throw new IllegalArgumentException("Invalid package presentation");
        Set<String> schemes = new LinkedHashSet<>();
        for (String scheme : metadata.getProperty("schemes", "").split(",")) {
            if (scheme.isEmpty()) continue;
            if (scheme.length() > 255 || !scheme.matches("[a-z][a-z0-9+.-]+") || SYSTEM_SCHEMES.contains(scheme))
                throw new IllegalArgumentException("Invalid public package protocol");
            schemes.add(scheme);
        }
        byte[] icon = java.util.Base64.getDecoder().decode(metadata.getProperty("icon", ""));
        if (icon.length > 2 * 1024 * 1024 || (icon.length != 0 && (icon.length < 6 || icon[0] != 0 || icon[1] != 0 || icon[2] != 1 || icon[3] != 0)))
            throw new IllegalArgumentException("Invalid package icon");
        boolean desktopIntegration = !portableMode() && !"0".equals(System.getenv(ENV_SHORTCUTS));
        File dir = shellDir(pkg); java.nio.file.Files.createDirectories(dir.toPath());
        File ico = new File(dir, ICON);
        if (icon.length != 0) {
            java.nio.file.Path temporary = java.nio.file.Files.createTempFile(dir.toPath(), "icon-", ".tmp");
            try { java.nio.file.Files.write(temporary, icon); java.nio.file.Files.move(temporary, ico.toPath(), java.nio.file.StandardCopyOption.ATOMIC_MOVE, java.nio.file.StandardCopyOption.REPLACE_EXISTING); }
            finally { java.nio.file.Files.deleteIfExists(temporary); }
        } else java.nio.file.Files.deleteIfExists(ico.toPath());
        Properties presentation = new Properties();
        for (String field : List.of("format", "package", "owner", "label", "launcher", "version_code", "version_name"))
            presentation.setProperty(field, metadata.getProperty(field, ""));
        java.nio.file.Path state = java.nio.file.Files.createTempFile(dir.toPath(), "public-", ".tmp");
        try {
            try (java.io.FileOutputStream output = new java.io.FileOutputStream(state.toFile())) {
                presentation.store(output, "Public installed package presentation"); output.getFD().sync();
            }
            java.nio.file.Files.move(state, new File(dir, "metadata.properties").toPath(),
                    java.nio.file.StandardCopyOption.ATOMIC_MOVE, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        } finally { java.nio.file.Files.deleteIfExists(state); }
        writeLauncherRecord(pkg, launcher.equals("true"));
        if (!desktopIntegration) {
            if (portableMode()) {
                // Keep portable presentation in the desktop cache without
                // adopting a copied profile's authority over host shortcuts.
                Properties record = new Properties();
                record.setProperty("package", pkg); record.setProperty("label", label);
                record.setProperty("icon", icon.length != 0 ? Zygote.windowsPath(ico.getPath()) : "");
                record.setProperty("code", owner); record.setProperty("target", "portable");
                record.setProperty("app_user_model_id", appUserModelId(pkg));
                record.setProperty("ui_language", UiText.language());
                record.setProperty("version_code", metadata.getProperty("version_code", ""));
                record.setProperty("version_name", metadata.getProperty("version_name", ""));
                Device.write(new File(dir, RECORD), record);
                Properties protocols = new Properties(); protocols.setProperty("package", pkg);
                protocols.setProperty("code", owner); protocols.setProperty("target", "portable");
                protocols.setProperty("schemes", ""); Device.write(new File(dir, PROTOCOLS), protocols);
            }
            if (desktop && launcher.equals("true")) createDesktopLink(pkg); // Explains the user's disabled host integration.
            return;
        }
        Properties old = shortcutOf(pkg), oldProtocols = urlProtocolsOf(pkg);
        String gesher = installDir(), executable = gesher + "\\gesher-launch.exe";
        if (!Shell.exists(executable)) throw new IllegalStateException("Installed desktop launcher is unavailable");
        String iconPath = icon.length != 0 ? Zygote.windowsPath(ico.getPath()) : gesher + "\\gesher.ico";
        if (launcher.equals("true")) {
            String folder = Shell.programsFolder();
            if (folder == null || !Shell.makeDirectories(folder + "\\" + FOLDER)) throw new java.io.IOException("Start menu is unavailable");
            String link = linkPath(folder + "\\" + FOLDER, label, pkg, old == null ? null : old.getProperty("link"));
            int status = Shell.createShortcut(link, executable, "launch " + pkg, gesher, iconPath,
                    text("run_app", label + " (" + pkg + ")"), appUserModelId(pkg));
            if (status != 0) throw new java.io.IOException("Cannot create Start menu shortcut: " + status);
            if (old != null && !link.equalsIgnoreCase(old.getProperty("link", ""))) removeShortcut(old);
            Properties record = new Properties(); record.setProperty("package", pkg); record.setProperty("link", link);
            record.setProperty("label", label); record.setProperty("icon", iconPath); record.setProperty("code", owner);
            record.setProperty("app_user_model_id", appUserModelId(pkg)); record.setProperty("target", "launcher");
            record.setProperty("ui_language", UiText.language());
            record.setProperty("version_code", metadata.getProperty("version_code", ""));
            record.setProperty("version_name", metadata.getProperty("version_name", ""));
            for (String field : List.of("desktop_link", "desktop_link_receipt")) if (old != null && old.containsKey(field)) record.setProperty(field, old.getProperty(field));
            Device.write(new File(dir, RECORD), record);
        } else {
            removeShortcut(old); removeDesktopLink(old); java.nio.file.Files.deleteIfExists(new File(dir, RECORD).toPath());
        }
        writeLauncherRecord(pkg, launcher.equals("true"));
        Set<String> registered = new LinkedHashSet<>();
        for (String scheme : schemes) {
            String command = "\"" + executable + "\" view " + pkg + " \"%1\"";
            int status = Shell.registerUrlProtocol(scheme, pkg, text("url_protocol", scheme, pkg),
                    command, iconPath);
            if (status == 0) {
                registered.add(scheme);
                log("URL protocol " + scheme + ": " + command);
            }
            else if (status != Shell.ALREADY_EXISTS) throw new java.io.IOException("Cannot register protocol " + scheme + ": " + status);
        }
        if (oldProtocols != null) for (String scheme : oldProtocols.getProperty("schemes", "").split(","))
            if (!scheme.isEmpty() && !registered.contains(scheme) && Shell.unregisterUrlProtocol(scheme, pkg) != 0 && !schemes.contains(scheme))
                throw new java.io.IOException("Cannot retire URL protocol " + scheme);
        Properties protocols = new Properties(); protocols.setProperty("package", pkg); protocols.setProperty("code", owner);
        protocols.setProperty("target", "launcher"); protocols.setProperty("schemes", String.join(",", registered));
        protocols.setProperty("ui_language", UiText.language()); Device.write(new File(dir, PROTOCOLS), protocols);
        if (desktop && launcher.equals("true") && !createDesktopLink(pkg)) throw new java.io.IOException("Cannot create the requested desktop shortcut");
    }

    // --- shortcuts ------------------------------------------------------------------------

    private static File publicShellCache;
    static void usePublicShellCache(File root) throws java.io.IOException {
        if (com.gesher.server.ProtectedRuntime.enabled())
            throw new SecurityException("Desktop shell integration requires the interactive user's process");
        publicShellCache = root.getCanonicalFile();
        java.nio.file.Files.createDirectories(publicShellCache.toPath());
    }
    private static File shellDir(String packageName) {
        return publicShellCache == null ? new File(Device.dataDir(), "data/" + packageName + "/gesher-shell")
                : new File(publicShellCache, packageName);
    }

    /** The shortcut recorded for the package, or null. */
    public static Properties shortcutOf(String packageName) {
        try {
            return Device.read(new File(shellDir(packageName), RECORD));
        } catch (Throwable t) {
            return null;
        }
    }

    /**
     * After {@code packageName} was installed or updated ({@code changed}), or found installed,
     * with its code in {@code codePath}: makes or updates its Start menu shortcut, unless it is
     * up to date. Logs what it did; never throws.
     */
    public static void registerQuietly(String packageName, String codePath, boolean changed) {
        try {
            register(packageName, codePath, changed);
        } catch (Throwable t) {
            log("no Start menu shortcut for " + packageName + ": " + t);
        }
    }

    /**
     * Records whether {@code pkg} has an enabled MAIN/LAUNCHER activity ({@link #NO_LAUNCHER}),
     * from its installed state when the system server passes its package (an enabled-state
     * change, the device's start). Never throws.
     */
    public static void updateLauncherRecordQuietly(String packageName, ApkPackage pkg) {
        try {
            writeLauncherRecord(packageName, launcherActivity(pkg) != null);
        } catch (Throwable t) {
            log("no launcher record for " + packageName + ": " + t);
        }
    }

    /** The installed package already has a data directory. Never recreate one during removal. */
    private static void writeLauncherRecord(String packageName, boolean hasLauncher)
            throws java.io.IOException {
        File dir = shellDir(packageName);
        File marker = new File(dir, NO_LAUNCHER);
        if (hasLauncher) {
            marker.delete();
        } else if (!marker.isFile()) {
            if (!dir.getParentFile().isDirectory()) return;
            dir.mkdir();
            new java.io.FileOutputStream(marker).close();
        }
    }

    private static void register(String packageName, String codePath, boolean changed)
            throws Exception {
        if (portableMode()) {
            writePortableRecord(packageName, codePath, changed);
            return;
        }
        Properties old = shortcutOf(packageName);
        if ("0".equals(System.getenv(ENV_SHORTCUTS))) return;
        String gesher = installDir();
        String systemRoot = System.getenv("SystemRoot");
        if (systemRoot == null || systemRoot.isEmpty()) systemRoot = "C:\\Windows";
        String psExe = systemRoot + "\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
        String psScript = gesher + "\\gesher-app.ps1";
        // gesher-launch.exe runs gesher-app.ps1 with no console window and lets the app's
        // window come to the front (compat/shell/gesher_launch.cc); an older Gesher has none.
        String launchExe = gesher + "\\gesher-launch.exe";
        boolean viaLauncher = Shell.exists(launchExe);
        String kind = viaLauncher ? "launcher" : "powershell";
        String target = viaLauncher ? launchExe : Shell.exists(psExe) ? psExe : "powershell.exe";
        if (!Shell.exists(psScript)) {
            log("no Start menu shortcut for " + packageName + ": no " + psScript
                    + " (not an installed Gesher)");
            return;
        }
        String programs = Shell.programsFolder();
        if (programs == null) {
            log("no Start menu shortcut for " + packageName + ": no Programs folder");
            return;
        }
        String oldLink = old != null ? old.getProperty("link") : null;
        String oldTarget = old != null ? old.getProperty("target") : null;
        if (!changed && oldLink != null && codePath.equals(old.getProperty("code"))
                && Shell.exists(oldLink) && kind.equals(oldTarget)
                && UiText.language().equals(old.getProperty("ui_language"))) {
            return;  // up to date
        }

        ApkPackage addon = com.gesher.server.MicrogAddons.stagedAddon(packageName, codePath);
        ApkPackage pkg = addon != null ? addon : ApkPackage.parseCodeDirectory(codePath);
        if (addon != null) {
            // A staged microG addon (system/priv-app, not installed with gesher-app): its
            // windows get its icon, but no Start menu shortcut, which gesher-app-microg.ps1
            // -Remove would leave behind; the Control Center opens microG's settings.
            removeShortcut(old);
            removeDesktopLink(old);
            if (old != null) new File(shellDir(packageName), RECORD).delete();
            writeWindowIcon(addon, packageName, changed);
            return;
        }
        ActivityInfo launcher = launcherActivity(pkg);
        if (launcher == null) {
            // As a launcher's app list: only apps with a MAIN/LAUNCHER activity.
            log(packageName + " has no launcher activity: no Start menu shortcut");
            removeShortcut(old);
            removeDesktopLink(old);
            if (old != null) new File(shellDir(packageName), RECORD).delete();
            writeWindowIcon(pkg, packageName, changed);
            return;
        }
        AppIcon icon = AppIcon.load(pkg.apkPath, pkg.applicationInfo(0), launcher);
        File dir = shellDir(packageName);
        File ico = new File(dir, ICON);
        String iconPath;
        if (icon.hasImages()) {
            icon.writeIco(ico);
            iconPath = Zygote.windowsPath(ico.getPath());
        } else {
            iconPath = gesher + "\\gesher.ico";
            if (!Shell.exists(iconPath)) iconPath = "";
        }
        String folder = programs + "\\" + FOLDER;
        if (!Shell.makeDirectories(folder)) throw new IllegalStateException("cannot create " + folder);
        String link = linkPath(folder, icon.label, packageName, oldLink);
        String id = appUserModelId(packageName);
        String arguments = viaLauncher ? "launch " + packageName
                : "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + psScript
                        + "\" launch " + packageName;
        int hr = Shell.createShortcut(link, target, arguments, gesher, iconPath,
                text("run_app", icon.label + " (" + packageName + ")"), id);
        if (hr != 0) {
            throw new IllegalStateException(String.format("saving %s failed: HRESULT 0x%08x",
                    link, hr));
        }
        if (oldLink != null && !oldLink.equalsIgnoreCase(link)) removeShortcut(old);
        Properties record = new Properties();
        record.setProperty("package", packageName);
        record.setProperty("link", link);
        record.setProperty("label", icon.label);
        record.setProperty("icon", iconPath);
        record.setProperty("code", codePath);
        record.setProperty("app_user_model_id", id);
        record.setProperty("target", kind);
        record.setProperty("ui_language", UiText.language());
        // The desktop shortcut the user asked for stays recorded (for its removal), and is
        // never made again here: the user may have deleted it.
        String desktopLink = old != null ? old.getProperty("desktop_link") : null;
        if (desktopLink != null) record.setProperty("desktop_link", desktopLink);
        String desktopReceipt = old != null ? old.getProperty("desktop_link_receipt") : null;
        if (desktopReceipt != null) record.setProperty("desktop_link_receipt", desktopReceipt);
        dir.mkdirs();
        Device.write(new File(dir, RECORD), record);
        log("Start menu shortcut " + link + ": " + icon.label + ", AppUserModelID " + id
                + ", icon " + (icon.hasImages() ? iconPath : "Gesher's") + " from "
                + icon.source);
    }

    /** The portable app list and windows keep real labels/icons without a Windows shortcut. */
    private static void writePortableRecord(String packageName, String codePath, boolean changed)
            throws Exception {
        Properties old = shortcutOf(packageName);
        File dir = shellDir(packageName);
        File ico = new File(dir, ICON);
        if (!changed && old != null && "portable".equals(old.getProperty("target"))
                && !old.containsKey("link") && codePath.equals(old.getProperty("code"))
                && UiText.language().equals(old.getProperty("ui_language"))
                && ("".equals(old.getProperty("icon")) || ico.isFile())) return;
        ApkPackage addon = com.gesher.server.MicrogAddons.stagedAddon(packageName, codePath);
        ApkPackage pkg = addon != null ? addon : ApkPackage.parseCodeDirectory(codePath);
        ActivityInfo launcher = launcherActivity(pkg);
        AppIcon icon = AppIcon.load(pkg.apkPath, pkg.applicationInfo(0), launcher);
        dir.mkdirs();
        if (icon.hasImages()) icon.writeIco(ico);
        else ico.delete();
        Properties record = new Properties();
        record.setProperty("package", packageName);
        record.setProperty("label", icon.label);
        record.setProperty("icon", icon.hasImages() ? Zygote.windowsPath(ico.getPath()) : "");
        record.setProperty("code", codePath);
        record.setProperty("app_user_model_id", appUserModelId(packageName));
        record.setProperty("target", "portable");
        record.setProperty("ui_language", UiText.language());
        // Do not copy an old profile's .lnk path into this profile's authority.
        Device.write(new File(dir, RECORD), record);
        writeLauncherRecord(packageName, launcher != null);
    }

    /**
     * A package without a launcher activity still has windows (a settings Activity another app
     * or `launch <package>` starts), whose task shows the application's icon as on Android.
     * Without a shortcut, its window takes {@code gesher-shell/icon.ico}
     * (WindowSession.appIcon), written here from the application icon; unchanged code (an
     * APK no newer than it) keeps the one already written. {@link #unregisterQuietly}, or
     * gesher-app-microg.ps1 -Remove for a staged addon, removes it.
     */
    private static void writeWindowIcon(ApkPackage pkg, String packageName, boolean changed)
            throws java.io.IOException {
        File dir = shellDir(packageName);
        File ico = new File(dir, ICON);
        if (!changed && ico.isFile() && ico.lastModified() >= new File(pkg.apkPath).lastModified()) {
            return;
        }
        AppIcon icon = AppIcon.load(pkg.apkPath, pkg.applicationInfo(0), null);
        if (!icon.hasImages()) {
            log("no window icon for " + packageName + ": " + icon.source);
            return;
        }
        dir.mkdirs();
        icon.writeIco(ico);
        log("window icon " + ico + " for " + packageName + " from " + icon.source);
    }

    /**
     * Before uninstalling {@code packageName}, {@link #shortcutOf} it; after, this removes the
     * shortcut, the icon, and the folder if it is empty. Logs what it did; never throws.
     */
    public static void unregisterQuietly(String packageName, Properties shortcut) {
        try {
            try { removeAllDynamicShortcuts(packageName); }
            catch (RuntimeException failure) { log("dynamic shortcut cleanup needs retry for " + packageName); }
            removeShortcut(shortcut);
            removeDesktopLink(shortcut);
            File dir = shellDir(packageName);
            new File(dir, ICON).delete();
            new File(dir, RECORD).delete();
            new File(dir, DYNAMIC_RECORD).delete();
            new File(dir, NO_LAUNCHER).delete();
            java.nio.file.Files.deleteIfExists(dir.toPath());
            rewriteApkIcons(packageName, null);
        } catch (Throwable t) {
            log("the Start menu shortcut of " + packageName + " was not removed: " + t);
        }
    }

    // --- the desktop shortcut ------------------------------------------------------------

    /**
     * {@code gesher-app install --desktop-shortcut}: after {@link #registerQuietly} made the
     * package's Start menu shortcut, the same shortcut (target, arguments, icon, description,
     * AppUserModelID) in the user's Desktop folder, {@code <label>.lnk} ({@code <label>
     * (<package>).lnk} when another file has that name), recorded as {@code desktop_link}.
     * Never in portable Gesher or with {@code GESHER_SHORTCUTS=0}. Logs what it did, or why
     * there is none; never throws. Returns whether the desktop shortcut was made.
     */
    public static boolean createDesktopLinkQuietly(String packageName) {
        try {
            return createDesktopLink(packageName);
        } catch (Throwable t) {
            log("desktop shortcut for " + packageName + " failed: " + t);
            return false;
        }
    }

    private static boolean createDesktopLink(String packageName) throws Exception {
        if (portableMode()) {
            log("no desktop shortcut for " + packageName
                    + ": portable Gesher makes no shortcuts on this PC");
            return false;
        }
        if ("0".equals(System.getenv(ENV_SHORTCUTS))) {
            log("no desktop shortcut for " + packageName + ": " + ENV_SHORTCUTS + "=0");
            return false;
        }
        Properties record = shortcutOf(packageName);
        if (record == null || record.getProperty("link") == null) {
            // A copy of the Start menu shortcut: none without one (no launcher activity, not
            // an installed Gesher; registerQuietly said why).
            log("no desktop shortcut for " + packageName + ": it has no Start menu shortcut");
            return false;
        }
        String desktop = Shell.desktopFolder();
        if (desktop == null || desktop.isEmpty()) {
            log("desktop shortcut for " + packageName + " failed: no Desktop folder");
            return false;
        }
        String label = record.getProperty("label", packageName);
        String old = record.getProperty("desktop_link");
        String oldReceipt = record.getProperty("desktop_link_receipt");
        String mine = isDesktopLink(old) && Shell.checkDesktopShortcut(old, oldReceipt, false)
                ? old : null;
        String link = linkPath(desktop, label, packageName, mine);
        if (!isDesktopLink(link)) {
            // Never make a link that uninstall would not remove.
            log("desktop shortcut for " + packageName + " failed: " + link
                    + " is not a shortcut in the Desktop folder");
            return false;
        }
        if (link.equalsIgnoreCase(mine)) return Shell.checkDesktopShortcut(link, oldReceipt, false);
        String gesher = installDir();
        String systemRoot = System.getenv("SystemRoot");
        if (systemRoot == null || systemRoot.isEmpty()) systemRoot = "C:\\Windows";
        String psExe = systemRoot + "\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
        String psScript = gesher + "\\gesher-app.ps1";
        String launchExe = gesher + "\\gesher-launch.exe";
        // As the Start menu shortcut (register).
        boolean viaLauncher = Shell.exists(launchExe);
        String target = viaLauncher ? launchExe : Shell.exists(psExe) ? psExe : "powershell.exe";
        String arguments = viaLauncher ? "launch " + packageName
                : "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + psScript
                        + "\" launch " + packageName;
        String id = record.getProperty("app_user_model_id", appUserModelId(packageName));
        String receipt = Shell.createDesktopShortcut(link, target, arguments, gesher,
                record.getProperty("icon", ""), text("run_app", label + " (" + packageName + ")"),
                id);
        if (receipt == null) {
            log("could not create desktop shortcut " + link + " for " + packageName);
            return false;
        }
        record.setProperty("desktop_link", link);
        record.setProperty("desktop_link_receipt", receipt);
        try {
            Device.write(new File(shellDir(packageName), RECORD), record);
        } catch (Exception failure) {
            Shell.checkDesktopShortcut(link, receipt, true);
            throw failure;
        }
        if (mine != null) Shell.checkDesktopShortcut(mine, oldReceipt, true);
        log("desktop shortcut " + link + ": " + label + ", AppUserModelID " + id);
        return true;
    }

    /** Whether {@code path} is a .lnk directly in the user's Desktop folder. */
    static boolean isDesktopLink(String path) {
        if (path == null || path.isEmpty()) return false;
        String desktop = Shell.desktopFolder();
        if (desktop == null || desktop.isEmpty()) return false;
        String prefix = desktop.replace('/', '\\');
        if (!prefix.endsWith("\\")) prefix += "\\";
        String normalized = path.replace('/', '\\');
        if (!normalized.regionMatches(true, 0, prefix, 0, prefix.length())) return false;
        String name = normalized.substring(prefix.length());
        // A label may start with a dot (".NET Tools.lnk"): only the name before .lnk must
        // not be empty, so that every link createDesktopLink makes is one this accepts.
        return name.length() > ".lnk".length() && name.indexOf('\\') < 0
                && name.indexOf(':') < 0 && name.toLowerCase(Locale.ROOT).endsWith(".lnk");
    }

    /** Whether the package's recorded desktop shortcut is there (apk-info). */
    public static boolean hasDesktopLink(String packageName) {
        try {
            Properties record = shortcutOf(packageName);
            String link = record != null ? record.getProperty("desktop_link") : null;
            return link != null && !portableMode() && isDesktopLink(link)
                    && Shell.checkDesktopShortcut(link, record.getProperty("desktop_link_receipt"), false);
        } catch (Throwable t) {
            return false;
        }
    }

    /** Removes the recorded desktop shortcut: that path only, in the Desktop folder. */
    private static void removeDesktopLink(Properties shortcut) {
        if (portableMode()) return;  // a copied profile's record: not this PC's link
        String link = shortcut != null ? shortcut.getProperty("desktop_link") : null;
        if (link == null) return;
        if (!isDesktopLink(link)) {
            log("the recorded desktop shortcut " + link + " is not in the Desktop folder: left");
            return;
        }
        if (Shell.checkDesktopShortcut(link, shortcut.getProperty("desktop_link_receipt"), true)) {
            log("removed the desktop shortcut " + link);
        }
    }

    // --- dynamic shortcuts ---------------------------------------------------------------

    private static final String DYNAMIC_RECORD = "dynamic-shortcuts.properties";

    private static void dynamicPackage(String pkg) {
        if (pkg == null || !pkg.matches("[A-Za-z0-9_]+(?:\\.[A-Za-z0-9_]+)*")) {
            throw new IllegalArgumentException("Invalid shortcut package");
        }
    }

    /** Fixed-width opaque keys keep arbitrary app IDs out of Windows command lines. */
    public static String dynamicKey(String pkg, String id) {
        dynamicPackage(pkg); java.util.Objects.requireNonNull(id, "shortcutId");
        try {
            byte[] bytes = java.security.MessageDigest.getInstance("SHA-256").digest(
                    (pkg + "\u0000" + id).getBytes(java.nio.charset.StandardCharsets.UTF_8));
            return libcore.util.HexEncoding.encodeToString(bytes, false);
        } catch (java.security.NoSuchAlgorithmException e) { throw new AssertionError(e); }
    }

    private static File dynamicFile(String pkg) {
        return new File(Device.dataDir(), "system/dynamic-shortcuts/" + dynamicKey(pkg, "") + ".properties");
    }

    public static synchronized Properties dynamicShortcutsOf(String pkg) {
        File file = dynamicFile(pkg);
        if (file.length() > 2097152) return new Properties();
        try { Properties value = Device.read(file); return value == null ? new Properties() : value; }
        catch (Exception malformed) { return new Properties(); }
    }

    /** Shortcut launch authority stays within the publishing package; host URI grants are never inherited. */
    public static Intent dynamicIntent(String pkg, Intent source) {
        dynamicPackage(pkg); java.util.Objects.requireNonNull(source, "shortcut intent");
        if (source.getSelector() != null || source.getClipData() != null || Intent.ACTION_CHOOSER.equals(source.getAction())
                || (source.getPackage() != null && !pkg.equals(source.getPackage()))
                || (source.getComponent() != null && !pkg.equals(source.getComponent().getPackageName()))) {
            throw new SecurityException("Shortcut intent leaves its publisher package");
        }
        Intent result = new Intent(source);
        result.setPackage(pkg);
        result.setFlags(result.getFlags() & ~Intent.IMMUTABLE_FLAGS);
        return result;
    }

    private static ShortcutInfo readDynamic(String pkg, String key, Properties values) {
        if (!key.matches("[0-9a-f]{64}")) throw new IllegalArgumentException("Invalid shortcut key");
        String id = values.getProperty(key + ".id");
        String encoded = values.getProperty(key + ".payload");
        if (id == null || !key.equals(dynamicKey(pkg, id)) || encoded == null || encoded.length() > 350000) return null;
        android.os.Parcel parcel = android.os.Parcel.obtain();
        try {
            byte[] bytes = java.util.Base64.getDecoder().decode(encoded);
            parcel.unmarshall(bytes, 0, bytes.length); parcel.setDataPosition(0);
            ShortcutInfo info = ShortcutInfo.CREATOR.createFromParcel(parcel);
            if (!pkg.equals(info.getPackage()) || !id.equals(info.getId()) || info.getUserId() != 0) return null;
            for (Intent intent : info.getIntents()) dynamicIntent(pkg, intent);
            return info;
        } finally { parcel.recycle(); }
    }

    public static synchronized List<ShortcutInfo> loadDynamicShortcuts(String pkg, String identity) {
        Properties values = dynamicShortcutsOf(pkg);
        List<ShortcutInfo> result = new java.util.ArrayList<>();
        if (identity == null || !identity.equals(values.getProperty("publisher"))) return result;
        for (String name : values.stringPropertyNames()) if (name.matches("[0-9a-f]{64}\\.id")) {
            try {
                ShortcutInfo info = readDynamic(pkg, name.substring(0, name.length() - 3), values);
                if (info != null) result.add(info);
            } catch (RuntimeException malformed) { return new java.util.ArrayList<>(); }
        }
        result.sort(java.util.Comparator.comparingInt(ShortcutInfo::getRank).thenComparing(ShortcutInfo::getId));
        return result;
    }

    public static synchronized Intent dynamicShortcutIntent(String pkg, String key, String identity) {
        Properties values = dynamicShortcutsOf(pkg);
        if (identity == null || !identity.equals(values.getProperty("publisher"))) throw new SecurityException("Shortcut publisher changed");
        ShortcutInfo info = readDynamic(pkg, key, values);
        if (info == null || !info.isEnabled()) throw new IllegalArgumentException("Shortcut is missing or disabled");
        return dynamicIntent(pkg, info.getIntent());
    }

    private static String dynamicLabel(String value) {
        String clean = value.replaceAll("[\\p{Cntrl}\\\\/:*?\"<>|]", "_").trim();
        if (clean.isEmpty()) clean = "Shortcut";
        return clean.length() > 48 ? clean.substring(0, 48) : clean;
    }

    private static String dynamicFolder() {
        String programs = Shell.programsFolder();
        return programs == null ? null : programs + "\\" + FOLDER;
    }

    public static String dynamicArguments(String pkg, String id) {
        return "launch " + pkg + " --shortcut " + dynamicKey(pkg, id);
    }

    /** Only an immediate child carrying this publisher/ID's hash is owned by this API. */
    public static boolean ownedDynamicLink(String pkg, String id, String path) {
        String programs = Shell.programsFolder();
        if (programs == null || path == null) return false;
        String normalized = path.replace('/', '\\');
        String prefix = null;
        for (String language : new String[]{"en", "he"}) {
            String candidate = (programs + "\\" + UiMessages.text("apps_folder", language)).replace('/', '\\') + "\\";
            if (normalized.regionMatches(true, 0, candidate, 0, candidate.length())) { prefix = candidate; break; }
        }
        if (prefix == null) return false;
        String file = normalized.substring(prefix.length());
        return !file.contains("\\") && !file.contains(":") && file.endsWith(" [" + dynamicKey(pkg, id).substring(0, 32) + "].lnk");
    }

    private static boolean removeDynamicLink(String pkg, String id, String path) {
        return portableMode() || !ownedDynamicLink(pkg, id, path) || Shell.removeFile(path);
    }
    private static boolean sameDynamicLink(String first, String second) {
        return first == null ? second == null : second != null && first.replace('/', '\\').equalsIgnoreCase(second.replace('/', '\\'));
    }

    public static synchronized boolean syncDynamicShortcuts(String pkg, List<ShortcutInfo> shortcuts, String identity) {
        if (identity == null || shortcuts == null || shortcuts.size() > 15) throw new IllegalArgumentException("Invalid shortcut snapshot");
        Properties previous = dynamicShortcutsOf(pkg), next = new Properties();
        next.setProperty("publisher", identity);
        next.setProperty("package", pkg);
        int encodedBytes = 0;
        for (ShortcutInfo info : shortcuts) {
            String key = dynamicKey(pkg, info.getId());
            for (Intent intent : info.getIntents()) dynamicIntent(pkg, intent);
            android.os.Parcel parcel = android.os.Parcel.obtain();
            try {
                info.writeToParcel(parcel, 0);
                if (parcel.hasFileDescriptors()) throw new IllegalArgumentException("Shortcut has file descriptors");
                byte[] bytes = parcel.marshall();
                if (bytes.length > 262144) throw new IllegalArgumentException("Shortcut is too large");
                encodedBytes += bytes.length;
                if (encodedBytes > 1048576) throw new IllegalArgumentException("Shortcut snapshot is too large");
                next.setProperty(key + ".id", info.getId());
                next.setProperty(key + ".payload", java.util.Base64.getEncoder().encodeToString(bytes));
            } finally { parcel.recycle(); }
        }
        java.util.Map<String,String> created = new java.util.LinkedHashMap<>();
        try {
            Properties app = shortcutOf(pkg);
            String gesher = installDir(), script = gesher + "\\gesher-app.ps1";
            boolean shellEnabled = !portableMode() && !"0".equals(System.getenv(ENV_SHORTCUTS))
                    && Shell.exists(script);
            if (shellEnabled) {
                String folder = dynamicFolder();
                if (folder == null || !Shell.makeDirectories(folder)) return false;
                String system = System.getenv("SystemRoot"); if (system == null) system = "C:\\Windows";
                String launch = gesher + "\\gesher-launch.exe";
                boolean viaLauncher = Shell.exists(launch);
                String target = viaLauncher ? launch : system + "\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
                String label = app == null ? pkg : app.getProperty("label", pkg);
                String icon = app == null ? "" : app.getProperty("icon", "");
                for (ShortcutInfo info : shortcuts) if (info.isEnabled()) {
                    String key = dynamicKey(pkg, info.getId());
                    String link = folder + "\\" + dynamicLabel(label) + " - " + dynamicLabel(info.getShortLabel().toString()) + " [" + key.substring(0, 32) + "].lnk";
                    String args = dynamicArguments(pkg, info.getId());
                    if (!viaLauncher) args = "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + script + "\" " + args;
                    String description = info.getLongLabel() == null ? info.getShortLabel().toString() : info.getLongLabel().toString();
                    if (Shell.createShortcut(link, target, args, gesher, icon, description, appUserModelId(pkg)) != 0) throw new java.io.IOException("Shortcut creation failed");
                    created.put(info.getId(), link); next.setProperty(key + ".link", link);
                }
            }
            File file = dynamicFile(pkg);
            if (!file.getParentFile().isDirectory() && !file.getParentFile().mkdirs()) throw new java.io.IOException("Shortcut state directory unavailable");
            Device.write(file, next);
        } catch (Exception failure) {
            for (java.util.Map.Entry<String,String> entry : created.entrySet()) {
                String key = dynamicKey(pkg, entry.getKey());
                if (!sameDynamicLink(entry.getValue(), previous.getProperty(key + ".link"))) removeDynamicLink(pkg, entry.getKey(), entry.getValue());
            }
            return false;
        }
        // Keep failed cleanup records for retry; launch lookup still requires a payload.
        for (String name : previous.stringPropertyNames()) if (name.endsWith(".link")) {
            String prefix = name.substring(0, name.length() - 5), id = previous.getProperty(prefix + ".id");
            String key = prefix.startsWith("retired.") ? prefix.substring(8) : prefix;
            String link = previous.getProperty(name);
            if (id != null && key.equals(dynamicKey(pkg, id)) && !sameDynamicLink(link, next.getProperty(key + ".link"))
                    && !removeDynamicLink(pkg, id, link)) {
                next.setProperty("retired." + key + ".id", id);
                next.setProperty("retired." + key + ".link", link);
            }
        }
        try { Device.write(dynamicFile(pkg), next); } catch (java.io.IOException ignored) { }
        return true;
    }

    public static synchronized void removeAllDynamicShortcuts(String pkg) {
        Properties values = dynamicShortcutsOf(pkg);
        // Revoke launch lookup before shell cleanup: a busy .lnk must never
        // preserve a callable capability after package removal.
        Properties retired = new Properties();
        for (String name : values.stringPropertyNames()) if (name.endsWith(".id") || name.endsWith(".link")) {
            retired.setProperty(name, values.getProperty(name));
        }
        File file = dynamicFile(pkg);
        if (file.exists()) {
            try { Device.write(file, retired); }
            catch (java.io.IOException failure) { throw new IllegalStateException("Cannot retire dynamic shortcut state", failure); }
        }
        boolean removed = true;
        for (String name : values.stringPropertyNames()) if (name.endsWith(".link")) {
            String prefix = name.substring(0, name.length() - 5);
            String id = values.getProperty(prefix + ".id");
            if (id != null) removed &= removeDynamicLink(pkg, id, values.getProperty(name));
        }
        if (!removed) { log("dynamic shortcut shell cleanup needs retry for " + pkg); return; }
        if (file.exists() && !file.delete()) throw new IllegalStateException("Dynamic shortcut state cleanup failed");
    }


    // --- URL protocols -------------------------------------------------------------------

    private static final String PROTOCOLS = "url-protocols.properties";

    /**
     * Schemes that are never an app's own on Windows, whatever its filters say: the web's,
     * mail's, files' and Android's own (Windows' browser, mail and phone apps open them).
     */
    private static final Set<String> SYSTEM_SCHEMES = Set.of("http", "https", "mailto",
            "file", "ftp", "content", "android.resource", "intent", "javascript", "data",
            "about", "blob", "ws", "wss", "tel", "sms", "smsto", "mms", "mmsto", "geo", "market",
            "android-app");

    /** The URL protocols recorded for the package, or null. */
    public static Properties urlProtocolsOf(String packageName) {
        try {
            return Device.read(new File(shellDir(packageName), PROTOCOLS));
        } catch (Throwable t) {
            return null;
        }
    }

    /**
     * The custom schemes of the package's BROWSABLE VIEW filters, lower case, as Windows
     * names URL protocols: a letter, then letters, digits, '+', '-' or '.' (at least two
     * characters: one is a drive letter). Not {@link #SYSTEM_SCHEMES}.
     */
    static Set<String> customSchemes(ApkPackage pkg) {
        Set<String> schemes = new LinkedHashSet<>();
        for (ParsedActivity a : pkg.parsed.getActivities()) {
            for (ParsedIntentInfo info : a.getIntents()) {
                IntentFilter filter = info.getIntentFilter();
                if (!filter.hasAction(Intent.ACTION_VIEW)
                        || !filter.hasCategory(Intent.CATEGORY_BROWSABLE)) {
                    continue;
                }
                Iterator<String> it = filter.schemesIterator();
                while (it != null && it.hasNext()) {
                    String scheme = it.next().toLowerCase(Locale.ROOT);
                    if (scheme.matches("[a-z][a-z0-9+.-]+") && !SYSTEM_SCHEMES.contains(scheme)) {
                        schemes.add(scheme);
                    }
                }
            }
        }
        return schemes;
    }

    /**
     * After {@code packageName} was installed or updated ({@code changed}), or found installed,
     * with its code in {@code codePath}: registers the URL protocols of its custom schemes
     * ({@link #customSchemes}) and removes those it no longer declares, unless its record is
     * up to date. A scheme another program (or another package) has is left to it. Logs
     * what it did; never throws.
     */
    public static void registerUrlProtocolsQuietly(String packageName, String codePath,
            boolean changed) {
        try {
            registerUrlProtocols(packageName, codePath, changed);
        } catch (Throwable t) {
            log("no URL protocols for " + packageName + ": " + t);
        }
    }

    private static void registerUrlProtocols(String packageName, String codePath,
            boolean changed) throws Exception {
        if (portableMode() || "0".equals(System.getenv(ENV_SHORTCUTS))) return;
        String gesher = installDir();
        String systemRoot = System.getenv("SystemRoot");
        if (systemRoot == null || systemRoot.isEmpty()) systemRoot = "C:\\Windows";
        String psExe = systemRoot + "\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
        String psScript = gesher + "\\gesher-app.ps1";
        String launchExe = gesher + "\\gesher-launch.exe";
        if (!Shell.exists(psScript)) return;  // not an installed Gesher (register says so)
        // The shortcut's way (register): gesher-launch.exe, else powershell.
        boolean viaLauncher = Shell.exists(launchExe);
        String kind = viaLauncher ? "launcher" : "powershell";
        Properties old = urlProtocolsOf(packageName);
        if (!changed && old != null && codePath.equals(old.getProperty("code"))
                && kind.equals(old.getProperty("target"))
                && UiText.language().equals(old.getProperty("ui_language"))) {
            return;  // up to date
        }
        Set<String> schemes = customSchemes(ApkPackage.parseCodeDirectory(codePath));
        String command = viaLauncher
                ? "\"" + launchExe + "\" view " + packageName + " \"%1\""
                : "\"" + (Shell.exists(psExe) ? psExe : "powershell.exe")
                        + "\" -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \""
                        + psScript + "\" view " + packageName + " \"%1\"";
        File ico = new File(shellDir(packageName), ICON);
        String icon = ico.isFile() ? Zygote.windowsPath(ico.getPath()) : gesher + "\\gesher.ico";
        Set<String> registered = new LinkedHashSet<>();
        for (String scheme : schemes) {
            int hr = Shell.registerUrlProtocol(scheme, packageName,
                    text("url_protocol", scheme, packageName),
                    command, icon);
            if (hr == 0) {
                registered.add(scheme);
                log("URL protocol " + scheme + ": " + command);
            } else if (hr == Shell.ALREADY_EXISTS) {
                String owner = Shell.urlProtocolOwner(scheme);
                log("URL protocol " + scheme + ": not registered for " + packageName + ", it is "
                        + (owner != null ? owner + "'s" : "another program's"));
            } else {
                log(String.format("URL protocol %s: not registered for %s: HRESULT 0x%08x",
                        scheme, packageName, hr));
            }
        }
        // Those the package no longer declares (an update).
        String oldSchemes = old != null ? old.getProperty("schemes", "") : "";
        for (String scheme : oldSchemes.split(",")) {
            if (!scheme.isEmpty() && !registered.contains(scheme)
                    && Shell.unregisterUrlProtocol(scheme, packageName) == 0) {
                log("URL protocol " + scheme + ": removed (" + packageName
                        + " no longer declares it)");
            }
        }
        Properties record = new Properties();
        record.setProperty("package", packageName);
        record.setProperty("code", codePath);
        record.setProperty("target", kind);
        record.setProperty("schemes", String.join(",", registered));
        record.setProperty("ui_language", UiText.language());
        File dir = shellDir(packageName);
        dir.mkdirs();
        Device.write(new File(dir, PROTOCOLS), record);
    }

    /**
     * Before uninstalling {@code packageName}, {@link #urlProtocolsOf} it; after, this removes
     * its URL protocols (those still its own). Logs what it did; never throws.
     */
    public static void unregisterUrlProtocolsQuietly(String packageName, Properties record) {
        try {
            if (record == null) return;
            for (String scheme : (portableMode() ? "" : record.getProperty("schemes", "")).split(",")) {
                if (scheme.isEmpty()) continue;
                int hr = Shell.unregisterUrlProtocol(scheme, packageName);
                if (hr == 0) {
                    log("removed the URL protocol " + scheme + " of " + packageName);
                } else if (hr != 1) {  // 1 (S_FALSE): no longer its own
                    log(String.format("the URL protocol %s of %s was not removed: HRESULT 0x%08x",
                            scheme, packageName, hr));
                }
            }
            new File(shellDir(packageName), PROTOCOLS).delete();
        } catch (Throwable t) {
            log("the URL protocols of " + packageName + " were not removed: " + t);
        }
    }

    // --- the .apk files' icons ---------------------------------------------------------

    /**
     * The APK files Gesher installed, for the .apk file type's icon handler
     * (compat/shell/gesher_shellext.cc): a line per file, its size, its last write time
     * (milliseconds), the app's .ico (a Windows path) and the package, tab-separated.
     */
    private static final String APK_ICONS = "system/apk-icons.list";
    /** Lines kept: the most recent files. */
    private static final int APK_ICONS_KEPT = 256;

    /**
     * After {@code packageName} was installed from {@code apk} (and {@link #registerQuietly}
     * made its icon): Explorer shows that file with the app's icon. Never throws.
     */
    public static void rememberApkQuietly(String packageName, File apk) {
        try {
            File ico = new File(shellDir(packageName), ICON);
            // Keep the installed package identity even when it uses Gesher's icon:
            // a first-launch splash needs that identity after installation completes.
            String iconPath = ico.isFile() ? Zygote.windowsPath(ico.getPath())
                    : installDir() + "\\gesher.ico";
            String line = apk.length() + "\t" + apk.lastModified() + "\t"
                    + iconPath + "\t" + packageName;
            rewriteApkIcons(null, line);
            Shell.notifyChanged(Zygote.windowsPath(apk.getAbsolutePath()));
        } catch (Throwable t) {
            log("no Explorer icon for " + apk + ": " + t);
        }
    }

    /**
     * The icons {@link #apkIcon} drew for APK files of apps not installed: {@code
     * <size>-<time>.ico}, as long as a line of the list names them.
     */
    private static final String APK_ICON_CACHE = "system/apk-icons";
    /** A drawn icon no line names is removed once it is this old (ms). */
    private static final long APK_ICON_CACHE_GRACE_MS = 10 * 60_000L;

    /**
     * {@code gesher-app apk-icon APK}, also accepting split APK bundles, what the icon
     * handler runs for a file it has no
     * icon of (gesher_shellext.dll, in the background, at most twice at once): draws the
     * app's icon as {@link #registerQuietly} does, without installing the app, into
     * {@code <data>/system/apk-icons/<size>-<time>.ico}, records the file in the list, and
     * tells the shell the file changed. A file that is no APK, or whose icon cannot be drawn,
     * is recorded with Gesher's icon, so it is not tried again until it changes. Returns the
     * exit code: 0 when the file is recorded.
     */
    public static int apkIcon(File apk) {
        return apkIcon(apk, null, null);
    }

    /** What {@link #apkIcon} read of the file, for {@link #apkInfo}. */
    private static final class ApkFacts {
        String packageName;
        long versionCode;
        String versionName;
        String label;
        /** The drawn .ico (a Windows path), or null. */
        String icon;
        /** Why the file was not read as an app, or null. */
        String error;
    }

    private static int apkIcon(File apk, ApkFacts facts, File promptIcon) {
        long size = apk.length();
        long time = apk.lastModified();
        if (!apk.isFile() || size == 0) {
            apkIconLog(apk + ": no such file, or empty");
            if (facts != null) facts.error = "no such file, or empty";
            return 1;
        }
        String windowsApk = Zygote.windowsPath(apk.getAbsolutePath());
        String iconPath = null;
        String packageName = "-";
        String what;
        try (IconApks inputs = IconApks.open(apk)) {
            if (ApkPackage.PLATFORM_PACKAGE.equals(
                    ApkPackage.declaredPackageName(new File(inputs.base)))) {
                // framework-res.apk (Gesher's own, beside the runtime): the platform's
                // resources, not an app; no app package may be "android".
                throw new PlatformPackage();
            }
            ApkPackage pkg = ApkPackage.parse(inputs.base);
            packageName = pkg.packageName;
            AppIcon icon = AppIcon.load(inputs.paths, pkg.applicationInfo(0),
                    launcherActivity(pkg));
            if (icon.hasImages()) {
                File ico = promptIcon != null ? promptIcon
                        : new File(new File(Device.dataDir(), APK_ICON_CACHE), size + "-" + time + ".ico");
                if (promptIcon != null) java.nio.file.Files.write(ico.toPath(), icon.ico());
                else icon.writeIco(ico);
                iconPath = Zygote.windowsPath(ico.getPath());
                what = packageName + " (" + icon.label + "): " + iconPath + " from "
                        + icon.source;
            } else {
                what = packageName + ": no icon drawn (" + icon.source + ")";
            }
            if (facts != null) {
                facts.packageName = packageName;
                facts.versionCode = pkg.versionCode();
                facts.versionName = pkg.parsed.getVersionName();
                facts.label = icon.label;
                facts.icon = iconPath;
            }
        } catch (PlatformPackage p) {
            what = "the Android platform's resources (package android), not an app";
            if (facts != null) facts.error = what;
        } catch (Throwable t) {
            what = "not read: " + t;
            if (facts != null) facts.error = String.valueOf(t);
        }
        if (apk.length() != size || apk.lastModified() != time) {
            // Changed meanwhile: the handler asks again for the file as it is now.
            apkIconLog(windowsApk + ": changed while it was read; " + what);
            if (facts != null) facts.error = "the file changed while it was read";
            return 1;
        }
        // The consent prompt's icon is private to this snapshot. Explorer should never
        // be told to cache the identity of the temporary package.
        if (promptIcon != null) return 0;
        if (iconPath == null) {
            iconPath = installDir() + "\\gesher.ico";
            what += "; Gesher's icon";
        }
        try {
            rewriteApkIcons(null, size + "\t" + time + "\t" + iconPath + "\t" + packageName);
        } catch (Throwable t) {
            apkIconLog(windowsApk + ": " + what + "; not recorded: " + t);
            return 1;
        }
        try {
            Shell.notifyChanged(windowsApk);
        } catch (Throwable t) {
            // The handler tells the shell too.
        }
        apkIconLog(windowsApk + ": " + what);
        return 0;
    }

    /**
     * {@code gesher-app apk-info APK OUT [SNAPSHOT_DIR]}, what gesher-launch runs before it asks the user to
     * install an APK or split APK bundle opened from Explorer: reads the file as {@link
     * #apkIcon} does (drawing its icon beside the result), without installing it or
     * starting the device, and writes {@code out} (UTF-8), a {@code key=value}
     * line each: {@code package}, {@code version_code}, {@code version_name}, {@code label},
     * {@code icon} (the drawn .ico, when there is one), {@code installed_version_code} and
     * {@code installed_version_name} (when the package is installed: its installed base.apk,
     * from packages.list) and {@code desktop_shortcut=1} (when its recorded desktop shortcut
     * is there). If a snapshot directory is given, capture the inputs before reading
     * them and include {@code inputs_sha256}. Throws when the file cannot be read as an app.
     */
    public static void apkInfo(File apk, File out, File snapshot) throws Exception {
        String snapshotDigest = null;
        if (snapshot != null) {
            snapshotDigest = HostInstallSnapshot.capture(apk, snapshot.toPath());
            apk = new File(snapshot, apk.getName());
        }
        ApkFacts facts = new ApkFacts();
        File target = out.getAbsoluteFile();
        int code = apkIcon(apk, facts, new File(target.getPath() + ".ico"));
        if (facts.packageName == null || facts.error != null || code != 0) {
            // The first line is the user's (gesher-launch shows it); the detail is for logs.
            throw new IllegalArgumentException(text("install_unreadable", apk.getName())
                    + "\n\n" + Zygote.windowsPath(apk.getAbsolutePath()) + ": "
                    + (facts.error != null ? facts.error : "not recorded"));
        }
        java.util.Map<String, String> values = new java.util.LinkedHashMap<>();
        values.put("package", facts.packageName);
        values.put("version_code", String.valueOf(facts.versionCode));
        if (snapshotDigest != null) values.put("inputs_sha256", snapshotDigest);
        values.put("version_name", facts.versionName != null ? facts.versionName : "");
        values.put("label", facts.label != null && !facts.label.isEmpty() ? facts.label
                : facts.packageName);
        if (facts.icon != null) values.put("icon", facts.icon);
        ApkPackage installed = installedBase(facts.packageName);
        if (installed != null) {
            values.put("installed_version_code", String.valueOf(installed.versionCode()));
            String name = installed.parsed.getVersionName();
            values.put("installed_version_name", name != null ? name : "");
        }
        if (hasDesktopLink(facts.packageName)) values.put("desktop_shortcut", "1");
        StringBuilder text = new StringBuilder();
        for (java.util.Map.Entry<String, String> e : values.entrySet()) {
            text.append(e.getKey()).append('=')
                    .append(e.getValue().replace('\r', ' ').replace('\n', ' ')).append('\n');
        }
        // The launcher reads this private report only after this command exits successfully.
        java.nio.file.Files.write(target.toPath(),
                text.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
        log("apk-info: " + facts.packageName + " " + values.get("version_code"));
    }

    /**
     * The installed base.apk of {@code packageName}, parsed, from the device's packages.list
     * (read without the device, as the system server reads it at startup); null when it is
     * not installed, or cannot be read (logged).
     */
    private static ApkPackage installedBase(String packageName) {
        File list = new File(Device.dataDir(), "system/packages.list");
        if (!list.isFile()) return null;
        try {
            for (String line : java.nio.file.Files.readAllLines(list.toPath(),
                    java.nio.charset.StandardCharsets.UTF_8)) {
                if (line.startsWith("#")) continue;
                String[] fields = line.split("\t", -1);
                if (fields.length < 4 || !fields[0].equals(packageName)) continue;
                // As Installer.resolveCodePath: this profile's own code directory first, even
                // when a copied profile's old absolute path still exists.
                File code = new File(fields[1]);
                String name = code.getName();
                if (!name.isEmpty() && !name.equals(".") && !name.equals("..")) {
                    File relocated = new File(
                            new File(new File(Device.dataDir()).getCanonicalFile(), "app"), name);
                    if (java.nio.file.Files.isDirectory(relocated.toPath(),
                            java.nio.file.LinkOption.NOFOLLOW_LINKS)
                            && relocated.equals(relocated.getCanonicalFile())) {
                        code = relocated;
                    }
                }
                File base = new File(code, "base.apk");
                if (!base.isFile()) {
                    log("apk-info: " + packageName + " is listed, but " + base + " is missing");
                    return null;
                }
                ApkPackage installed = ApkPackage.parse(base.getPath());
                if (!packageName.equals(installed.packageName)) {
                    log("apk-info: " + base + " is " + installed.packageName + ", not "
                            + packageName);
                    return null;
                }
                return installed;
            }
        } catch (Throwable t) {
            log("apk-info: the installed " + packageName + " was not read: " + t);
        }
        return null;
    }

    /** {@link #apkIcon}: the file is the platform package, recorded with Gesher's icon. */
    private static final class PlatformPackage extends Exception {
        PlatformPackage() {
            super(null, null, false, false);
        }
    }

    /** A line in {@code <logs>/apk-icons.log} (and on the output); never throws. */
    private static void apkIconLog(String message) {
        log("apk-icon: " + message);
        try {
            File file = new File(Device.logsDir(), "apk-icons.log");
            file.getParentFile().mkdirs();
            if (file.length() > 256 * 1024) file.delete();
            String line = new java.util.Date() + " " + message + System.lineSeparator();
            java.nio.file.Files.write(file.toPath(),
                    line.getBytes(java.nio.charset.StandardCharsets.UTF_8),
                    java.nio.file.StandardOpenOption.CREATE,
                    java.nio.file.StandardOpenOption.APPEND);
        } catch (Throwable t) {
            // Only a log.
        }
    }

    /**
     * The mutex every process holds while it rewrites the list: launchers, and the icon
     * handler's {@code apk-icon} runs.
     */
    private static String apkIconsLockName() {
        return "Local\\gesher-" + Integer.toHexString(
                Device.dataDir().toLowerCase(Locale.ROOT).hashCode()) + "-apk-icons";
    }

    /**
     * Drops the lines of {@code dropPackage} (but not the icons {@link #apkIcon} drew: they
     * are not its data directory's) or for {@code added}'s file, then adds it.
     */
    private static synchronized void rewriteApkIcons(String dropPackage, String added)
            throws java.io.IOException {
        long lock = Zygote.lock(apkIconsLockName(), 30_000);
        try {
            File list = new File(Device.dataDir(), APK_ICONS);
            File cache = new File(Device.dataDir(), APK_ICON_CACHE);
            String cachePrefix = Zygote.windowsPath(cache.getPath()).toLowerCase(Locale.ROOT)
                    + "\\";
            java.util.List<String> lines = new java.util.ArrayList<>();
            if (list.isFile()) {
                lines.addAll(java.nio.file.Files.readAllLines(list.toPath(),
                        java.nio.charset.StandardCharsets.UTF_8));
            }
            String addedKey = added != null ? key(added) : null;
            lines.removeIf(l -> l.isEmpty() || key(l).equals(addedKey)
                    || (dropPackage != null && l.endsWith("\t" + dropPackage)
                            && !icon(l).toLowerCase(Locale.ROOT).startsWith(cachePrefix)));
            if (added != null) lines.add(added);
            while (lines.size() > APK_ICONS_KEPT) lines.remove(0);
            list.getParentFile().mkdirs();
            // Explorer reads without this mutex. Publish a complete list so a reader
            // cannot mistake a partial write for a missing icon and cache the fallback.
            File tmp = File.createTempFile("apk-icons-", ".tmp", list.getParentFile());
            try {
                java.nio.file.Files.write(tmp.toPath(), lines,
                        java.nio.charset.StandardCharsets.UTF_8);
                java.nio.file.Files.move(tmp.toPath(), list.toPath(),
                        java.nio.file.StandardCopyOption.ATOMIC_MOVE,
                        java.nio.file.StandardCopyOption.REPLACE_EXISTING);
            } finally {
                tmp.delete();
            }
            // The drawn icons no line names any more (not one being drawn now: they are
            // written before their line).
            File[] drawn = cache.listFiles();
            if (drawn != null) {
                java.util.Set<String> named = new java.util.HashSet<>();
                for (String l : lines) named.add(icon(l).toLowerCase(Locale.ROOT));
                long now = System.currentTimeMillis();
                for (File f : drawn) {
                    if (!f.getName().endsWith(".ico")) continue;
                    if (named.contains(Zygote.windowsPath(f.getPath()).toLowerCase(Locale.ROOT))) {
                        continue;
                    }
                    if (now - f.lastModified() > APK_ICON_CACHE_GRACE_MS) f.delete();
                }
            }
        } finally {
            if (lock != 0) Zygote.unlock(lock);
        }
    }

    /** A line's file: its size and time. */
    private static String key(String line) {
        int first = line.indexOf('\t');
        int second = first < 0 ? -1 : line.indexOf('\t', first + 1);
        return second < 0 ? line : line.substring(0, second);
    }

    /** A line's .ico. */
    private static String icon(String line) {
        String k = key(line);
        if (k.length() >= line.length()) return "";
        int end = line.indexOf('\t', k.length() + 1);
        return end < 0 ? line.substring(k.length() + 1) : line.substring(k.length() + 1, end);
    }

    private static void removeShortcut(Properties shortcut) {
        if (portableMode()) return;
        String link = shortcut != null ? shortcut.getProperty("link") : null;
        if (link == null) return;
        if (Shell.exists(link)) {
            log(Shell.removeFile(link) ? "removed the Start menu shortcut " + link
                    : "cannot remove the Start menu shortcut " + link);
        }
        int slash = link.lastIndexOf('\\');
        if (slash > 0) {
            String parent = link.substring(0, slash);
            for (String language : UiMessages.supportedLanguages()) {
                if (parent.endsWith("\\" + UiMessages.text("apps_folder", language))) {
                    Shell.removeEmptyDirectory(parent);
                    break;
                }
            }
        }
    }

    /**
     * The shortcut's path: {@code <label>.lnk}, or {@code <label> (<package>).lnk} when another
     * app's shortcut has that name.
     */
    static String linkPath(String folder, String label, String packageName, String mine) {
        String name = fileName(label);
        String link = folder + "\\" + name + ".lnk";
        if (Shell.exists(link) && !link.equalsIgnoreCase(mine)) {
            link = folder + "\\" + name + " (" + packageName + ").lnk";
        }
        return link;
    }

    /** {@code label} as a Windows file name. */
    static String fileName(String label) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < label.length() && sb.length() < 80; i++) {
            char c = label.charAt(i);
            sb.append(c < 32 || "<>:\"/\\|?*".indexOf(c) >= 0 ? '_' : c);
        }
        String name = sb.toString().trim();
        while (name.endsWith(".") || name.endsWith(" ")) {
            name = name.substring(0, name.length() - 1);
        }
        if (name.isEmpty()) return text("android_app");
        String base = name.contains(".") ? name.substring(0, name.indexOf('.')) : name;
        if (base.toUpperCase(Locale.ROOT).matches("CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9]")) {
            name = name + "_";
        }
        return name;
    }

    /** Gesher's folder: dalvikvm.exe's. */
    private static String installDir() {
        String exe = Zygote.exePath();
        return exe.substring(0, exe.lastIndexOf('\\'));
    }

    private static ActivityInfo launcherActivity(ApkPackage pkg) {
        try {
            return pkg.launcherActivity(null);
        } catch (IllegalStateException e) {
            return null;
        }
    }

    // --- the tests' entry point -----------------------------------------------------------

    /**
     * {@code com.gesher.app.shell.AppShell icon APP.apk OUT.ico}: the label and the icon a
     * shortcut of the app gets, the icon written to OUT.ico (tests/windows/tracks/55-shell.ps1).
     * Exits 1 when no icon could be drawn.
     */
    public static void main(String[] args) {
        int code = 0;
        try {
            if (args.length != 3 || !args[0].equals("icon")) {
                System.err.println("usage: com.gesher.app.shell.AppShell icon APP.apk OUT.ico");
                code = 2;
            } else {
                String androidRoot = System.getenv("ANDROID_ROOT");
                if (androidRoot == null || androidRoot.isEmpty()) androidRoot = "/system";
                Main.bootstrap(TAG, androidRoot + "/build.prop",
                        androidRoot + "/framework/framework-res.apk");
                ApkPackage pkg = ApkPackage.parse(new File(args[1]).getAbsolutePath());
                AppIcon icon = AppIcon.load(pkg.apkPath, pkg.applicationInfo(0),
                        launcherActivity(pkg));
                log("label of " + pkg.packageName + ": " + icon.label);
                log("icon of " + pkg.packageName + ": " + icon.source);
                log("AppUserModelID of " + pkg.packageName + ": "
                        + appUserModelId(pkg.packageName));
                if (icon.hasImages()) {
                    icon.writeIco(new File(args[2]));
                    StringBuilder sizes = new StringBuilder();
                    for (int s : AppIcon.SIZES) {
                        sizes.append(sizes.length() > 0 ? "," : "").append(s);
                    }
                    log("wrote " + args[2] + ": " + AppIcon.SIZES.length + " sizes (" + sizes
                            + ")");
                } else {
                    code = 1;
                }
            }
        } catch (Throwable t) {
            System.out.flush();
            System.err.println(TAG + ": failed: " + t);
            t.printStackTrace();
            code = 1;
        }
        System.out.flush();
        System.err.flush();
        System.exit(code);
    }
}
