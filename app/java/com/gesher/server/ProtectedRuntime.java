/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.util.HexFormat;
import java.util.List;

/** Android's trusted side of the optional machine-installed runtime authority. */
public final class ProtectedRuntime {
    private ProtectedRuntime() {}

    /** Native startup state; an Android environment variable cannot enable this mode. */
    public static boolean enabled() {
        return Zygote.nativeProtectedRuntimeEnabled();
    }

    /** The authority reopens and pins every archive in this exact verified generation. */
    static ApkEnrollmentVerifier.Identity verify(ApkPackage pkg) throws Exception {
        Path apk = Path.of(pkg.apkPath).toAbsolutePath();
        if (!"base.apk".equals(apk.getFileName().toString())
                || !apk.equals(apk.toFile().getCanonicalFile().toPath())) {
            throw new SecurityException("Protected package needs a canonical base.apk");
        }
        ApkEnrollmentVerifier.Identity identity = ApkEnrollmentVerifier.verifyInstalled(
                apk.getParent(), pkg.packageName);
        java.util.Set<String> expected = new java.util.HashSet<>();
        expected.add("base.apk");
        String[] splitPaths = pkg.parsed.getSplitCodePaths();
        if (splitPaths != null) for (String split : splitPaths) {
            Path path = Path.of(split).toAbsolutePath();
            if (!path.getParent().equals(apk.getParent())
                    || !path.equals(path.toFile().getCanonicalFile().toPath())
                    || !expected.add(path.getFileName().toString())) {
                throw new SecurityException("Protected package has an inconsistent split generation");
            }
        }
        java.util.Set<String> actual = identity.archives().stream()
                .map(ApkEnrollmentVerifier.Archive::fileName).collect(java.util.stream.Collectors.toSet());
        if (!actual.equals(expected) || identity.versionCode() != pkg.versionCode()) {
            throw new SecurityException("Protected package does not match its complete code generation");
        }
        return identity;
    }

    static String[] archiveIdentity(ApkEnrollmentVerifier.Identity identity) {
        java.util.ArrayList<String> fields = new java.util.ArrayList<>();
        for (ApkEnrollmentVerifier.Archive archive : identity.archives()) {
            fields.add(archive.fileName()); fields.add(archive.sha256());
        }
        return fields.toArray(String[]::new);
    }

    static String signerDigest(ApkEnrollmentVerifier.Identity identity) throws Exception {
        return HexFormat.of().formatHex(MessageDigest.getInstance("SHA-256").digest(
                String.join("\n", identity.currentSignerSha256()).getBytes(StandardCharsets.UTF_8)));
    }

    static int spawn(PackageManagerService pm, ApkPackage pkg, String processName, long startSeq, int targetSdk,
            List<String> environment) throws Exception {
        ApkEnrollmentVerifier.Identity identity = verify(pkg);
        pm.preparePackageResources(pkg);
        // Publication is required before authority admission. A failed write
        // must prevent launch, including reuse of a previously enrolled profile.
        ExternalStorageAccess.syncPackage(pm, pkg);
        String signerDigest = signerDigest(identity);
        String installationOwner = java.util.UUID.fromString(pkg.enabledStateOwner()).toString();
        java.util.ArrayList<String> authorizedEnvironment = new java.util.ArrayList<>();
        for (String value : environment) {
            String key = value.substring(0, value.indexOf('=') < 0 ? value.length() : value.indexOf('='));
            if (key.equalsIgnoreCase("GESHER_INET") || key.equalsIgnoreCase("GESHER_LAN")
                    || key.equalsIgnoreCase("GESHER_HOST_LOOPBACK")
                    || key.equalsIgnoreCase("GESHER_ISOLATION_APPROVED")) continue;
            authorizedEnvironment.add(value);
        }
        boolean internet = pkg.parsed.getRequestedPermissions().contains(android.Manifest.permission.INTERNET);
        authorizedEnvironment.add("GESHER_INET=" + (internet ? "1" : "0"));
        authorizedEnvironment.add("GESHER_LAN=" + (internet && NetworkAccess.localNetwork(pkg) ? "1" : "0"));
        authorizedEnvironment.add("GESHER_HOST_LOOPBACK=" + (internet && NetworkAccess.hostLoopback(pkg) ? "1" : "0"));
        authorizedEnvironment.add("GESHER_ISOLATION_APPROVED=" + (SandboxOptOut.isApproved(pkg) ? "1" : "0"));
        int pid = Zygote.nativeSpawnProtected(pkg.packageName, processName,
                Zygote.windowsPath(pkg.apkPath), identity.archives().get(0).sha256(), signerDigest,
                installationOwner, archiveIdentity(identity), pkg.uid(), targetSdk, startSeq, authorizedEnvironment.stream()
                        // These are derived from the service's sealed realm and exact
                        // process record. The remaining presentation/network settings
                        // pass through its independently enforced allowlist.
                        .filter(value -> !value.startsWith("GESHER_BINDER=")
                                && !value.startsWith("GESHER_UID=")
                                && !value.startsWith("GESHER_BINDER_UID=")
                                && !value.startsWith("GESHER_APP_PACKAGE=")
                                && !value.startsWith("GESHER_LOG_FILE="))
                        .toArray(String[]::new));
        if (pid <= 0) {
            throw new IllegalStateException("Protected application launch failed: Win32 error " + -pid);
        }
        return pid;
    }

    /** Explicit companion entry point, using Windows' own elevation/consent flow. */
    public static void launch(String apkPath) {
        int error = Zygote.nativeStartProtectedRuntime(Zygote.windowsPath(
                Path.of(apkPath).toAbsolutePath().toString()));
        if (error != 0) {
            throw new IllegalStateException("Protected runtime launch failed: Win32 error " + error);
        }
    }
}
