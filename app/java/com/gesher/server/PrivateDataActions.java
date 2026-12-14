/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.content.pm.ApplicationInfo;
import java.io.IOException;
import java.io.FileOutputStream;
import java.nio.file.*;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.*;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/** Private data maintenance under the installer lock and native installation fence. */
final class PrivateDataActions {
    private PrivateDataActions() {}
    private static final class RecoveryRequired extends IOException {
        RecoveryRequired(Throwable cause) { super("Private data recovery is required before relaunch", cause); }
    }
    private static Path root() throws IOException { return Path.of(Device.dataDir()).toRealPath(); }
    private static Path journals() throws IOException { return root().resolve("system/private-maintenance"); }
    private static Path snapshots() throws IOException { return root().resolve("system/private-backups"); }
    private static String name(String value) {
        if (value == null || value.length() > 255 ||
                !value.matches("[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+"))
            throw new IllegalArgumentException("Invalid installed package");
        return value;
    }
    private static Path checked(Path path) throws IOException {
        Path boundary = root(), absolute = path.toAbsolutePath().normalize();
        if (absolute.equals(boundary) || !absolute.startsWith(boundary)) throw new IOException("Data outside private device");
        Path cursor = boundary;
        for (Path part : boundary.relativize(absolute)) {
            cursor = cursor.resolve(part);
            if (Files.exists(cursor, LinkOption.NOFOLLOW_LINKS) &&
                    (!cursor.toRealPath().equals(cursor) || Files.isSymbolicLink(cursor)))
                throw new IOException("Redirected private data path");
        }
        return absolute;
    }
    private static List<Path> data(ApkPackage pkg, boolean profile) throws IOException {
        LinkedHashSet<Path> paths = new LinkedHashSet<>();
        paths.add(checked(Path.of(pkg.credentialProtectedDataDir())));
        paths.add(checked(Path.of(pkg.deviceProtectedDataDir())));
        for (Path path : AppDataStorage.externalDirectories(root(), pkg.packageName)) paths.add(checked(path));
        if (profile) paths.add(checked(root().resolve("misc/profiles/cur/0").resolve(pkg.packageName)));
        return List.copyOf(paths);
    }
    private static void move(Path source, Path destination) throws IOException {
        checked(source); checked(destination);
        if (Files.exists(destination, LinkOption.NOFOLLOW_LINKS)) throw new IOException("Occupied maintenance destination");
        Files.createDirectories(destination.getParent());
        Files.move(source, destination, StandardCopyOption.ATOMIC_MOVE);
    }
    private static void remove(Path path) throws IOException {
        checked(path);
        if (!PackageRemovalStorage.deleteNoFollow(path)) throw new IOException("Private data cleanup is incomplete");
    }
    private static void restore(Path transaction, Properties journal) throws IOException {
        int count;
        try { count = Integer.parseInt(journal.getProperty("count", "-1")); }
        catch (NumberFormatException bad) { throw new IOException("Malformed maintenance inventory", bad); }
        if (count < 0 || count > 16) throw new IOException("Malformed maintenance inventory");
        for (int i = count - 1; i >= 0; --i) {
            Path saved = checked(transaction.resolve("item-" + i));
            String relative = journal.getProperty("path." + i);
            if (relative == null) throw new IOException("Missing maintenance inventory path");
            Path target = checked(root().resolve(relative));
            if (Files.exists(saved, LinkOption.NOFOLLOW_LINKS)) {
                if (Files.exists(target, LinkOption.NOFOLLOW_LINKS)) remove(target);
                move(saved, target);
            } else if ("false".equals(journal.getProperty("present." + i)) &&
                    Files.exists(target, LinkOption.NOFOLLOW_LINKS)) {
                remove(target);
            }
        }
        remove(transaction);
    }
    /** Called before private system-server admission/readiness, with no app peers. */
    static void recover(PackageManagerService packages) throws IOException {
        if (!ProtectedRuntime.enabled()) return;
        Path directory = checked(journals());
        if (!Files.exists(directory, LinkOption.NOFOLLOW_LINKS)) return;
        int count = 0;
        try (var children = Files.newDirectoryStream(directory)) {
            for (Path transaction : children) {
                if (++count > 256 || !transaction.getFileName().toString().matches("clear-[0-9a-f-]{36}"))
                    throw new IOException("Invalid maintenance recovery entry");
                checked(transaction);
                Properties journal = PrivateStateFile.read(transaction.resolve("journal"));
                if (journal == null) {
                    // Before journal publication there can be no moved data.
                    try (var items = Files.newDirectoryStream(transaction)) {
                        for (Path item : items) if (!item.getFileName().toString().startsWith(".private-state-"))
                            throw new IOException("Unjournaled private maintenance data");
                    }
                    remove(transaction); continue;
                }
                if (!"staging".equals(journal.getProperty("phase")) &&
                        !"committed".equals(journal.getProperty("phase")))
                    throw new IOException("Invalid maintenance recovery phase");
                if ("committed".equals(journal.getProperty("phase"))) { remove(transaction); continue; }
                ApkPackage pkg = packages.get(name(journal.getProperty("package")));
                if (pkg == null || !pkg.enabledStateOwner().equals(journal.getProperty("owner")))
                    throw new IOException("Maintenance recovery belongs to another installation");
                List<String> expected = data(pkg, true).stream().map(path -> rootRelative(path)).toList();
                for (int i = 0; i < expected.size(); ++i)
                    if (!expected.get(i).equals(journal.getProperty("path." + i)) ||
                            !("true".equals(journal.getProperty("present." + i)) ||
                              "false".equals(journal.getProperty("present." + i))))
                        throw new IOException("Maintenance recovery inventory changed");
                if (!Integer.toString(expected.size()).equals(journal.getProperty("count")))
                    throw new IOException("Maintenance recovery inventory changed");
                restore(transaction, journal);
            }
        }
    }
    private static String rootRelative(Path path) {
        try { return root().relativize(path).toString(); }
        catch (IOException failure) { throw new IllegalStateException(failure); }
    }
    private static void clear(ApkPackage pkg, PackageManagerService packages) throws IOException {
        List<Path> paths = data(pkg, true);
        Path directory = checked(journals());
        Files.createDirectories(directory);
        Path transaction = Files.createDirectory(directory.resolve("clear-" + UUID.randomUUID()));
        Properties journal = new Properties();
        journal.setProperty("package", pkg.packageName); journal.setProperty("owner", pkg.enabledStateOwner());
        journal.setProperty("phase", "staging"); journal.setProperty("count", Integer.toString(paths.size()));
        for (int i = 0; i < paths.size(); ++i) {
            journal.setProperty("path." + i, rootRelative(paths.get(i)));
            journal.setProperty("present." + i, Boolean.toString(Files.exists(paths.get(i), LinkOption.NOFOLLOW_LINKS)));
        }
        PrivateStateFile.write(transaction.resolve("journal"), journal);
        boolean committed = false;
        try {
            for (int i = 0; i < paths.size(); ++i) {
                Path path = paths.get(i);
                if (Files.exists(path, LinkOption.NOFOLLOW_LINKS)) move(path, transaction.resolve("item-" + i));
            }
            pkg.prepareInstalledDataDirectories();
            packages.revokePackageCapabilities(pkg.packageName);
            packages.permissions().forgetPackage(pkg.packageName);
            ExternalStorageAccess.syncPackage(packages, pkg);
            journal.setProperty("phase", "committed");
            PrivateStateFile.write(transaction.resolve("journal"), journal);
            committed = true;
        } catch (IOException | RuntimeException failure) {
            try { restore(transaction, journal); }
            catch (IOException recovery) {
                failure.addSuppressed(recovery);
                throw new RecoveryRequired(failure);
            }
            throw failure;
        }
        if (committed) remove(transaction);
    }
    private static String snapshot(ApkPackage pkg) throws IOException {
        if ((pkg.applicationInfo(0L).flags & ApplicationInfo.FLAG_ALLOW_BACKUP) == 0)
            throw new SecurityException("The application does not allow backup");
        Path directory = checked(snapshots());
        Files.createDirectories(directory);
        Path output = Files.createTempFile(directory, "snapshot-", ".zip");
        boolean complete = false;
        try {
            try (FileOutputStream file = new FileOutputStream(output.toFile());
                 ZipOutputStream archive = new ZipOutputStream(file)) {
                Properties manifest = new Properties();
                manifest.setProperty("package", pkg.packageName);
                manifest.setProperty("version", Long.toString(pkg.versionCode()));
                manifest.setProperty("format", "Gesher service-identity backup v1");
                archive.putNextEntry(new ZipEntry("gesher-backup.properties"));
                manifest.store(archive, "Keys remain bound to this private Windows service identity");
                archive.closeEntry();
                List<Path> roots = data(pkg, false);
                final int[] files = {0};
                for (int i = 0; i < roots.size(); ++i) {
                    Path source = roots.get(i);
                    if (!Files.exists(source, LinkOption.NOFOLLOW_LINKS)) continue;
                    final String prefix = i == 0 ? "credential/" : i == 1 ? "device/" : "external-" + (i - 2) + "/";
                    Files.walkFileTree(source, new SimpleFileVisitor<Path>() {
                        @Override public FileVisitResult preVisitDirectory(Path dir, BasicFileAttributes attrs) throws IOException {
                            checked(dir);
                            if (attrs.isSymbolicLink() || attrs.isOther()) throw new IOException("Unsupported backup directory");
                            String relative = source.relativize(dir).toString().replace('\\', '/');
                            archive.putNextEntry(new ZipEntry(prefix + (relative.isEmpty() ? "" : relative + "/")));
                            archive.closeEntry(); return FileVisitResult.CONTINUE;
                        }
                        @Override public FileVisitResult visitFile(Path path, BasicFileAttributes attrs) throws IOException {
                            checked(path);
                            if (++files[0] > 1_000_000 || !attrs.isRegularFile() || attrs.isSymbolicLink())
                                throw new IOException("Unsupported or excessive backup entries");
                            archive.putNextEntry(new ZipEntry(prefix + source.relativize(path).toString().replace('\\', '/')));
                            try (var input = Files.newInputStream(path, LinkOption.NOFOLLOW_LINKS)) { input.transferTo(archive); }
                            archive.closeEntry(); return FileVisitResult.CONTINUE;
                        }
                    });
                }
                archive.finish(); archive.flush(); file.getFD().sync();
            }
            complete = true; return output.toString();
        } finally { if (!complete) Files.deleteIfExists(output); }
    }
    static String execute(String operation, String value, Installer installer,
            PackageManagerService packages, ActivityTaskManagerService activities) throws IOException {
        if (!ProtectedRuntime.enabled() || !SystemServer.isProtectedDevice() || installer == null)
            throw new UnsupportedOperationException("Private installed data maintenance required");
        synchronized (installer) {
            if ("finish-snapshot".equals(operation)) {
                Path path = checked(Path.of(value));
                if (!path.getParent().equals(snapshots()) ||
                        !path.getFileName().toString().matches("snapshot-[A-Za-z0-9_-]+\\.zip"))
                    throw new SecurityException("Invalid private snapshot receipt");
                Files.deleteIfExists(path); return "removed";
            }
            String name = name(value);
            ApkPackage pkg = packages.get(name);
            if (pkg == null || packages.isRemovalPending(name) || pkg.uid() < android.os.Process.FIRST_APPLICATION_UID)
                throw new IllegalArgumentException("No current installed application");
            if (!"clear".equals(operation) && !"snapshot".equals(operation))
                throw new IllegalArgumentException("Unknown private data operation");
            if ("clear".equals(operation)) packages.checkPackageRemoval(name);
            Dexopt.packageChanging(name); Dexopt.awaitCompiler();
            final String[] result = {"cleared"};
            try {
                activities.withStoppedProtectedInstallation(pkg, () -> {
                    if (!Zygote.changeProtectedInstallation(pkg, true)) throw new IOException("Cannot fence the installation");
                    boolean admissionSafe = true;
                    try {
                        if ("clear".equals(operation)) clear(pkg, packages);
                        else result[0] = snapshot(pkg);
                    } catch (RecoveryRequired failure) {
                        admissionSafe = false;
                        throw failure;
                    } finally {
                        if (admissionSafe && !Zygote.changeProtectedInstallation(pkg, false))
                            throw new IOException("Cannot restore installation admission");
                    }
                });
            } finally { Dexopt.packagesChanged(); }
            return result[0];
        }
    }
}
