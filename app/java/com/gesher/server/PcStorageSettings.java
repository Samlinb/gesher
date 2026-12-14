/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.io.File;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Properties;
import java.util.Set;

/**
 * Settings and system-path blocklist for exposing PC user files and pre-selected
 * drives as non-system Android public storage volumes.
 */
public final class PcStorageSettings {
    private static final String SETTINGS_RELATIVE_PATH = "system/pc-storage.properties";

    private static final Set<String> BLOCKED_ROOT_ENTRIES = Set.of(
            "windows",
            "program files",
            "program files (x86)",
            "programdata",
            "recovery",
            "$recycle.bin",
            "system volume information",
            "boot",
            "efi",
            "perflogs",
            "msocache",
            "pagefile.sys",
            "hiberfil.sys",
            "swapfile.sys",
            "bootmgr",
            "bootnxt",
            "bootmgr.efi");

    private static final Set<String> BLOCKED_USER_ENTRIES = Set.of(
            "appdata",
            ".ssh",
            ".gnupg",
            ".aws",
            ".kube",
            ".azure",
            ".android",
            ".docker",
            ".config",
            ".git-credentials",
            ".netrc",
            "_netrc");

    private final boolean mEnabled;
    private final List<Character> mDrives;

    private PcStorageSettings(boolean enabled, List<Character> drives) {
        mEnabled = enabled;
        mDrives = Collections.unmodifiableList(drives);
    }

    public static PcStorageSettings load() {
        String snapshot = System.getenv("GESHER_DESKTOP_RESOURCES");
        if (snapshot != null && !snapshot.isEmpty())
            return from(Device.read(new File(snapshot, "pc-storage.properties")));
        return load(new File(Device.dataDir()));
    }

    public static PcStorageSettings load(File dataDir) {
        if (dataDir == null) {
            return new PcStorageSettings(false, List.of());
        }
        return from(Device.read(new File(dataDir, SETTINGS_RELATIVE_PATH)));
    }

    private static PcStorageSettings from(Properties props) {
        if (props == null || !PortableContext.acceptsSettings(props)) {
            return new PcStorageSettings(false, List.of());
        }
        boolean enabled = Boolean.parseBoolean(
                props.getProperty("pc_storage_enabled", "false").trim());
        List<Character> drives = parseDrives(props.getProperty("pc_drives", ""));
        return new PcStorageSettings(enabled, drives);
    }

    private static List<Character> parseDrives(String raw) {
        if (raw == null || raw.isEmpty()) {
            return List.of();
        }
        LinkedHashSet<Character> unique = new LinkedHashSet<>();
        for (String token : raw.split(",")) {
            String trimmed = token.trim().toUpperCase(Locale.ROOT);
            if (trimmed.length() == 1 || (trimmed.length() == 2 && trimmed.charAt(1) == ':')) {
                char c = trimmed.charAt(0);
                if (c >= 'A' && c <= 'Z') {
                    unique.add(c);
                }
            }
        }
        return new ArrayList<>(unique);
    }

    public boolean enabled() {
        return mEnabled;
    }

    public List<Character> drives() {
        return mDrives;
    }

    /**
     * The Windows user profile ({@code %USERPROFILE%}) as Gesher's Java code names it
     * (see {@link #gesherPath}), or {@code null} when the variable is unset.
     */
    public static File userProfileDir() {
        String desktop = System.getenv("GESHER_DESKTOP_USER_PROFILE");
        String profile = gesherPath(desktop == null || desktop.isEmpty() ? System.getenv("USERPROFILE") : desktop);
        return profile == null ? null : new File(profile);
    }

    /** The root of Windows drive {@code drive}, as Gesher names it: {@code /mnt/<drive>}. */
    public static File driveRoot(char drive) {
        char upper = Character.toUpperCase(drive);
        if (upper < 'A' || upper > 'Z') {
            throw new IllegalArgumentException("Invalid drive letter: " + drive);
        }
        return new File("/mnt/" + Character.toLowerCase(upper));
    }

