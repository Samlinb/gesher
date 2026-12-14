/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.system.Os;
import android.system.StructStat;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.HexFormat;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.UUID;

/**
 * The trusted package manager's read-only APK resource capabilities. The native broker
 * opens only these public code archives, for an authenticated current reader installation. No APK
 * ACL is widened, and no private data, compiler output or native library is published.
 * All methods run under the package manager monitor, including lifecycle publication.
 */
final class PackageResourceAccess {
    private static final int MAX_PACKAGES = 16384, MAX_ARCHIVES = 128, MAX_BYTES = 8 * 1024 * 1024;
    private record Archive(String name, long volume, long fileId, long size, String digest) {}
    private record Index(ApkPackage pkg, int uid, String owner, String generation, String directory,
                         List<Archive> archives) {}
    private final PackageManagerService pm;
    private final Path appRoot, policyRoot;
    private final Map<String, Index> indexes = new TreeMap<>();
    private Map<String, String[]> codeRows = Map.of();

    PackageResourceAccess(PackageManagerService pm) throws Exception {
        this.pm = pm;
        Path data = new File(Device.dataDir()).getCanonicalFile().toPath();
        appRoot = data.resolve("app");
        policyRoot = data.resolve("system/package-resources");
        Files.createDirectories(policyRoot);
        if (!Files.isDirectory(policyRoot, LinkOption.NOFOLLOW_LINKS)
                || !policyRoot.equals(policyRoot.toFile().getCanonicalFile().toPath()))
            throw new IOException("Invalid private package resource directory");
        // Authorization does not survive a new server incarnation. Only this
        // subsystem's bounded, flat policy files and interrupted writes are removed.
        int count = 0;
        try (var files = Files.newDirectoryStream(policyRoot)) {
            for (Path file : files) {
                String name = file.getFileName().toString();
                if (++count > MAX_PACKAGES * 2 || !Files.isRegularFile(file, LinkOption.NOFOLLOW_LINKS)
                        || !(packageName(name) || name.startsWith(".resource-") && name.endsWith(".tmp")))
                    throw new IOException("Unexpected package resource state");
                Files.delete(file);
            }
        }
        publishCurrent();
    }

    private static boolean packageName(String value) {
        return value.length() <= 255 && value.matches("[A-Za-z0-9_]+(?:\\.[A-Za-z0-9_]+)*");
    }
    private boolean current(ApkPackage pkg) {
        return pkg != null && pm.get(pkg.packageName) == pkg && !pm.isRemovalPending(pkg.packageName);
    }
    private static String uuid(String value) {
        String canonical = UUID.fromString(value).toString();
        if (!canonical.equals(value) || value.equals("00000000-0000-0000-0000-000000000000"))
            throw new SecurityException("Invalid package resource owner");
        return value;
    }
    private static boolean same(StructStat a, StructStat b) {
        return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size
                && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
                && a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
    }

    private Index index(ApkPackage pkg) throws Exception {
        if (!current(pkg)) throw new SecurityException("Resource package generation changed");
        Index cached = indexes.get(pkg.packageName);
        if (cached != null && cached.pkg == pkg) return cached;
        Path base = new File(pkg.apkPath).getCanonicalFile().toPath();
        Path directory = base.getParent();
        // Standalone/staged input and host-defined packages are not installed-code roots.
        if (directory == null || !"base.apk".equals(base.getFileName().toString())
                || !appRoot.equals(directory.getParent())) return null;
        if (!packageName(pkg.packageName) || pkg.uid() < 10000 || pkg.uid() > 19999
                || !directory.getFileName().toString().matches(java.util.regex.Pattern.quote(pkg.packageName) + "-[0-9]+"))
            throw new SecurityException("Invalid installed resource package");
        if (!indexes.containsKey(pkg.packageName) && indexes.size() >= MAX_PACKAGES)
            throw new IOException("Too many package resource indexes");
        List<Path> paths = new ArrayList<>();
        paths.add(base);
        String[] splits = pkg.parsed.getSplitCodePaths();
        if (splits != null) for (String split : splits) paths.add(Path.of(split).toAbsolutePath());
        if (paths.size() > MAX_ARCHIVES) throw new IOException("Too many package resource archives");
        Set<Path> expected = new HashSet<>();
        for (Path path : paths) {
            String name = path.getFileName().toString();
            if (!directory.equals(path.getParent()) || !path.equals(path.toFile().getCanonicalFile().toPath())
                    || !Files.isRegularFile(path, LinkOption.NOFOLLOW_LINKS) || !expected.add(path)
                    || !(name.equals("base.apk") || name.matches("split_[A-Za-z0-9_][A-Za-z0-9_.-]{0,120}\\.apk")))
                throw new SecurityException("Invalid installed resource archive");
        }
        try (var files = Files.list(directory)) {
            Set<Path> actual = files.filter(file -> file.getFileName().toString().endsWith(".apk"))
                    .collect(java.util.stream.Collectors.toSet());
            if (!actual.equals(expected)) throw new SecurityException("Incomplete resource code generation");
        }
        Map<String, String> recorded = new TreeMap<>();
        String[] row = codeRows.get(pkg.packageName);
        if (row != null && row.length == 2 && row[0].equals(directory.getFileName().toString())) {
            for (String item : row[1].split(";", -1)) {
                int separator = item.indexOf('=');
                if (separator <= 0 || !item.substring(separator + 1).matches("[0-9a-f]{64}")
                        || recorded.put(item.substring(0, separator), item.substring(separator + 1)) != null)
                    throw new IOException("Malformed installed code digest");
            }
            Set<String> names = expected.stream().map(path -> path.getFileName().toString())
                    .collect(java.util.stream.Collectors.toSet());
            if (!names.equals(recorded.keySet())) throw new IOException("Incomplete installed code digest");
        }
        List<Archive> archives = new ArrayList<>();
        paths.sort(java.util.Comparator.comparing(path -> path.getFileName().toString()));
        for (Path path : paths) {
            StructStat before = Os.lstat(path.toString());
            if (before.st_nlink != 1 || !android.system.OsConstants.S_ISREG(before.st_mode))
                throw new SecurityException("Invalid resource archive object");
            String name = path.getFileName().toString();
            String digest = recorded.get(name);
            if (digest == null) {
                MessageDigest hash = MessageDigest.getInstance("SHA-256");
                try (var input = Files.newInputStream(path, LinkOption.NOFOLLOW_LINKS)) {
                    byte[] buffer = new byte[65536];
                    for (int size; (size = input.read(buffer)) != -1;) hash.update(buffer, 0, size);
                }
                digest = HexFormat.of().formatHex(hash.digest());
            }
            StructStat after = Os.lstat(path.toString());
            if (!same(before, after)) throw new SecurityException("Resource archive changed during indexing");
            archives.add(new Archive(name, after.st_dev, after.st_ino, after.st_size, digest));
        }
        Index result = new Index(pkg, pkg.uid(), uuid(pkg.enabledStateOwner()), UUID.randomUUID().toString(),
                directory.getFileName().toString(), List.copyOf(archives));
        write(result);
        indexes.put(pkg.packageName, result);
        return result;
    }

