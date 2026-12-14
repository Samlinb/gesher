/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.app.shell;

import com.gesher.app.Main;
import com.gesher.server.ProtectedRuntime;
import java.io.File;
import java.io.StringReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.util.Properties;

/** Fixed desktop-only helper. Receipts contain resources, never executable APK code. */
public final class PublicAppShell {
    private PublicAppShell() {}
    public static void main(String[] args) {
        int status = 1;
        try {
            if (args.length < 3 || args.length > 4) throw new IllegalArgumentException("Invalid public shell command");
            String androidRoot = System.getenv("ANDROID_ROOT");
            if (androidRoot == null || androidRoot.isEmpty()) throw new IllegalStateException("Missing installed runtime");
            Main.bootstrap("gesher-public-shell", androidRoot + "/build.prop", androidRoot + "/framework/framework-res.apk");
            if (ProtectedRuntime.enabled()) throw new SecurityException("Desktop user identity required");
            if (args[0].equals("identify") && args.length == 3) {
                AppShell.publicIdentify(new File(args[1]), Path.of(args[2]));
                System.exit(0);
            }
            if (args[0].equals("report-installed") && args.length == 4) {
                AppShell.completeInstalledApkInfo(Path.of(args[1]), Path.of(args[3]));
                System.exit(0);
            }
            AppShell.usePublicShellCache(new File(args[2]));
            if (args[0].equals("sync")) {
                if (args.length == 4 && !args[3].equals("--desktop-shortcut")) throw new IllegalArgumentException("Invalid desktop choice");
                Path receipt = Path.of(args[1]);
                if (!Files.isRegularFile(receipt, LinkOption.NOFOLLOW_LINKS) || Files.size(receipt) > 4 * 1024 * 1024)
                    throw new IllegalArgumentException("Invalid public receipt");
                byte[] bytes;
                try (var input = Files.newInputStream(receipt, LinkOption.NOFOLLOW_LINKS)) {
                    bytes = input.readNBytes(4 * 1024 * 1024 + 1);
                }
                if (bytes.length > 4 * 1024 * 1024) throw new IllegalArgumentException("Excessive public receipt");
                Properties metadata = new Properties();
                metadata.load(new StringReader(new String(bytes, StandardCharsets.UTF_8)));
                AppShell.registerPublic(metadata, args.length == 4);
            } else if (args[0].equals("remove") && args.length == 3) {
                String pkg = args[1];
                if (pkg.length() > 255 || !pkg.matches("[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+"))
                    throw new IllegalArgumentException("Invalid package name");
                AppShell.unregisterQuietly(pkg, AppShell.shortcutOf(pkg));
                AppShell.unregisterUrlProtocolsQuietly(pkg, AppShell.urlProtocolsOf(pkg));
                Path directory = Path.of(args[2]).toAbsolutePath().normalize().resolve(pkg);
                for (String leaf : new String[]{"metadata.properties", "icon.ico", "shortcut.properties",
                        "url-protocols.properties", "no-launcher-activity"})
                    Files.deleteIfExists(directory.resolve(leaf));
                try { Files.deleteIfExists(directory); }
                catch (java.nio.file.DirectoryNotEmptyException retained) { /* Unrelated desktop files remain. */ }
            } else throw new IllegalArgumentException("Unknown public shell operation");
            status = 0;
        } catch (Throwable failure) {
            System.err.println("Desktop package integration failed: " + failure);
        }
        System.out.flush(); System.err.flush(); System.exit(status);
    }
}