    /**
     * Gesher's Linux name for a Windows host path. Gesher's libcore is Linux's: a
     * {@code java.nio} path splits only on {@code '/'} and knows no drives, so
     * {@code X:\a\b} (or {@code X:/a/b}) becomes {@code /mnt/x/a/b}, the name the
     * native path layer maps back to {@code X:\a\b} (compat/posix/src/path.cc
     * DrivePath). A drive-less absolute name ({@code /a/b}) is on the current drive,
     * as the native layer also reads it, and is kept. Returns {@code null} for an
     * empty value.
     */
    static String gesherPath(String host) {
        if (host == null || host.isEmpty()) {
            return null;
        }
        String path = host.replace('\\', '/');
        char first = path.charAt(0);
        boolean letter = (first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z');
        if (letter && path.length() >= 2 && path.charAt(1) == ':'
                && (path.length() == 2 || path.charAt(2) == '/')) {
            path = "/mnt/" + Character.toLowerCase(first) + path.substring(2);
        }
        return path;
    }

    /**
     * The real location of a host path in Gesher's naming: Windows syntax is
     * converted ({@link #gesherPath}), {@code '..'} is resolved lexically, and the
     * longest existing ancestor is replaced by its real path (junctions and links
     * followed; the native layer reports the current drive without its
     * {@code /mnt/<drive>} prefix).
     */
    static Path canonicalHostPath(Path path) {
        return ExternalStorageAccess.resolveRealOrAncestor(Paths.get(gesherPath(path.toString())));
    }

    /** Component-wise, case-insensitive (as Windows names are) {@code path.startsWith(prefix)}. */
    static boolean startsWithIgnoreCase(Path path, Path prefix) {
        if (path.isAbsolute() != prefix.isAbsolute()) {
            return false;
        }
        int count = prefix.getNameCount();
        if (path.getNameCount() < count) {
            return false;
        }
        for (int i = 0; i < count; i++) {
            if (!path.getName(i).toString().equalsIgnoreCase(prefix.getName(i).toString())) {
                return false;
            }
        }
        return true;
    }

    /**
     * Number of leading components naming the drive: 2 for {@code /mnt/<letter>},
     * 0 for a name on the current drive.
     */
    private static int driveComponents(Path path) {
        if (path.isAbsolute() && path.getNameCount() >= 2
                && "mnt".equals(path.getName(0).toString())) {
            String letter = path.getName(1).toString();
            if (letter.length() == 1) {
                char c = Character.toLowerCase(letter.charAt(0));
                if (c >= 'a' && c <= 'z') {
                    return 2;
                }
            }
        }
        return 0;
    }

    /**
     * Returns {@code true} if {@code path} is a Windows system directory/file,
     * a sensitive user-profile entry, or inside {@code dataDir} ({@code $ANDROID_DATA}).
     * Paths may be given in Windows syntax ({@code C:\Windows}) or in Gesher's
     * ({@code /mnt/c/Windows}, or {@code /Windows} on the current drive).
     */
    public static boolean isBlockedSystemPath(Path path, Path dataDir) {
        File profile = userProfileDir();
        return isBlockedSystemPath(path, dataDir, profile == null ? null : profile.toPath());
    }

    /**
     * Overload accepting an explicit {@code userProfile} directory for custom
     * {@code USERPROFILE} locations and testing.
     */
    public static boolean isBlockedSystemPath(Path path, Path dataDir, Path userProfile) {
        if (path == null || path.toString().isEmpty()) {
            return true;
        }
        Path target = canonicalHostPath(path);
        if (dataDir != null && !dataDir.toString().isEmpty()
                && startsWithIgnoreCase(target, canonicalHostPath(dataDir))) {
            return true;
        }
        int skip = driveComponents(target);
        int count = target.getNameCount();
        if (count > skip) {
            String first = target.getName(skip).toString().toLowerCase(Locale.ROOT);
            if (BLOCKED_ROOT_ENTRIES.contains(first)) {
                return true;
            }
            if (count > skip + 2 && "users".equals(first)
                    && isBlockedUserEntry(target.getName(skip + 2).toString())) {
                return true;
            }
        }
        if (userProfile != null && !userProfile.toString().isEmpty()) {
            Path profile = canonicalHostPath(userProfile);
            int profileCount = profile.getNameCount();
            if (startsWithIgnoreCase(target, profile) && count > profileCount
                    && isBlockedUserEntry(target.getName(profileCount).toString())) {
                return true;
            }
        }
        return false;
    }

    private static boolean isBlockedUserEntry(String entry) {
        String lower = entry.toLowerCase(Locale.ROOT);
        return BLOCKED_USER_ENTRIES.contains(lower) || lower.startsWith("ntuser.dat");
    }
}
