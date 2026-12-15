/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.content.pm.PackageManager;
import android.content.pm.PackageParser.PackageParserException;
import android.content.pm.dex.DexMetadataHelper;
import android.content.pm.parsing.result.ParseResult;
import android.content.pm.parsing.result.ParseTypeImpl;

import com.gesher.app.HostInstallSnapshot;
import com.gesher.app.NativeLibs;
import com.gesher.app.PackageBundles;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;

/**
 * Installed packages, as PackageManagerService installs them: the APK is copied into
 * {@code $ANDROID_DATA/app/<package>-<n>/base.apk}, its {@code lib/x86_64} libraries
 * extracted next to it ({@code lib/x86_64}, the package's nativeLibraryDir), its data
 * directory is {@code $ANDROID_DATA/data/<package>}, and {@code
 * $ANDROID_DATA/system/packages.list} lists them (package, code path, first install and
 * last update times, optional install attribution, tab-separated). The system server reads
 * this at startup, as Android reads packages.xml. Updating installed APK bytes gets a new
 * {@code <n>} after the package's processes are stopped. Opening an unchanged host APK
 * preserves the existing record. Uninstalling removes the code, data and entry.
 */
final class Installer {
    private static final String REGISTRY = "system/packages.list";
    /**
     * The files packages were last installed from (path, size, last write time, those of
     * its .dm, package, code path): opening the same file again is "unchanged" without
     * reading it, as the byte comparison of a 200 MB APK took seconds at every launch.
     */
    private static final String SOURCES = "system/install-sources.list";

    /** An installed package's entry. */
    private static final class Entry {
        final String packageName;
        final String codePath;
        final long firstInstallTime;
        final long lastUpdateTime;
        final PackageInstallSource installSource;

        Entry(String packageName, String codePath, long firstInstallTime,
                long lastUpdateTime, PackageInstallSource installSource) {
            this.packageName = packageName;
            this.codePath = codePath;
            this.firstInstallTime = firstInstallTime;
            this.lastUpdateTime = lastUpdateTime;
            this.installSource = installSource;
        }

        Entry withInstallSource(PackageInstallSource source) {
            if (source == null || installSource.equals(source)) return this;
            return new Entry(packageName, codePath, firstInstallTime, lastUpdateTime, source);
        }
    }

    private final PackageManagerService mPm;
    private final ActivityTaskManagerService mAtm;
    private final Map<String, Entry> mEntries;
    // Bundled and command-line packages have an installation owner but no copied-code entry.
    // Comment rows keep their metadata in the same atomic registry without inventing code paths.
    private static final String ATTRIBUTION = "# install-source\t";
    private record Attribution(String owner, PackageInstallSource source) { }
    private final Map<String, Attribution> mAttributions;
    // Content digests of the APKs published at install: "# code-digest", package, code
    // directory name, then "file=SHA-256" pairs. They detect accidental corruption of
    // installed code (a damaged or half-restored file, an added or removed split). They are
    // not a security boundary: the registry and the code are files of the Windows user's
    // profile, which any process of that user, including the apps Gesher runs, can rewrite.
    private static final String CODE_DIGEST = "# code-digest\t";
    static IOException sTestCodeManifestFailure;
    private final Map<String, String[]> mCodeDigests;
    private boolean mRemovalActive;

    private Installer(PackageManagerService pm, ActivityTaskManagerService atm,
            Map<String, Entry> entries) throws IOException {
        mPm = pm;
        mAtm = atm;
        mEntries = entries;
        mAttributions = readAttributions();
        mCodeDigests = readCodeRows();
    }

    private static Map<String, String[]> readCodeRows() throws IOException {
        Map<String, String[]> digests = new LinkedHashMap<>();
        File file = registry();
        if (!file.isFile()) return digests;
        for (String line : Files.readAllLines(file.toPath(), StandardCharsets.UTF_8)) {
            if (line.startsWith(CODE_DIGEST)) {
                String[] fields = line.substring(CODE_DIGEST.length()).split("\t", -1);
                if (fields.length == 3) digests.put(fields[0], new String[] {fields[1], fields[2]});
            }
        }
        return digests;
    }

