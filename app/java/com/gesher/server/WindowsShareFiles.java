/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.io.OutputStream;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.function.BooleanSupplier;

/**
 * The copies of an application's shared streams that Windows' Share UI reads
 * (docs/windows-share.md). Windows targets read files, not Android content URIs, so
 * each stream the sender could delegate is copied once into a private directory
 * for one share, under its provider's display name. The directory is removed when
 * the share is over (Windows completed or released it, the 30-second grace period
 * after a dismissal or a failed request expired, or the 30-minute limit passed),
 * when preparing it fails, or by the next server's sweep after a crash. Plain Java:
 * no Android or Windows dependency.
 */
final class WindowsShareFiles {
    static final int MAX_FILES = 64;
    static final long MAX_BYTES = 2L << 30;
    /** Directories older than this were left by an earlier server process. */
    static final long STALE_MS = 60L * 60 * 1000;
    static final int MAX_NAME = 120;
    private static final int CHUNK = 64 * 1024;
    private static final SecureRandom RANDOM = new SecureRandom();

    /** One stream: opened only after the sender's access was checked. */
    interface Source {
        InputStream open() throws IOException;
        /** The provider's display name, or null. */
        String displayName();
        /** The file extension of the stream's MIME type, or null. */
        String extension();
    }

    final File directory;
    final List<File> files;

    private WindowsShareFiles(File directory, List<File> files) {
        this.directory = directory;
        this.files = Collections.unmodifiableList(files);
    }

    /**
     * Copies every source, in order, or none: on any failure, a limit, or when
     * {@code active} turns false, the partial directory is removed and the failure
     * is thrown. Each file has its own numbered directory, so two streams with the
     * same display name keep that name.
     */
    static WindowsShareFiles copy(File root, List<? extends Source> sources,
            BooleanSupplier active, long maxBytes) throws IOException {
        return copy(root, sources, active, maxBytes, () -> { });
    }

    static WindowsShareFiles copy(File root, List<? extends Source> sources,
            BooleanSupplier active, long maxBytes, Runnable cleanupFailure) throws IOException {
        if (sources.size() > MAX_FILES) throw new IOException("Too many shared streams: " + sources.size());
        if (!root.isDirectory() && !root.mkdirs() && !root.isDirectory()) {
            throw new IOException("No share directory " + root);
        }
        File directory = null;
        for (int attempt = 0; attempt < 8 && directory == null; ++attempt) {
            File candidate = new File(root, "share-" + Long.toHexString(RANDOM.nextLong() & Long.MAX_VALUE));
            if (candidate.mkdir()) directory = candidate;
        }
        if (directory == null) throw new IOException("Cannot create a share directory in " + root);
        List<File> files = new ArrayList<>(sources.size());
        WindowsShareFiles result = new WindowsShareFiles(directory, files);
        boolean complete = false;
        try {
            long total = 0;
            byte[] buffer = new byte[CHUNK];
            for (int i = 0; i < sources.size(); ++i) {
                live(active);
                Source source = sources.get(i);
                File parent = new File(directory, Integer.toString(i));
                if (!parent.mkdir()) throw new IOException("Cannot create " + parent);
                File file = new File(parent, fileName(source.displayName(), source.extension(), i));
                try (InputStream in = source.open()) {
                    if (in == null) throw new IOException("Provider returned no stream");
                    try (OutputStream out = new FileOutputStream(file)) {
                        files.add(file);
                        for (int read; (read = in.read(buffer)) != -1; ) {
                            total += read;
                            if (total > maxBytes) throw new IOException("Shared streams exceed " + maxBytes + " bytes");
                            out.write(buffer, 0, read);
                            live(active);
                        }
                    }
                }
            }
            live(active);
            complete = true;
            return result;
        } finally {
            if (!complete && !result.delete()) cleanupFailure.run();
        }
    }

    private static void live(BooleanSupplier active) throws InterruptedIOException {
        if (!active.getAsBoolean()) throw new InterruptedIOException("The share was abandoned");
    }

    /** Removes the directory and everything in it; true when nothing remains. */
    boolean delete() {
        return deleteTree(directory);
    }

    static boolean hasCopies(File root) throws IOException {
        File[] entries = root.listFiles();
        if (entries == null) {
            if (root.exists()) throw new IOException("Cannot inspect Windows share directory");
            return false;
        }
        for (File entry : entries) if (entry.getName().startsWith("share-")) return true;
        return false;
    }

    /** Removes directories an earlier server left behind (crash, forced exit). */
    static void sweep(File root, long now, long maxAgeMs) {
        File[] entries = root.listFiles();
        if (entries == null) return;
        for (File entry : entries) {
            if (entry.getName().startsWith("share-") && now - entry.lastModified() > maxAgeMs) {
                deleteTree(entry);
            }
        }
    }

    private static boolean deleteTree(File file) {
        boolean removed = true;
        File[] children = file.isDirectory() ? file.listFiles() : null;
        if (children != null) for (File child : children) removed &= deleteTree(child);
        return file.delete() && removed || !file.exists();
    }

    /**
     * A Windows file name for a display name: its last path segment, with Windows'
     * reserved characters replaced, no trailing dots/spaces, no device name, and the
     * MIME type's extension when the name has none. Without a usable name the file is
     * "shared-N". The name is display metadata; the bytes are the stream's.
     */
    static String fileName(String displayName, String extension, int index) {
        String name = displayName == null ? "" : displayName;
        int slash = Math.max(name.lastIndexOf('/'), name.lastIndexOf('\\'));
        if (slash >= 0) name = name.substring(slash + 1);
        StringBuilder clean = new StringBuilder(name.length());
        for (int i = 0; i < name.length(); ++i) {
            char c = name.charAt(i);
            clean.append(c < 0x20 || c == 0x7f || "<>:\"/\\|?*".indexOf(c) >= 0 ? '_' : c);
        }
        name = clean.toString().trim();
        while (name.endsWith(".") || name.endsWith(" ")) name = name.substring(0, name.length() - 1);
        if (name.isEmpty()) name = "shared-" + (index + 1);
        int dot = name.lastIndexOf('.');
        String base = dot > 0 ? name.substring(0, dot) : name;
        String suffix = dot > 0 ? name.substring(dot) : "";
        if (suffix.isEmpty() && extension != null && !extension.isEmpty()
                && extension.chars().allMatch(c -> c < 0x80 && Character.isLetterOrDigit(c))) {
            suffix = "." + extension;
        }
        if (reserved(base)) base = "_" + base;
        if (suffix.length() > 16) { base += suffix; suffix = ""; }
        int room = MAX_NAME - suffix.length();
        if (base.length() > room) {
            int end = room;
            if (Character.isHighSurrogate(base.charAt(end - 1))) --end;
            base = base.substring(0, end);
        }
        return base + suffix;
    }

    private static boolean reserved(String base) {
        String upper = base.toUpperCase(Locale.ROOT);
        int dot = upper.indexOf('.');
        if (dot >= 0) upper = upper.substring(0, dot);
        upper = upper.trim();
        if (upper.equals("CON") || upper.equals("PRN") || upper.equals("AUX") || upper.equals("NUL")) return true;
        return upper.length() == 4 && (upper.startsWith("COM") || upper.startsWith("LPT"))
                && upper.charAt(3) >= '1' && upper.charAt(3) <= '9';
    }
}
