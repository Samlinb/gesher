/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.*;
import java.nio.file.*;
import java.util.function.BooleanSupplier;

/** Real desktop filesystem operations through the closed WTS-user helper. */
public final class DesktopFiles {
    private DesktopFiles() {}
    static final int STAT = 1, LIST = 2, CREATE = 3, MOVE = 4, DELETE = 5, SAME = 6;
    static boolean enabled() {
        String value = System.getenv("GESHER_DESKTOP_RESOURCES");
        return value != null && !value.isEmpty();
    }
    static int refreshDesktopSnapshot() { return nativeRefreshDesktopSnapshot(); }
    private static native int nativeRefreshDesktopSnapshot();
    private static native String[] nativeQuery(int operation, String[] arguments, int flags) throws IOException;
    private static native int nativeOpen(String windowsPath, int parcelMode) throws IOException;
    private static native String[] nativePick(int mode, String title, String suggested, String initial,
            String filter, String extension, boolean multiple, boolean localOnly, int ownerPid,
            BooleanSupplier active) throws IOException;
    static native float[] nativeFrame(String title, String windowsPath, int frameWidth,
            int frameHeight, int ownerPid, BooleanSupplier active) throws IOException;
    private static boolean explicitDrive(String path) {
        return path.matches("/mnt/[A-Za-z](?:/.*)?") || path.startsWith("/mnt/unc/");
    }
    private static char documentDrive() {
        String drive = System.getenv("GESHER_DOCUMENTS_DRIVE");
        if (drive == null || !drive.matches("[A-Z]"))
            throw new SecurityException("The original document namespace drive is unavailable");
        return drive.charAt(0);
    }
    static String windows(File file) {
        String result = Zygote.windowsPath(file.getPath());
        if (enabled() && file.getPath().startsWith("/") && !explicitDrive(file.getPath())) {
            if (result.length() < 3 || result.charAt(1) != ':')
                throw new SecurityException("Invalid original document namespace");
            result = documentDrive() + result.substring(1);
        }
        return result;
    }
    /** New selections always carry their drive; persisted older URI IDs keep theirs. */
    static String fromSelection(String windowsPath) {
        String path = Zygote.fromWindowsPath(windowsPath);
        if (!enabled()) return path;
        String raw = windowsPath.replace('\\', '/');
        if (raw.startsWith("//?/")) raw = raw.substring(4);
        if (raw.length() >= 3 && Character.isLetter(raw.charAt(0)) && raw.charAt(1) == ':' && !explicitDrive(path))
            return "/mnt/" + Character.toLowerCase(raw.charAt(0)) + (path.equals("/") ? "" : path);
        return path;
    }
    private static String canonical(String windowsPath, String original) {
        String result = fromSelection(windowsPath);
        if (original.startsWith("/") && !explicitDrive(original)) {
            String prefix = "/mnt/" + Character.toLowerCase(documentDrive());
            if (result.equals(prefix)) return "/";
            if (result.startsWith(prefix + "/")) return result.substring(prefix.length());
        }
        return result;
    }
    private static String[] stat(File file) throws IOException {
        String[] values = nativeQuery(STAT, new String[]{windows(file)}, 0);
        if (values == null || values.length != 8 || values[0] == null || values[7] == null ||
                !("file".equals(values[1]) || "directory".equals(values[1])))
            throw new IOException("Invalid desktop filesystem metadata");
        if (values[0].isEmpty() || values[7].isEmpty()) throw new IOException("Missing desktop identity");
        for (int i = 4; i <= 6; ++i) if (!("0".equals(values[i]) || "1".equals(values[i])))
            throw new IOException("Invalid desktop access metadata");
        try { if (Long.parseLong(values[2]) < 0) throw new NumberFormatException(); Long.parseLong(values[3]); }
        catch (RuntimeException malformed) { throw new IOException("Invalid desktop file size/time", malformed); }
        return values;
    }
    static File file(String path) { return enabled() ? new DesktopFile(path) : new File(path); }
    static boolean local(String windowsPath) throws IOException {
        String[] values = nativeQuery(STAT, new String[]{windowsPath}, 0);
        if (values == null || values.length != 8 || !("0".equals(values[6]) || "1".equals(values[6])))
            throw new IOException("Invalid desktop locality result");
        return "1".equals(values[6]);
    }
    static String[] pick(int mode, String title, String suggested, String initial, String filter,
            String extension, boolean multiple, boolean localOnly, int ownerPid, BooleanSupplier active) throws IOException {
        return nativePick(mode, title, suggested, initial, filter, extension, multiple, localOnly, ownerPid, active);
    }
    // desktop_filesystem_wire.h. Separate status and position channels:
    // asking whether location is enabled must never request coordinates.
    static String[] locationStatus() throws IOException {
        return nativeQuery(13, new String[0], 0);
    }
    static String[] locationFix(boolean high, long maxAgeMs, long timeoutMs) throws IOException {
        return nativeQuery(14, new String[]{Long.toString(Math.min(maxAgeMs, 86_400_000L)),
                Long.toString(timeoutMs)}, high ? 1 : 0);
    }
    static boolean openUrl(String url) throws IOException {
        if (url == null || url.length() > 32768 || url.indexOf('\0') >= 0 || url.indexOf('\r') >= 0 || url.indexOf('\n') >= 0)
            return false;
        int colon = url.indexOf(':');
        if (colon <= 0) return false;
        if (!"ms-settings:privacy-location".equals(url)
                && !java.util.Set.of("http", "https", "mailto", "tel", "sms", "geo")
                        .contains(url.substring(0, colon).toLowerCase(java.util.Locale.ROOT))) return false;
        return answer(nativeQuery(10, new String[]{url}, 0));
    }
    static boolean hasUrlHandler(String scheme) throws IOException {
        if (scheme == null || !scheme.matches("[A-Za-z][A-Za-z0-9+.-]{0,63}")) return false;
        return answer(nativeQuery(11, new String[]{scheme}, 0));
    }
    private static boolean answer(String[] values) throws IOException {
        if (values == null || values.length != 1 || !("0".equals(values[0]) || "1".equals(values[0])))
            throw new IOException("Invalid desktop operation result");
        return "1".equals(values[0]);
    }
    static int open(File file, int mode) throws IOException {
        int fd = nativeOpen(windows(file), mode);
        if (fd < 0) throw new IOException("Desktop document open returned no descriptor");
        return fd;
    }
    static void create(File file, boolean directory) throws IOException {
        if (enabled()) nativeQuery(CREATE, new String[]{windows(file)}, directory ? 1 : 0);
        else if (directory) Files.createDirectory(file.toPath()); else Files.createFile(file.toPath());
    }
    static void move(File from, File to) throws IOException {
        if (enabled()) nativeQuery(MOVE, new String[]{windows(from), windows(to)}, 0);
        else Files.move(from.toPath(), to.toPath());
    }
    static void delete(File file) throws IOException {
        if (enabled()) nativeQuery(DELETE, new String[]{windows(file)}, 0); else Files.delete(file.toPath());
    }
    static Object key(File file) throws IOException {
        return enabled() ? stat(file)[7] : Files.readAttributes(file.toPath(), java.nio.file.attribute.BasicFileAttributes.class).fileKey();
    }
    static boolean same(File from, File to) throws IOException {
        if (!enabled()) return Files.isSameFile(from.toPath(), to.toPath());
        String[] result = nativeQuery(SAME, new String[]{windows(from), windows(to)}, 0);
        if (result == null || result.length != 1 || !("0".equals(result[0]) || "1".equals(result[0])))
            throw new IOException("Invalid desktop identity comparison");
        return "1".equals(result[0]);
    }
    /** Android supplies MIME extension handling; allocate its collision suffix remotely. */
    static File collision(File base, int attempt) {
        if (!enabled() || attempt == 0) return file(base.getPath());
        String name = base.getName(); int dot = name.lastIndexOf('.');
        String stem = dot > 0 ? name.substring(0, dot) : name, extension = dot > 0 ? name.substring(dot) : "";
        return file(new File(base.getParentFile(), stem + " (" + attempt + ")" + extension).getPath());
    }
    /** Metadata only; opening and mutation always revalidate the real original. */
    private static final class DesktopFile extends File {
        DesktopFile(String path) { super(path); }
        private transient String[] cached;
        private transient long cachedAt;
        private synchronized String[] metadata() throws IOException {
            long now = System.nanoTime();
            // A provider row asks for type, size, time and access repeatedly.
            // Reuse one real snapshot briefly; every native open/mutation and
            // explicit identity check still validates the original object.
            if (cached == null || now - cachedAt > 50_000_000L) {
                cached = stat(this); cachedAt = now;
            }
            return cached;
        }
        @Override public String getCanonicalPath() throws IOException { return canonical(metadata()[0], getPath()); }
        @Override public File getCanonicalFile() throws IOException { return new DesktopFile(getCanonicalPath()); }
        @Override public File getAbsoluteFile() { return new DesktopFile(getAbsolutePath()); }
        @Override public File getParentFile() { String parent = getParent(); return parent == null ? null : new DesktopFile(parent); }
        @Override public boolean exists() { try { metadata(); return true; } catch (IOException absent) { return false; } }
        @Override public boolean isFile() { try { return "file".equals(metadata()[1]); } catch (IOException absent) { return false; } }
        @Override public boolean isDirectory() { try { return "directory".equals(metadata()[1]); } catch (IOException absent) { return false; } }
        @Override public long length() { try { return Long.parseLong(metadata()[2]); } catch (IOException absent) { return 0; } }
        @Override public long lastModified() { try { return Long.parseLong(metadata()[3]); } catch (IOException absent) { return 0; } }
        @Override public boolean canRead() { try { return "1".equals(metadata()[4]); } catch (IOException absent) { return false; } }
        @Override public boolean canWrite() { try { return "1".equals(metadata()[5]); } catch (IOException absent) { return false; } }
        @Override public File[] listFiles() {
            try {
                String[] names = nativeQuery(LIST, new String[]{windows(this)}, 0);
                if (names == null || names.length > 65536) return null;
                File[] result = new File[names.length];
                for (int i = 0; i < names.length; ++i) result[i] = new DesktopFile(canonical(names[i], getPath()));
                return result;
            } catch (IOException unavailable) { return null; }
        }
    }
}