    void prepare(ApkPackage pkg) throws Exception {
        Index cached = indexes.get(pkg.packageName);
        if (cached != null && cached.pkg == pkg) return;
        codeRows = Installer.resourceCodeRows();
        index(pkg);
    }

    /** Revoke old source paths before code/removal publication, including same-owner updates. */
    void revoke(String packageName) throws IOException {
        Files.deleteIfExists(policyRoot.resolve(packageName));
        indexes.remove(packageName);
    }
    void revokeChanged(Map<String, ApkPackage> next) throws IOException {
        for (Index old : new ArrayList<>(indexes.values())) {
            if (next.get(old.pkg.packageName) != old.pkg) revoke(old.pkg.packageName);
        }
    }
    /** Publish every current installed source, even if no provider process has started. */
    void publishCurrent() throws Exception {
        codeRows = Installer.resourceCodeRows();
        for (Index old : new ArrayList<>(indexes.values())) {
            if (!current(old.pkg)) revoke(old.pkg.packageName);
        }
        for (ApkPackage pkg : pm.packageSnapshot().values()) {
            if (current(pkg)) index(pkg);
        }
    }

    private static String hex(String value) { return HexFormat.of().formatHex(value.getBytes(StandardCharsets.UTF_8)); }
    private void write(Index reader) throws IOException {
        StringBuilder content = new StringBuilder("GESHER-PACKAGE-RESOURCES 1\n")
                .append("package=").append(reader.pkg.packageName).append('\n')
                .append("uid=").append(reader.uid).append('\n')
                .append("owner=").append(reader.owner).append('\n')
                .append("generation=").append(reader.generation).append('\n')
                .append("authorization=").append(UUID.randomUUID()).append('\n')
                .append("directory=").append(hex(reader.directory)).append('\n');
        for (Archive archive : reader.archives) content.append("archive=").append(hex(archive.name)).append('|')
                .append(Long.toUnsignedString(archive.volume)).append('|').append(Long.toUnsignedString(archive.fileId)).append('|')
                .append(archive.size).append('|').append(archive.digest).append('\n');
        byte[] bytes = content.toString().getBytes(StandardCharsets.US_ASCII);
        if (bytes.length > MAX_BYTES) throw new IOException("Package resource policy exceeds its limit");
        Path temporary = Files.createTempFile(policyRoot, ".resource-", ".tmp");
        boolean committed = false;
        try {
            try (FileChannel output = FileChannel.open(temporary, StandardOpenOption.WRITE, LinkOption.NOFOLLOW_LINKS)) {
                ByteBuffer buffer = ByteBuffer.wrap(bytes);
                while (buffer.hasRemaining()) output.write(buffer);
                output.force(true);
            }
            Files.move(temporary, policyRoot.resolve(reader.pkg.packageName), StandardCopyOption.ATOMIC_MOVE,
                    StandardCopyOption.REPLACE_EXISTING);
            committed = true;
        } finally { if (!committed) Files.deleteIfExists(temporary); }
    }
}