    /** Read the existing immutable install digests without acquiring Installer under PM. */
    static Map<String, String[]> resourceCodeRows() throws IOException {
        var path = new File(new File(Device.dataDir()).getCanonicalFile(), REGISTRY).toPath();
        if (!Files.exists(path, java.nio.file.LinkOption.NOFOLLOW_LINKS)) return Map.of();
        if (!Files.isRegularFile(path, java.nio.file.LinkOption.NOFOLLOW_LINKS)
                || !path.equals(path.toFile().getCanonicalFile().toPath()))
            throw new IOException("Invalid installed code registry");
        try {
            var before = android.system.Os.lstat(path.toString());
            if (before.st_nlink != 1 || before.st_size < 0 || before.st_size > 512 * 1024 * 1024)
                throw new IOException("Invalid installed code registry object");
            byte[] bytes;
            try (var input = Files.newInputStream(path, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                bytes = input.readNBytes((int) before.st_size + 1);
            }
            var after = android.system.Os.lstat(path.toString());
            if (bytes.length != before.st_size || before.st_dev != after.st_dev || before.st_ino != after.st_ino
                    || before.st_size != after.st_size || after.st_nlink != 1
                    || before.st_mtim.tv_sec != after.st_mtim.tv_sec || before.st_mtim.tv_nsec != after.st_mtim.tv_nsec)
                throw new IOException("Installed code registry changed during resource publication");
            String text = StandardCharsets.UTF_8.newDecoder().decode(java.nio.ByteBuffer.wrap(bytes)).toString();
            Map<String, String[]> result = new LinkedHashMap<>();
            for (String line : text.split("\\r?\\n")) {
                if (!line.startsWith(CODE_DIGEST)) continue;
                String[] fields = line.substring(CODE_DIGEST.length()).split("\t", -1);
                if (fields.length != 3 || result.put(fields[0], new String[] {fields[1], fields[2]}) != null)
                    throw new IOException("Malformed installed code registry digest");
            }
            return result;
        } catch (android.system.ErrnoException failure) { throw new IOException(failure); }
    }

    /** "base.apk=SHA-256;split_x.apk=SHA-256" over the APKs a package runs from. */
    private static String codeManifest(String codePath) throws IOException {
        // Set only by tests (reflection) to stand for a file that cannot be read right now,
        // such as one an antivirus scanner holds open.
        if (sTestCodeManifestFailure != null) throw sTestCodeManifestFailure;
        StringBuilder manifest = new StringBuilder();
        for (String path : apksOf(codePath)) {
            if (manifest.length() > 0) manifest.append(';');
            manifest.append(new File(path).getName()).append('=')
                    .append(com.gesher.app.ApkCode.sha256(new File(path)));
        }
        return manifest.toString();
    }

    private static File registry() {
        return new File(Device.dataDir(), REGISTRY);
    }

    /** Build installed code paths in the same physical namespace the parser validates. */
    static java.nio.file.Path createAddonCode(String name) throws IOException {
        if (!MicrogAddons.PACKAGES.contains(name)) throw new IllegalArgumentException("Invalid addon slot");
        var root = codeRoot().toPath();
        Files.createDirectories(root);
        return Files.createTempDirectory(root, name + "-");
    }

    private static File codeRoot() throws IOException {
        // On Windows, /mnt/<current-drive>/x and /x name the same directory;
        // canonicalization also expands host short names and preserves disk casing.
        // Normalize the configured device root before adding installer-owned names,
        // rather than relaxing the parser's canonical-path/symlink boundary.
        File root = new File(new File(Device.dataDir()).getCanonicalFile(), "app");
        if (Files.exists(root.toPath(), java.nio.file.LinkOption.NOFOLLOW_LINKS)
                && !Files.isDirectory(root.toPath(), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
            throw new SecurityException("Installed APK root is not a real directory: " + root);
        }
        return root;
    }

    static String resolveCodePath(String codePath) throws IOException {
        if (codePath == null || codePath.isEmpty()) return codePath;
        String name = new File(codePath).getName();
        if (name.isEmpty() || name.equals(".") || name.equals("..")) return codePath;
        // The registry belongs to this profile, including when it was copied and
        // the old profile still exists. Never prefer another profile's APKs just
        // because its old absolute path remains accessible.
        File relocated = new File(codeRoot(), name);
        if (Files.isDirectory(relocated.toPath(), java.nio.file.LinkOption.NOFOLLOW_LINKS)
                && relocated.equals(relocated.getCanonicalFile())) {
            return relocated.getPath();
        }
        // Keep invalid/missing paths for the existing parser to reject. Do not
        // weaken its canonical direct-child and no-symlink code boundary.
        return codePath;
    }

    private static Map<String, Entry> readRegistry() throws IOException {
        Map<String, Entry> entries = new LinkedHashMap<>();
        File f = registry();
        if (!f.isFile()) return entries;
        for (String line : Files.readAllLines(f.toPath(), StandardCharsets.UTF_8)) {
            String[] fields = line.split("\t", -1);
            if (fields.length < 4 || line.startsWith("#")) continue;
            try {
                String codePath = resolveCodePath(fields[1]);
                entries.put(fields[0], new Entry(fields[0], codePath,
                        Long.parseLong(fields[2]), Long.parseLong(fields[3]),
                        readInstallSource(fields)));
            } catch (NumberFormatException e) {
                SystemServer.log("packages.list: ignoring the line " + line);
            }
        }
        return entries;
    }

    private static PackageInstallSource readInstallSource(String[] fields) {
        if (fields.length < 5) return PackageInstallSource.UNKNOWN;
        try {
            return PackageInstallSource.decode(fields[4]);
        } catch (IllegalArgumentException | java.security.cert.CertificateException invalid) {
            SystemServer.log("packages.list: invalid install attribution for " + fields[0]);
            return PackageInstallSource.UNKNOWN;
        }
    }

    private static Map<String, Attribution> readAttributions() throws IOException {
        Map<String, Attribution> result = new LinkedHashMap<>();
        File file = registry();
        if (!file.isFile()) return result;
        for (String line : Files.readAllLines(file.toPath(), StandardCharsets.UTF_8)) {
            if (!line.startsWith(ATTRIBUTION)) continue;
            String[] fields = line.substring(ATTRIBUTION.length()).split("\t", -1);
            try {
                if (fields.length != 3) throw new IllegalArgumentException("Invalid metadata row");
                PackageInstallSource.checkIdentity(fields[0], fields[1]);
                result.put(fields[0], new Attribution(fields[1], PackageInstallSource.decode(fields[2])));
            } catch (IllegalArgumentException | java.security.cert.CertificateException invalid) {
                SystemServer.log("packages.list: ignoring invalid install-source metadata");
            }
        }
        return result;
    }

    private void writeRegistry() throws IOException {
        writeRegistry(mEntries, mAttributions, mCodeDigests);
    }

    private static void writeRegistry(Map<String, Entry> entries,
            Map<String, Attribution> attributions, Map<String, String[]> codeDigests)
            throws IOException {
        File f = registry();
        Files.createDirectories(f.toPath().getParent());
        File tmp = new File(f.getPath() + ".tmp");
        boolean created = false;
        try {
            try (FileOutputStream out = new FileOutputStream(tmp);
                    Writer w = new OutputStreamWriter(out, StandardCharsets.UTF_8)) {
                created = true;
                w.write("# package\tcode path\tfirst install\tlast update\tinstall attribution (Gesher, ADR 0026)\n");
                for (Entry e : entries.values()) {
                    String source = e.installSource.encode();
                    w.write(e.packageName + "\t" + e.codePath + "\t" + e.firstInstallTime + "\t"
                            + e.lastUpdateTime + (source.isEmpty() ? "" : "\t" + source) + "\n");
                }
                for (Map.Entry<String, Attribution> row : attributions.entrySet()) {
                    w.write(ATTRIBUTION + row.getKey() + "\t" + row.getValue().owner() + "\t"
                            + row.getValue().source().encode() + "\n");
                }
                for (Map.Entry<String, String[]> row : codeDigests.entrySet()) {
                    Entry e = entries.get(row.getKey());
                    // A digest describes one code directory; drop it with its package.
                    if (e == null || !new File(e.codePath).getName().equals(row.getValue()[0])) continue;
                    w.write(CODE_DIGEST + row.getKey() + "\t" + row.getValue()[0] + "\t"
                            + row.getValue()[1] + "\n");
                }
                w.flush(); out.getFD().sync();
            }
            // A failed atomic replacement must not publish either metadata or a partial registry.
            Files.move(tmp.toPath(), f.toPath(), java.nio.file.StandardCopyOption.ATOMIC_MOVE,
                    java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        } finally {
            if (created && tmp.isFile()) tmp.delete();
        }
    }

    /** Apply metadata only to the still-current installation lifetime, after PM owner admission. */
    private synchronized void restoreInstallSources() {
        synchronized (mPm) {
            for (ApkPackage pkg : mPm.packages()) {
                Attribution saved = mAttributions.get(pkg.packageName);
                if (saved != null && saved.owner().equals(pkg.enabledStateOwner())) {
                    pkg.setInstallSource(saved.source());
                }
            }
        }
    }

    /** Caller holds Installer then PM; publish in memory only after the registry is durable. */
    synchronized void persistInstallSource(ApkPackage target, PackageInstallSource source)
            throws IOException {
        if (!Thread.holdsLock(mPm)) throw new IllegalStateException("Package publication lock required");
        if (target == null || mPm.get(target.packageName) != target || mPm.isRemovalPending(target.packageName)) {
            throw new SecurityException("Package changed during installer reassignment");
        }
        if (target.installSource().equals(source)) return;
        String name = target.packageName;
        Entry before = mEntries.get(name);
        Attribution metadataBefore = mAttributions.get(name);
        if (before != null && new File(before.codePath, "base.apk").equals(new File(target.apkPath))) {
            mEntries.put(name, before.withInstallSource(source));
            mAttributions.remove(name);
        } else {
            PackageInstallSource.checkIdentity(name, target.enabledStateOwner());
            mAttributions.put(name, new Attribution(target.enabledStateOwner(), source));
        }
        try {
            writeRegistry();
        } catch (IOException | RuntimeException failure) {
            if (before == null) mEntries.remove(name); else mEntries.put(name, before);
            if (metadataBefore == null) mAttributions.remove(name);
            else mAttributions.put(name, metadataBefore);
            throw failure;
        }
        target.setInstallSource(source);
        android.content.pm.PackageManager.invalidatePackageInfoCache();
    }

    /**
     * The installed packages, parsed from their code paths, as PackageManagerService scans
     * them at boot. A package that does not parse any more is left out (and logged).
     * Storage preparation follows SystemServer's verified system-package scan policy.
     */
    static List<ApkPackage> loadInstalled() throws IOException {
        List<ApkPackage> result = new ArrayList<>();
        Map<String, Entry> entries = readRegistry();
        Map<String, String> installed = new LinkedHashMap<>();
        for (Entry entry : entries.values()) installed.put(entry.packageName, entry.codePath);
        PackageRemovalStorage.recover(installed, SystemServer.isProtectedDevice());
        // Code directories no entry names: an uninstall or update that could not delete
        // them (a file still open), or one that did not finish.
        java.util.Set<String> kept = new java.util.HashSet<>();
        for (Entry e : entries.values()) kept.add(new File(e.codePath).getName());
        File[] dirs = codeRoot().listFiles();
        if (dirs != null) {
            for (File d : dirs) {
                if (d.isDirectory() && !kept.contains(d.getName())
                        && !PackageRemovalStorage.reserves(d.toPath())) {
                    SystemServer.log("removing " + d + ": no installed package's");
                    deleteTree(d);
                }
            }
        }
        // Installed code is published read-only (Android 14's dynamic-code rule). Code an
        // older release left writable, or whose attribute was lost since (a restore, a sync
        // tool), is verified against its recorded digest and made read-only again at every
        // boot; a package whose code cannot be checked now is kept and tried again.
        Map<String, String[]> digests = readCodeRows();
        boolean[] digestsChanged = {false};
        List<Entry> list = new ArrayList<>(entries.values());
        if (list.size() <= 1) {
            for (Entry e : list) {
                try {
                    ApkPackage installedPackage = open(e);
                    ContactsProviderSupport.checkPackageAdmission(installedPackage);
                    if (repairLoaded(e, digests, digestsChanged)) result.add(installedPackage);
                } catch (Exception ex) {
                    SystemServer.log("installed package " + e.packageName + " at " + e.codePath
                            + " could not be loaded: " + ex);
                }
            }
            if (digestsChanged[0]) writeRegistry(entries, readAttributions(), digests);
            return result;
        }
        int workers = Math.min(list.size(),
                Math.min(4, Math.max(2, Runtime.getRuntime().availableProcessors())));
        ExecutorService pool = Executors.newFixedThreadPool(workers, r -> {
            Thread t = new Thread(r, "pkg-scan");
            t.setDaemon(true);
            return t;
        });
        List<Future<ApkPackage>> futures = new ArrayList<>(list.size());
        try {
            for (Entry e : list) {
                futures.add(pool.submit((Callable<ApkPackage>) () -> {
                    ApkPackage installedPackage = open(e);
                    ContactsProviderSupport.checkPackageAdmission(installedPackage);
                    return installedPackage;
                }));
            }
            for (int i = 0; i < list.size(); i++) {
                Entry e = list.get(i);
                try {
                    ApkPackage installedPackage = futures.get(i).get();
                    // Digests are shared state: repair on this thread, after the parallel opens.
                    if (repairLoaded(e, digests, digestsChanged)) result.add(installedPackage);
                } catch (java.util.concurrent.ExecutionException ex) {
                    if (ex.getCause() instanceof Error err) throw err;
                    SystemServer.log("installed package " + e.packageName + " at " + e.codePath
                            + " could not be loaded: " + ex.getCause());
                } catch (InterruptedException ex) {
                    Thread.currentThread().interrupt();
                    throw new IOException("Interrupted while loading installed packages", ex);
                }
            }
        } finally {
            pool.shutdownNow();
        }
        if (digestsChanged[0]) writeRegistry(entries, readAttributions(), digests);
        return result;
    }

    /** Repairs one loaded package's code; false when it is corrupted and must not be loaded. */
    private static boolean repairLoaded(Entry e, Map<String, String[]> digests, boolean[] changed) {
        try {
            if (repairCodeReadOnly(e, digests)) changed[0] = true;
            return true;
        } catch (IOException cannotVerify) {
            SystemServer.log("cannot verify the installed code of " + e.packageName
                    + " now: " + cannotVerify);
            return true;
        } catch (SecurityException corrupted) {
            SystemServer.log("installed package " + e.packageName + " at " + e.codePath
                    + " could not be loaded: " + corrupted);
            return false;
        }
    }

    /**
     * Makes {@code e}'s writable APKs read-only after checking them against the digest
     * recorded at install; code installed by a release that recorded none gets the code
     * that just parsed and passed admission as its baseline. Nothing is hashed when every
     * APK is already read-only. A mismatch, or an APK that was added or removed, is corrupted
     * code: {@link SecurityException}, and nothing is marked. An {@link IOException} means
     * the files could not be read now. Returns whether a digest was recorded.
     */
    private static boolean repairCodeReadOnly(Entry e, Map<String, String[]> digests)
            throws IOException {
        String[] apks = apksOf(e.codePath);
        boolean writable = false;
        for (String path : apks) writable |= new File(path).canWrite();
        if (!writable) return false;
        String directory = new File(e.codePath).getName();
        String actual = codeManifest(e.codePath);
        String[] recorded = digests.get(e.packageName);
        boolean record = false;
        if (recorded != null && recorded[0].equals(directory)) {
            if (!recorded[1].equals(actual)) {
                throw new SecurityException("INSTALLED_CODE_CORRUPT: the APKs of " + e.packageName
                        + " in " + e.codePath + " differ from the ones installed");
            }
        } else {
            digests.put(e.packageName, new String[] {directory, actual});
            record = true;
        }
        for (String path : apks) {
            File file = new File(path);
            if (file.canWrite() && !file.setReadOnly()) {
                // Not fatal: the runtime refuses to load it where Android would.
                SystemServer.log("cannot make installed APK read-only: " + file);
            }
        }
        return record;
    }

    /** The installer of the system server's package manager (after loadInstalled). */
    static Installer create(PackageManagerService pm, ActivityTaskManagerService atm)
            throws IOException {
        Installer installer = new Installer(pm, atm, readRegistry());
        installer.restoreInstallSources();
        pm.attachInstallSourceStorage(installer);
        pm.attachInstaller(atm, installer);
        installer.reconcileAccountRemovalsBestEffort();
        // Background dexopt with the apps' JIT profiles, while the device is idle (ADR 0054).
        Dexopt.startBackground(installer::codePaths, atm::idleSince);
        return installer;
    }

    /** Ordinary nonpersistent launches still expose the real package-manager metadata APIs. */
    static void attachMetadata(PackageManagerService pm, ActivityTaskManagerService atm)
            throws IOException {
        Installer installer = new Installer(pm, atm, readRegistry());
        installer.restoreInstallSources();
        pm.attachInstallSourceStorage(installer);
    }

    /** The installed packages' code paths, by package. */
    synchronized Map<String, String> codePaths() {
        Map<String, String> paths = new LinkedHashMap<>();
        for (Entry e : mEntries.values()) paths.put(e.packageName, e.codePath);
        return paths;
    }

    /**
     * The ABIs {@code apk} and its companion splits ship native code for, if none of
     * them is one Gesher runs ({@link NativeLibs#SUPPORTED}); null if one is, or if
     * there is no native code.
     */
    private static String[] unsupportedAbis(File apk, File[] splits) throws IOException {
        List<File> files = new ArrayList<>();
        files.add(apk);
        if (splits != null) files.addAll(Arrays.asList(splits));
        java.util.Set<String> abis = new java.util.TreeSet<>();
        for (File f : files) {
            try (java.util.zip.ZipFile zip = new java.util.zip.ZipFile(f)) {
                for (java.util.Enumeration<? extends java.util.zip.ZipEntry> e = zip.entries();
                        e.hasMoreElements(); ) {
                    String[] parts = e.nextElement().getName().split("/");
                    if (parts.length == 3 && parts[0].equals("lib") && parts[2].endsWith(".so")) {
                        abis.add(parts[1]);
                    }
                }
            }
        }
        for (String abi : NativeLibs.SUPPORTED) {
            if (abis.contains(abi)) return null;
        }
        return abis.isEmpty() ? null : abis.toArray(new String[0]);
    }

    /** Conventional companion filenames for a loose APK. */
    private static File[] companionSplits(File apk) {
        if (apk == null) return null;
        return HostInstallSnapshot.companionSplits(apk);
    }

    /**
     * The companions of {@code pkg} among a loose APK's {@code companions}: a folder such as
     * Downloads also holds other apps' split_*.apk and config.*.apk files, which are not part
     * of this install and are left out rather than failing it. An unreadable manifest cannot
     * establish a different owner, so its parse error still rejects the installation.
     */
    private static File[] companionsOf(String pkg, File[] companions) throws IOException {
        if (companions == null) return null;
        List<File> own = new ArrayList<>();
        for (File companion : companions) {
            String owner = ApkPackage.packageName(companion);
            if (pkg.equals(owner)) {
                own.add(companion);
            } else {
                SystemServer.log("install " + pkg + ": ignoring " + companion.getName()
                        + " beside it, an APK of " + owner);
            }
        }
        return own.toArray(new File[0]);
    }

    /**
     * Logs the expansion (OBB) files a bundle carries. Android keeps them in shared storage,
     * {@code Android/obb/<package>/}, where Google Play or an XAPK installer copies them; a
     * package install does not, and this one leaves them in the archive.
     */
    private static void reportExpansions(File archive, String pkg) throws IOException {
        List<String> obbs;
        try (java.util.zip.ZipFile zip = new java.util.zip.ZipFile(archive)) {
            obbs = PackageBundles.expansions(zip);
        }
        if (!obbs.isEmpty()) {
            SystemServer.log("install " + pkg + ": " + archive.getName() + " also holds expansion files,"
                    + " which were not installed (Android/obb/" + pkg + "/ is left as it is): "
                    + String.join(", ", obbs));
        }
    }

    /**
     * Whether the installed splits are {@code splits}, by name and content: installing
     * an .xapk over the same base.apk installed alone adds its splits (its ABI split's
     * native libraries), so it is not "unchanged". Only a standalone base APK may
     * implicitly keep the installed splits; a full session/archive supplies the set.
     */
    private static boolean sameSplits(File[] splits, String codePath, boolean keepUnspecified)
            throws IOException {
        String[] installed = new File(codePath).list(
                (dir, name) -> name.startsWith("split_") && name.endsWith(".apk"));
        int count = splits != null ? splits.length : 0;
        // base.apk alone over the same base installed with its splits (an .xapk's)
        // keeps them: without its density split the app misses its drawables.
        if (count == 0 && keepUnspecified) return true;
        if ((installed != null ? installed.length : 0) != count) return false;
        for (int i = 0; i < count; i++) {
            File staged = splits[i];
            String installedName = splitFileName(staged);
            if (!sameContent(staged, new File(codePath, installedName))
                    || !sameMetadata(dexMetadata(staged),
                            new File(codePath, InstallSessionMetadata.dexName(installedName)))) {
                return false;
            }
        }
        return true;
    }

    /**
     * The installed name of split APK {@code split}, from its manifest rather than its file
     * name: {@code split_<split name>.apk}, as PackageInstallerSession names it.
     */
    private static String splitFileName(File split) throws IOException {
        String name = ApkPackage.splitName(split);
        if (name == null) throw new IOException("Not a split APK: " + split.getName());
        return InstalledSplitSet.apkName(name);
    }

    /** base.apk and the split APKs installed beside it (split_*.apk). */
    private static String[] apksOf(String codePath) {
        List<String> apks = new ArrayList<>();
        apks.add(codePath + "/base.apk");
        String[] names = new File(codePath).list(
                (dir, name) -> name.startsWith("split_") && name.endsWith(".apk"));
        if (names != null) {
            Arrays.sort(names);
            for (String name : names) apks.add(codePath + "/" + name);
        }
        return apks.toArray(new String[0]);
    }

    private static ApkPackage open(Entry e) throws Exception {
        ApkPackage p = ApkPackage.parseCodeDirectory(e.codePath);
        if (!p.packageName.equals(e.packageName)) {
            throw new IllegalStateException("base.apk is " + p.packageName);
        }
        // lib/x86_64, or lib/arm64 for an arm64-v8a-only package (docs/arm64.md); its
        // splits count (an .xapk's libraries are in config.arm64_v8a.apk).
        String[] apks = apksOf(e.codePath);
        String abi = NativeLibs.abiFor(apks);
        p.setNativeLibraryDir(e.codePath + "/lib/"
                + NativeLibs.instructionSetDir(abi != null ? abi : NativeLibs.ABI));
        p.setPrimaryCpuAbi(abi);
        p.setInstallTimes(e.firstInstallTime, e.lastUpdateTime);
        p.setInstallSource(e.installSource);
        return p;
    }

    /**
     * Installs or updates the package in {@code apk}. Returns the package name, what was
     * done ({@code installed}, {@code updated}, {@code unchanged}), the code path and the
     * version code.
     */
    synchronized String[] install(String apk) throws Exception {
        return install(apk, false);
    }

    /** An explicit host install verifies the APK and may refresh installer eligibility. */
    synchronized String[] install(String apk, boolean explicitInstall) throws Exception {
        return install(apk, null, null, null, null, explicitInstall, null);
    }

    private record ConfirmedPackage(String name, long version) {}

    synchronized String[] installConfirmed(String apk, String pkg, long version, String digest)
            throws Exception {
        if (pkg == null || pkg.isEmpty() || digest == null || !digest.matches("[0-9a-f]{64}")) {
            throw new IllegalArgumentException("Invalid installation confirmation");
        }
        File source = new File(apk);
        File owned = Files.createTempDirectory(new File(Device.dataDir(), "system").toPath(),
                "gesher-confirmed-install-").toFile();
        try {
            if (!digest.equals(HostInstallSnapshot.capture(source, owned.toPath()))) {
                throw new SecurityException("The files differ from the confirmed installation");
            }
            return install(new File(owned, source.getName()).getPath(), null, null, null, null,
                    true, new ConfirmedPackage(pkg, version));
        } finally {
            delete(owned);
        }
    }

    synchronized String[] install(String apk, InstallSessionMetadata sessionMetadata,
            PackageInstallSource installSource) throws Exception {
        return install(apk, sessionMetadata, installSource, null, null);
    }

    /**
     * Server-owned immutable session metadata, copied before package publication.
     * {@code restrictedAllowlist} is the request's restricted-permission allowlist; null is
     * AOSP's default INSTALL_ALL_WHITELIST_RESTRICTED_PERMISSIONS (as {@code pm install}).
     * {@code authorize}, when present, rechecks the app installer's source access before
     * the commit (see {@link #commitAuthorized}).
     */
    synchronized String[] install(String apk, InstallSessionMetadata sessionMetadata,
            PackageInstallSource installSource, java.util.Collection<String> restrictedAllowlist,
            Runnable authorize) throws Exception {
        return install(apk, sessionMetadata, installSource, restrictedAllowlist, authorize, true,
                null);
    }

    private String[] install(String apk, InstallSessionMetadata sessionMetadata,
            PackageInstallSource installSource, java.util.Collection<String> restrictedAllowlist,
            Runnable authorize, boolean explicitInstall, ConfirmedPackage confirmation)
            throws Exception {
        if (authorize != null) authorize.run();
        // A failed rollback is in doubt: no subsequent publication may skip it and
        // thereby turn recoverable old data into a committed deletion.
        recoverRemovals();
        File source = new File(apk);
        if (!source.isFile()) {
            // File.isFile also returns false for metadata/access failures.
            // Preserve the actual native cause instead of claiming absence.
            final android.system.StructStat metadata;
            try { metadata = android.system.Os.stat(apk); }
            catch (android.system.ErrnoException failure) {
                throw new IllegalArgumentException("cannot inspect APK source (stat errno "
                        + failure.errno + "): " + apk, failure);
            }
            throw new IllegalArgumentException("APK source failed regular-file check (stat mode "
                    + Integer.toOctalString(metadata.st_mode) + "): " + apk);
        }
        final File original = source;
        // Explicit installs verify supplied bytes, including a same-size/time replacement.
        // An ordinary launch may reuse the recorded source without restoring a removed exemption.
        Entry recorded = sessionMetadata == null && !explicitInstall ? recordedSource(original) : null;
        if (recorded != null) {
            ApkPackage parsed = ApkPackage.parseCodeDirectory(recorded.codePath);
            ContactsProviderSupport.checkPackageAdmission(parsed);
            // Only path, size and time matched: verify the installed code against its recorded
            // digest first. Corrupted code does not fail every launch; it falls through to the
            // byte comparison below, which reinstalls it (or refuses) on what it compares.
            boolean intact = true;
            try {
                if (repairCodeReadOnly(recorded, mCodeDigests)) writeRegistry();
            } catch (SecurityException corrupted) {
                intact = false;
                SystemServer.log("install " + apk + ": " + corrupted.getMessage());
            } catch (IOException cannotVerify) {
                SystemServer.log("install " + apk + ": cannot verify the installed code now: " + cannotVerify);
            }
            if (intact) {
                return unchanged(apk, recorded.packageName, parsed, recorded, null, restrictedAllowlist,
                        authorize);
            }
        }
        File tempDir = null;
        File pendingCode = null;
        String pendingPackage = null;
        try {
            File[] incomingSplits;
            if (PackageBundles.isBundle(source)) {
                tempDir = Files.createTempDirectory("gesher-bundle-").toFile();
                List<File> splits = new ArrayList<>();
                source = extractBundle(source, tempDir, splits);
                incomingSplits = splits.toArray(new File[0]);
            } else {
                if (source.getName().toLowerCase(java.util.Locale.ROOT).endsWith(".apkm")
                        && !PackageBundles.isZip(source)) {
                    // APKMirror's encrypted format: Gesher has no key for it and does not guess.
                    throw new IllegalArgumentException("INSTALL_FAILED_INVALID_APK: " + source.getName()
                            + " is not a ZIP of APKs but an encrypted APKMirror bundle, which Gesher"
                            + " cannot open; use an unencrypted .apkm, .apks or .xapk of the app");
                }
                incomingSplits = companionSplits(source);
            }
            ApkPackage parsed = ApkPackage.parse(source.getAbsolutePath());
            ContactsProviderSupport.checkPackageAdmission(parsed);
            String pkg = parsed.packageName;
            if (confirmation != null
                    && (!confirmation.name.equals(pkg) || confirmation.version != parsed.versionCode())) {
                throw new SecurityException("The package differs from the confirmed installation");
            }
            if (tempDir == null) {
                incomingSplits = companionsOf(pkg, incomingSplits);
            } else {
                reportExpansions(original, pkg);
            }
            File metadata = dexMetadata(source);
            if (metadata.isFile()) {
                ParseResult<?> result = DexMetadataHelper.validateDexMetadataFile(
                        ParseTypeImpl.forParsingWithoutPlatformCompat(), metadata.getPath(), pkg, parsed.versionCode());
                if (result.isError()) {
                    throw new IllegalArgumentException("INSTALL_FAILED_BAD_DEX_METADATA: "
                            + result.getErrorMessage(), result.getException());
                }
            }
            String[] foreign = unsupportedAbis(source, incomingSplits);
            if (foreign != null) {
                // Native code only for ABIs Gesher cannot run (32-bit armeabi-v7a, x86):
                // refused, as a device refuses it, instead of an app whose libraries
                // never load (and an update that replaces a working install).
                String message = "INSTALL_FAILED_NO_MATCHING_ABIS: "
                        + source.getName() + " has native code only for "
                        + String.join(", ", foreign) + "; Gesher runs "
                        + String.join(" and ", NativeLibs.SUPPORTED)
                        + " (use the app's arm64-v8a, x86_64 or universal APK)";
                if (sessionMetadata != null) {
                    throw new PackageParserException(PackageManager.INSTALL_FAILED_NO_MATCHING_ABIS, message);
                }
                throw new IllegalArgumentException(message);
            }
            Entry old = mEntries.get(pkg);
            ApkPackage previous = mPm.get(pkg);
            android.content.pm.Signature[] newSigners = parsed.verifiedSignatures();
            // Unsigned developer APKs remain supported, but a claimed signing block
            // must actually verify. A signed install cannot be downgraded to unsigned
            // or replaced by a different signer while retaining its UID and data.
            if (newSigners == null && hasSigningMaterial(source)) {
                throw new SecurityException("INSTALL_FAILED_BAD_SIGNATURE: " + pkg);
            }
            if (previous != null && previous.hasVerifiedSigningIdentity()
                    && !parsed.updateContinuityFrom(previous)) {
                throw new SecurityException("INSTALL_FAILED_UPDATE_INCOMPATIBLE: " + pkg);
            }
            try (PackageUids.Admission checked = PackageUids.prepare(List.of(parsed), mPm.packages())) {
                // Preflight only. Parsing/validation never commits shared membership.
            }
            if (incomingSplits != null) {
                for (File split : incomingSplits) {
                    android.content.pm.Signature[] splitSigners = ApkPackage.verifySignatures(split.getPath());
                    if (!Arrays.equals(newSigners, splitSigners)
                            || (splitSigners == null && hasSigningMaterial(split))) {
                        throw new SecurityException("INSTALL_FAILED_BAD_SPLIT_SIGNATURE: " + pkg);
                    }
                }
            }
            if (old != null && sameContent(source, new File(old.codePath, "base.apk"))
                    && sameMetadata(metadata, new File(old.codePath, "base.dm"))
                    && sameSplits(incomingSplits, old.codePath,
                            sessionMetadata == null && tempDir == null)
                    && (sessionMetadata == null || sessionMetadata.matches(new File(old.codePath)))
                    && mPm.get(pkg) != null) {
                if (confirmation == null) recordSource(original, pkg, old.codePath);
                // A lone base keeps the installed splits without reading them: their bytes
                // were not compared, so the existing digest must keep covering them.
                String[] installedSplits = new File(old.codePath).list(
                        (dir, name) -> name.startsWith("split_") && name.endsWith(".apk"));
                boolean splitsUncompared = (incomingSplits == null || incomingSplits.length == 0)
                        && installedSplits != null && installedSplits.length > 0;
                return unchanged(apk, pkg, ApkPackage.parseCodeDirectory(old.codePath), old,
                        installSource, restrictedAllowlist, authorize, explicitInstall,
                        !splitsUncompared);
            }
            int n = 1;
            if (old != null) {
                String name = new File(old.codePath).getName();
                try {
                    n = Integer.parseInt(name.substring(name.lastIndexOf('-') + 1)) + 1;
                } catch (NumberFormatException e) {
                    n = 2;
                }
            }
            File appRoot = codeRoot();
            Files.createDirectories(appRoot.toPath());
            if (!Files.isDirectory(appRoot.toPath(), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                throw new SecurityException("Installed APK root is not a real directory: " + appRoot);
            }
            File code = new File(appRoot, pkg + "-" + n);
            int occupied = 0;
            while (Files.exists(code.toPath(), java.nio.file.LinkOption.NOFOLLOW_LINKS)
                    || PackageRemovalStorage.reserves(code.toPath())) {
                if (++occupied > 10000 || n == Integer.MAX_VALUE) throw new IOException("No free package code generation");
                code = new File(appRoot, pkg + "-" + (++n));
            }
            Files.createDirectory(code.toPath());
            pendingCode = code;
            pendingPackage = pkg;
            File base = new File(code, "base.apk");
            boolean syncCode = sessionMetadata != null;
            com.gesher.app.ApkCode.copy(source, base, syncCode, true);
            if (metadata.isFile()) {
                com.gesher.app.ApkCode.copy(metadata, new File(code, "base.dm"), syncCode, false);
            }
            if (incomingSplits != null) {
                for (File split : incomingSplits) {
                    String targetName = splitFileName(split);
                    File target = new File(code, targetName);
                    if (!target.createNewFile()) {
                        throw new IOException("Conflicting split filenames: " + targetName);
                    }
                    com.gesher.app.ApkCode.copy(split, target, syncCode, true);
                    File splitMetadata = dexMetadata(split);
                    if (splitMetadata.isFile()) com.gesher.app.ApkCode.copy(splitMetadata,
                            new File(code, InstallSessionMetadata.dexName(targetName)), syncCode, false);
                }
            }
            if (sessionMetadata != null) sessionMetadata.copyTo(code);
            // Verification must apply to the bytes being published, not a mutable
            // download that could change after its initial parse/verification.
            ApkPackage staged = ApkPackage.parseCodeDirectory(code.getPath());
            ContactsProviderSupport.checkPackageAdmission(staged);
            android.content.pm.Signature[] stagedSigners = staged.verifiedSignatures();
            if (!pkg.equals(staged.packageName) || staged.versionCode() != parsed.versionCode()
                    || !Arrays.equals(newSigners, stagedSigners)
                    || (stagedSigners == null && hasSigningMaterial(base))
                    || (previous != null && previous.hasVerifiedSigningIdentity()
                            && !staged.updateContinuityFrom(previous))) {
                throw new SecurityException("INSTALL_FAILED_CHANGED_APK: " + pkg);
            }
            for (String copied : apksOf(code.getPath())) {
                if (new File(copied).equals(base)) continue;
                File split = new File(copied);
                android.content.pm.Signature[] copiedSigners = ApkPackage.verifySignatures(copied);
                if (!Arrays.equals(stagedSigners, copiedSigners)
                        || (copiedSigners == null && hasSigningMaterial(split))) {
                    throw new SecurityException("INSTALL_FAILED_CHANGED_SPLIT: " + pkg);
                }
            }
            try (PackageUids.Admission checked = PackageUids.prepare(List.of(staged), mPm.packages())) {
                // Recheck the copied cluster before stopping the working generation.
            }
            // The package's ABI over base.apk and its splits: an ABI split's libraries
            // (an .xapk's config.arm64_v8a.apk) go to lib/arm64 and the package runs as
            // arm64-v8a, not as an x86_64 package without its libraries.
            String[] apks = apksOf(code.getPath());
            String abi = NativeLibs.forApk(apks);
            String libDir = new File(code, "lib/" + NativeLibs.instructionSetDir(abi)).getPath();
            int libs = 0;
            for (String file : apks) libs += NativeLibs.extract(file, libDir, abi);
            // dexopt, as the package manager runs it at install (Dexopt; ADR 0054).
            Dexopt.onInstall(pkg, code.getPath(), staged.sharedLibraries);
            // The identity of the bytes published, checked when older code is migrated.
            String[] publishedDigest = {code.getName(), codeManifest(code.getPath())};
            long now = System.currentTimeMillis();
            Entry entry = new Entry(pkg, code.getPath(), old != null ? old.firstInstallTime : now,
                    now, installSource == null ? PackageInstallSource.UNKNOWN : installSource);
            ApkPackage installed = open(entry);
            installed.setRestrictedPermissionAllowlist(restrictedAllowlist);
            if (previous != null && previous.isSystemAddon()) {
                if (!GmsSignatureSpoofing.verifyAddonApk(pkg, installed.apkPath)) {
                    throw new SecurityException("INSTALL_FAILED_UNTRUSTED_ADDON_UPDATE: " + pkg);
                }
                installed.setSystemAddon(true);
            }
            commitAuthorized(authorize, () -> {
                // The incoming manifest cannot authorize moving an older app's data.
                // Boot preparation used the committed manifest before any update.
                installed.prepareInstallDataDirectories(old != null || previous != null);
                // Keep the running generation until parsing and native extraction succeed.
                if (old != null || previous != null) mAtm.forceStopPackage(pkg);
                LegacyKeyStoreArchive.prepare(previous != null ? previous : installed);
                if (previous != null && !previous.hasVerifiedSigningIdentity()) {
                    mPm.permissions().forgetPackage(pkg);
                    NotificationManagerService notifications = NotificationManagerService.sLast;
                    if (notifications != null) notifications.packageRemoved(pkg);
                }
                publishInstalled(entry, installed, publishedDigest);
                return null;
            });
            if (old != null && !old.codePath.equals(entry.codePath)) {
                delete(new File(old.codePath));
            }
            String what = old != null ? "updated" : "installed";
            SystemServer.log(what + " " + installed.describe() + ", in " + code.getPath()
                    + (libs > 0 ? ", " + libs + " native libraries (" + abi
                            + ")" : ""));
            if (confirmation == null) recordSource(original, pkg, code.getPath());
            mPm.packageInstalled(installed, old != null || previous != null, this);
            persistPermissionAdmission();
            return new String[] {pkg, what, code.getPath(), String.valueOf(installed.versionCode())};
        } finally {
            if (pendingCode != null) {
                // The registry is the commit point. An unpublished generation can
                // be removed without touching the previous package or its data.
                Entry committed = mEntries.get(pendingPackage);
                if (committed == null || !committed.codePath.equals(pendingCode.getPath())) delete(pendingCode);
            }
            if (tempDir != null) deleteTree(tempDir);
        }
    }

    /**
     * App installers enter the commit only after checking source access. Mode changes wait
     * until that commit finishes so an access denial cannot stop the existing target.
     * Host installs use the original publication path.
     */
    private <T> T commitAuthorized(Runnable authorize,
            java.util.concurrent.Callable<T> publication) throws Exception {
        if (authorize == null) return publication.call();
        return mPm.appOps().withInstallSourceMode(() -> {
            synchronized (mPm) { authorize.run(); }
            return publication.call();
        });
    }

    /** Owner creation can fail; finish it before committing the installed registry. */
    private void publishInstalled(Entry entry, ApkPackage installed) throws IOException {
        publishInstalled(entry, installed, null);
    }

    private void publishInstalled(Entry entry, ApkPackage installed, String[] codeDigest)
            throws IOException {
        synchronized (mPm) {
            try (PackageUids.Admission identity = mPm.prepareAdd(installed)) {
                identity.commit();
                // A failed registry write rolls back both attribution below and
                // the unaccepted UID/signer membership transaction on close.
                commitEntry(entry, codeDigest);
                identity.acceptPublished();
                mPm.publishPrepared(installed, this);
            }
        }
        Dexopt.packagesChanged();
    }

    private void commitEntry(Entry entry, String[] codeDigest) throws IOException {
        Entry previous = mEntries.put(entry.packageName, entry);
        Attribution metadata = mAttributions.remove(entry.packageName);
        String[] previousDigest = codeDigest == null ? null
                : mCodeDigests.put(entry.packageName, codeDigest);
        try {
            writeRegistry();
        } catch (IOException | RuntimeException failure) {
            if (codeDigest != null) {
                if (previousDigest == null) mCodeDigests.remove(entry.packageName);
                else mCodeDigests.put(entry.packageName, previousDigest);
            }
            if (previous == null) mEntries.remove(entry.packageName);
            else mEntries.put(entry.packageName, previous);
            if (metadata != null) mAttributions.put(entry.packageName, metadata);
            throw failure;
        }
    }

    /**
     * The registry already records the package; write the permission ledger with the
     * admission's restriction exemptions (or the session's opt-out) now rather than after
     * the usual delay. A boot finding no recorded state for a restricted permission keeps
     * it restricted, so a lost write can only withhold an exemption, never grant one.
     */
    private void persistPermissionAdmission() {
        if (!mPm.permissions().flushDecisions()) {
            SystemServer.log("install: permission state not yet persisted; it is retried with the next change");
        }
    }

    /** The "unchanged" answer for {@code pkg}, installed in {@code old}. */
    private String[] unchanged(String apk, String pkg, ApkPackage parsed, Entry old,
            PackageInstallSource installSource, java.util.Collection<String> restrictedAllowlist,
            Runnable authorize) throws Exception {
        // Only the recorded path, size and time were compared, not the bytes.
        return unchanged(apk, pkg, parsed, old, installSource, restrictedAllowlist, authorize,
                installSource != null, false);
    }

    /** The caller compared the incoming bytes with the installed ones. */
    private String[] unchanged(String apk, String pkg, ApkPackage parsed, Entry old,
            PackageInstallSource installSource, java.util.Collection<String> restrictedAllowlist,
            Runnable authorize, boolean explicitInstall) throws Exception {
        return unchanged(apk, pkg, parsed, old, installSource, restrictedAllowlist, authorize,
                explicitInstall, true);
    }

    private String[] unchanged(String apk, String pkg, ApkPackage parsed, Entry old,
            PackageInstallSource installSource, java.util.Collection<String> restrictedAllowlist,
            Runnable authorize, boolean explicitInstall, boolean bytesCompared) throws Exception {
        String[] result = commitAuthorized(authorize, () -> {
            Entry entry = old.withInstallSource(installSource);
            SystemServer.log("install " + apk + ": " + pkg + " is installed, unchanged ("
                    + old.codePath + ")");
            // Restore a lost read-only attribute. Bytes that were compared with the installed
            // ones make the installed code the baseline, so a fresh digest is recorded. A launch
            // that matched only the recorded path, size and time keeps and verifies the
            // existing digest instead of re-baselining on whatever is installed.
            String[] savedDigest = bytesCompared ? mCodeDigests.remove(pkg) : null;
            boolean digestRecorded = false;
            try {
                digestRecorded = repairCodeReadOnly(old, mCodeDigests);
            } catch (IOException cannotVerify) {
                // Unreadable right now: the code is checked again at the next boot.
                SystemServer.log("install " + pkg + ": cannot verify the installed code now: " + cannotVerify);
            } finally {
                if (!digestRecorded && savedDigest != null) mCodeDigests.put(pkg, savedDigest);
            }
            if (digestRecorded) writeRegistry();
            // A byte-identical APK can depend on changed XML, jar bytes or loader policy.
            boolean libraryChange = !parsed.sharedLibraries.matchesArtifacts(Dexopt.oatDir(old.codePath));
            boolean recompile = libraryChange || !new File(Dexopt.oatDir(old.codePath), "base.odex").isFile();
            if (recompile) {
                if (libraryChange) {
                    mAtm.forceStopPackage(pkg);
                    SystemServer.log("install " + pkg + ": shared-library context/content changed");
                }
                Dexopt.onInstall(pkg, old.codePath, parsed.sharedLibraries);
            }
            // A cache-only rebuild leaves attached processes and session handles valid.
            // Replacing the PM object would retire their identity without changing code.
            if (recompile && (libraryChange || mPm.get(pkg) == null)) {
                ApkPackage installed = open(entry);
                // A verified host reinstall is also an install request; attribution may be absent.
                if (explicitInstall) installed.setRestrictedPermissionAllowlist(restrictedAllowlist);
                ApkPackage previous = mPm.get(pkg);
                if (previous != null && previous.isSystemAddon()) {
                    if (!GmsSignatureSpoofing.verifyAddonApk(pkg, installed.apkPath)) {
                        throw new SecurityException("INSTALL_FAILED_UNTRUSTED_ADDON_UPDATE: " + pkg);
                    }
                    installed.setSystemAddon(true);
                }
                installed.prepareInstalledDataDirectories();
                if (entry != old) publishInstalled(entry, installed, null);
                else mPm.add(installed, this);
            } else {
                if (entry != old) {
                    // An explicit session reinstall can change attribution even when code bytes
                    // are unchanged. A direct host launch of the same file keeps the old record.
                    synchronized (mPm) {
                        persistInstallSource(mPm.get(pkg), entry.installSource);
                    }
                }
                // A verified explicit host or session reinstall adds installer eligibility.
                // Attribution alone cannot distinguish it from an ordinary launch.
                ApkPackage current = explicitInstall ? mPm.get(pkg) : null;
                if (current != null) mPm.permissions().addInstallerAllowlist(current, restrictedAllowlist);
            }
            return new String[] {pkg, "unchanged", old.codePath,
                    String.valueOf(parsed.versionCode())};
        });
        // After the authorized commit releases the AppOps mode lock (a policy write is
        // never flushed under an operation monitor), still before the result is reported.
        persistPermissionAdmission();
        return result;
    }

    /** {@code file}'s line in install-sources.list: path, size, time, .dm size and time. */
    private static String sourceKey(File file) throws IOException {
        File dm = dexMetadata(file);
        return file.getCanonicalPath() + "\t" + file.length() + "\t" + file.lastModified() + "\t"
                + (dm.isFile() ? dm.length() + "\t" + dm.lastModified() : "-1\t-1");
    }

    /**
     * The installed package {@code source} was last installed from, if the file (and its
     * .dm) has the same size and last write time and the package is still installed from
     * that code path; null otherwise.
     */
    private Entry recordedSource(File source) {
        // This cache describes only the base/archive and its .dm file. A base
        // path can stay unchanged while companions are added or replaced. Such
        // inputs must reach signature/cluster validation and sameSplits instead
        // of reusing the previously installed graph from the base-only cache.
        File[] splits = companionSplits(source);
        if (splits != null && splits.length != 0) return null;
        try {
            File f = new File(Device.dataDir(), SOURCES);
            if (!f.isFile()) return null;
            String key = sourceKey(source) + "\t";
            for (String line : Files.readAllLines(f.toPath(), StandardCharsets.UTF_8)) {
                if (!line.startsWith(key)) continue;
                String[] rest = line.substring(key.length()).split("\t");
                if (rest.length < 2) return null;
                Entry e = mEntries.get(rest[0]);
                if (e == null || !e.codePath.equals(rest[1]) || mPm.get(e.packageName) == null
                        || !new File(e.codePath, "base.apk").isFile()) {
                    return null;
                }
                File[] installedSplits = companionSplits(new File(e.codePath, "base.apk"));
                if (installedSplits != null && installedSplits.length != 0) return null;
                return e;
            }
        } catch (IOException e) {
            SystemServer.log("install-sources.list: " + e);
        }
        return null;
    }

    /** Records that {@code source} is installed as {@code pkg} in {@code codePath}. */
    private static void recordSource(File source, String pkg, String codePath) {
        try {
            File f = new File(Device.dataDir(), SOURCES);
            String path = source.getCanonicalPath() + "\t";
            List<String> lines = new ArrayList<>();
            if (f.isFile()) {
                for (String line : Files.readAllLines(f.toPath(), StandardCharsets.UTF_8)) {
                    if (!line.startsWith(path)) lines.add(line);
                }
            }
            lines.add(sourceKey(source) + "\t" + pkg + "\t" + codePath);
            while (lines.size() > 200) lines.remove(0);
            f.getParentFile().mkdirs();
            Files.write(f.toPath(), lines, StandardCharsets.UTF_8);
        } catch (IOException e) {
            SystemServer.log("install-sources.list: " + e);
        }
    }

    /**
     * Stages {@code archive}'s APKs in {@code directory} under the names the package manager
     * gives a package's files, taken from their manifests rather than from the archive:
     * {@code base.apk} and {@code split_<split name>.apk}, each with the {@code .dm} beside
     * it in the archive. Archive paths never reach the filesystem, so entries of different
     * folders with the same file name neither collide nor leave the directory.
     */
    private static File extractBundle(File archive, File directory, List<File> splits) throws IOException {
        File base = null;
        byte[] buffer = new byte[64 * 1024];
        try (java.util.zip.ZipFile zip = new java.util.zip.ZipFile(archive)) {
            // An APK set holds alternatives (variants, standalones, other devices' splits):
            // only the APKs this device gets are installed.
            List<java.util.zip.ZipEntry> apks = new ArrayList<>();
            for (String path : PackageBundles.select(zip,
                    PackageBundles.Device.gesher(android.os.Build.VERSION.SDK_INT))) {
                apks.add(zip.getEntry(path));
            }
            Map<String, java.util.zip.ZipEntry> dexMetadata = new LinkedHashMap<>();
            java.util.Enumeration<? extends java.util.zip.ZipEntry> entries = zip.entries();
            while (entries.hasMoreElements()) {
                java.util.zip.ZipEntry entry = entries.nextElement();
                String name = entry.getName();
                if (!entry.isDirectory() && name.endsWith(".dm")) {
                    dexMetadata.put(name.substring(0, name.length() - 3), entry);
                }
            }
            for (int i = 0; i < apks.size(); i++) {
                java.util.zip.ZipEntry entry = apks.get(i);
                // A generated name until the manifest names it.
                File staged = new File(directory, i + ".apk");
                unzip(zip, entry, staged, buffer);
                String split = ApkPackage.splitName(staged);
                String name = InstalledSplitSet.apkName(split);
                File target = new File(directory, name);
                if (target.exists()) {
                    throw new IOException(split == null ? "Multiple base APKs in " + archive
                            : "Split " + split + " defined more than once in " + archive);
                }
                Files.move(staged.toPath(), target.toPath());
                String path = entry.getName();
                java.util.zip.ZipEntry dm = dexMetadata.get(path.substring(0, path.length() - 4));
                if (dm != null) {
                    unzip(zip, dm, new File(directory, InstallSessionMetadata.dexName(name)), buffer);
                }
                if (split == null) {
                    base = target;
                } else {
                    splits.add(target);
                }
            }
        }
        if (base == null) throw new IOException("No base APK in " + archive);
        return base;
    }

    private static void unzip(java.util.zip.ZipFile zip, java.util.zip.ZipEntry entry, File out,
            byte[] buffer) throws IOException {
        try (InputStream in = zip.getInputStream(entry);
                OutputStream os = Files.newOutputStream(out.toPath(), StandardOpenOption.CREATE_NEW)) {
            for (int n; (n = in.read(buffer)) > 0; ) os.write(buffer, 0, n);
        }
    }

    synchronized boolean ordinaryInstalled(ApkPackage target) {
        if (target == null || target.isSystemAddon()) return false;
        Entry entry = mEntries.get(target.packageName);
        return entry != null && mPm.get(target.packageName) == target
                && new File(entry.codePath, "base.apk").equals(new File(target.apkPath));
    }

    private void recoverRemovals() throws IOException {
        if (mRemovalActive) throw new IllegalStateException("Package removal is active");
        PackageRemovalStorage.recover(codePaths());
        mPm.recoveredPackageRemovals();
        // Finish a committed owner retirement before any reinstall can publish.
        mPm.reconcileAccountRemovals(mEntries.keySet());
    }

    private void reconcileAccountRemovalsBestEffort() {
        try {
            mPm.reconcileAccountRemovals(mEntries.keySet());
        } catch (RuntimeException failure) {
            // The account store keeps the retirement marker. Startup and an
            // already committed uninstall can succeed, but mutations retry it.
            SystemServer.log("pending account retirement: " + failure.getClass().getSimpleName());
        }
    }

    /** Uninstalls only a persistent ordinary package, retaining its allocated UID tombstone. */
    synchronized boolean uninstall(String packageName) throws IOException {
        recoverRemovals();
        Entry e = mEntries.get(packageName);
        if (e == null) return false;
        ApkPackage target = mPm.get(packageName);
        if (!ordinaryInstalled(target)) throw new SecurityException("System or nonpersistent package");
        // removePrepared clears the package's enabled state after publication.
        // Native retirement must still name this exact installation generation.
        final java.util.UUID removalOwner = ProtectedRuntime.enabled()
                ? java.util.UUID.fromString(target.enabledStateOwner()) : null;
        String container = AppSandbox.installationContainer(target);
        PackageRemovalStorage quarantine = new PackageRemovalStorage(packageName, e.codePath);
        mPm.beginPackageRemoval(target);
        mRemovalActive = true;
        boolean committed = false, restored = false, nativeAttempted = false, nativeStopped = false;
        Attribution metadata = mAttributions.get(packageName);
        try {
            Dexopt.packageChanging(packageName);
            Dexopt.awaitCompiler();
            mPm.checkPackageRemoval(packageName);
            mAtm.forceStopPackage(packageName);
            // Fail closed on persistent revocation errors. A failed removal can leave
            // fewer grants, but never restores a capability across a later reinstall.
            mPm.revokePackageCapabilities(packageName);
            mPm.permissions().forgetPackage(packageName);
            NotificationManagerService notifications = NotificationManagerService.sLast;
            if (notifications != null) notifications.packageRemoved(packageName);
            // Retire any background start already queued while capabilities were canceled.
            mAtm.forceStopPackage(packageName);
            if (SystemServer.isProtectedDevice()) {
                quarantine.beginNativeFence(target.enabledStateOwner());
                nativeAttempted = true;
                nativeStopped = Zygote.changeProtectedInstallation(target, true);
                if (!nativeStopped) {
                    throw new IOException("Could not revoke native process identity for " + packageName);
                }
                quarantine.acknowledgeNativeStop(target.enabledStateOwner());
            }
            try (PackageUids.Admission identity = PackageUids.prepareRetire(target)) {
                quarantine.stage(nativeStopped ? (code, trash) ->
                        Zygote.nativeHeldInstallationCode(Zygote.windowsPath(code.toString()),
                                Zygote.windowsPath(trash.toString())) : null);
                identity.commit();
                mEntries.remove(packageName);
                mAttributions.remove(packageName);
                writeRegistry();
                committed = true;
                identity.acceptPublished();
                mPm.removePrepared(packageName);
            }
        } catch (IOException | RuntimeException failure) {
            if (!committed) {
                mEntries.put(packageName, e);
                if (metadata != null) mAttributions.put(packageName, metadata);
                try {
                    if (nativeAttempted) quarantine.verifyRollbackOwner(target.enabledStateOwner());
                    quarantine.rollback();
                    if (nativeAttempted) {
                        quarantine.verifyRestoredOwner(target.enabledStateOwner());
                        if (!nativeStopped || !Zygote.changeProtectedInstallation(target, false)) {
                            throw new IOException("Could not restore native process identity for " + packageName);
                        }
                        quarantine.releaseNativeFence();
                    }
                    restored = true;
                    quarantine.discard();
                }
                catch (IOException | RuntimeException restore) { failure.addSuppressed(restore); }
            }
            throw failure;
        } finally {
            mRemovalActive = false;
            Dexopt.packagesChanged();
            if (committed || restored) {
                mPm.endPackageRemoval(target);
                reconcileAccountRemovalsBestEffort();
            }
        }
        if (removalOwner != null && !Zygote.retireProtectedInstallation(packageName, removalOwner))
            throw new IOException("Package removal committed; native installation retirement remains pending for " + packageName);
        quarantine.discardCommitted(); // Locked remnants stay private and are reaped at next boot.
        Dexopt.deleteProfiles(packageName);
        AppSandbox.deleteContainer(packageName, container);
        mPm.packageRemoved(target, this);
        SystemServer.log("uninstalled " + packageName + " (" + e.codePath + ")");
        return true;
    }

    private static File dexMetadata(File apk) {
        return HostInstallSnapshot.dexMetadata(apk);
    }

    private static boolean hasSigningMaterial(File apk) throws IOException {
        if (android.util.apk.ApkSignatureSchemeV2Verifier.hasSignature(apk.getPath())
                || android.util.apk.ApkSignatureSchemeV3Verifier.hasSignature(apk.getPath())) return true;
        try (java.util.zip.ZipFile zip = new java.util.zip.ZipFile(apk)) {
            java.util.Enumeration<? extends java.util.zip.ZipEntry> entries = zip.entries();
            while (entries.hasMoreElements()) {
                String name = entries.nextElement().getName().toUpperCase(java.util.Locale.ROOT);
                if (name.startsWith("META-INF/") && (name.endsWith(".RSA")
                        || name.endsWith(".DSA") || name.endsWith(".EC"))) return true;
            }
        }
        return false;
    }

    private static boolean sameMetadata(File source, File installed) throws IOException {
        return source.isFile() ? sameContent(source, installed) : !installed.exists();
    }

    private static boolean sameContent(File a, File b) throws IOException {
        if (!b.isFile() || a.length() != b.length()) return false;
        try (InputStream x = new BufferedInputStream(new FileInputStream(a));
                InputStream y = new BufferedInputStream(new FileInputStream(b))) {
            byte[] bx = new byte[64 * 1024];
            byte[] by = new byte[64 * 1024];
            while (true) {
                int n = readFully(x, bx);
                int m = readFully(y, by);
                if (n != m) return false;
                if (n == 0) return true;
                for (int i = 0; i < n; i++) {
                    if (bx[i] != by[i]) return false;
                }
            }
        }
    }

    private static int readFully(InputStream in, byte[] buffer) throws IOException {
        int total = 0;
        for (int n; total < buffer.length
                && (n = in.read(buffer, total, buffer.length - total)) > 0; ) {
            total += n;
        }
        return total;
    }

    /**
     * Deletes a retired code tree. Parsing releases its private APK mappings before returning.
     * A generation still held by an app remains eligible for the next startup's cleanup.
     */
    private static void delete(File f) {
        if (!deleteTree(f)) SystemServer.log("cannot delete " + f + " now");
    }

    private static boolean deleteTree(File f) {
        return PackageRemovalStorage.deleteNoFollow(f.toPath());
    }
}
