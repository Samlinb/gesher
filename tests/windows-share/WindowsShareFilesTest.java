/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * The production WindowsShareFiles on real host files (docs/windows-share.md): the
 * copies Windows reads are exactly the streams' bytes, all-or-nothing, bounded, and
 * removed on failure, abandonment, release and after a crash. Sources are fixtures.
 */
public final class WindowsShareFilesTest {
    private static int checks;

    private static void check(boolean value, String message) {
        if (!value) throw new AssertionError(message);
        checks++;
    }

    interface Action { void run() throws Exception; }

    private static void fails(Class<? extends Throwable> expected, Action action, String message) throws Exception {
        try { action.run(); }
        catch (Throwable failure) {
            if (expected.isInstance(failure)) { checks++; return; }
            throw new AssertionError(message + ": got " + failure, failure);
        }
        throw new AssertionError(message + ": no " + expected.getSimpleName());
    }

    static class Source implements WindowsShareFiles.Source {
        final String name, extension;
        final byte[] bytes;
        final IOException failure;
        final AtomicInteger opened = new AtomicInteger();
        Source(String name, String extension, byte[] bytes) { this(name, extension, bytes, null); }
        Source(String name, String extension, byte[] bytes, IOException failure) {
            this.name = name; this.extension = extension; this.bytes = bytes; this.failure = failure;
        }
        @Override public InputStream open() throws IOException {
            opened.incrementAndGet();
            if (failure != null) throw failure;
            return bytes == null ? null : new ByteArrayInputStream(bytes);
        }
        @Override public String displayName() { return name; }
        @Override public String extension() { return extension; }
    }

    private static byte[] bytes(String text) { return text.getBytes(StandardCharsets.UTF_8); }

    private static int entries(File root) {
        File[] list = root.listFiles();
        return list == null ? 0 : list.length;
    }

    private static void names() {
        check(WindowsShareFiles.fileName("photo.jpg", "png", 0).equals("photo.jpg"),
                "A display name with an extension is kept, never retyped");
        check(WindowsShareFiles.fileName("report", "pdf", 0).equals("report.pdf"),
                "A name without extension gains its MIME type's extension");
        check(WindowsShareFiles.fileName(null, "png", 0).equals("shared-1.png"), "No name: shared-N");
        check(WindowsShareFiles.fileName("", null, 2).equals("shared-3"), "No name or type: shared-N");
        check(WindowsShareFiles.fileName("../../secret.txt", null, 0).equals("secret.txt")
                && WindowsShareFiles.fileName("..\\..\\x.txt", null, 0).equals("x.txt"),
                "Path segments of a display name cannot escape the share directory");
        check(WindowsShareFiles.fileName("a:b*c?<d>|\"e\".txt", null, 0).equals("a_b_c__d___e_.txt"),
                "Windows' reserved characters are replaced");
        check(WindowsShareFiles.fileName("tab\there\u0001.txt", null, 0).equals("tab_here_.txt"),
                "Control characters are replaced");
        check(WindowsShareFiles.fileName("CON", "txt", 0).equals("_CON.txt")
                && WindowsShareFiles.fileName("lpt1.log", null, 0).equals("_lpt1.log")
                && WindowsShareFiles.fileName("COM10.txt", null, 0).equals("COM10.txt"),
                "Device names cannot become device paths");
        check(WindowsShareFiles.fileName("name. . .", null, 0).equals("name")
                && WindowsShareFiles.fileName("...", null, 4).equals("shared-5"),
                "Trailing dots and spaces are removed");
        check(WindowsShareFiles.fileName("data", "p/df", 0).equals("data"),
                "An unusable extension is not appended");
        StringBuilder longName = new StringBuilder();
        for (int i = 0; i < 300; ++i) longName.append('n');
        String shortened = WindowsShareFiles.fileName(longName + ".txt", null, 0);
        check(shortened.length() == WindowsShareFiles.MAX_NAME && shortened.endsWith(".txt"),
                "Long names are shortened, keeping their extension");
        StringBuilder emoji = new StringBuilder();
        for (int i = 0; i < 59; ++i) emoji.append('a');
        for (int i = 0; i < 40; ++i) emoji.append("😀");
        String cut = WindowsShareFiles.fileName(emoji.toString(), null, 0);
        check(!Character.isHighSurrogate(cut.charAt(cut.length() - 1)), "Shortening never splits a surrogate pair");
        check(WindowsShareFiles.fileName("קובץ.txt", null, 0).equals("קובץ.txt"),
                "Non-Latin names are preserved");
    }

    private static void copies(File root) throws Exception {
        Source first = new Source("same.txt", "txt", bytes("first stream"));
        Source second = new Source("same.txt", "txt", bytes("second stream"));
        Source binary = new Source(null, "bin", new byte[]{0, 1, 2, (byte) 0xff});
        WindowsShareFiles files = WindowsShareFiles.copy(root, List.of(first, second, binary), () -> true,
                WindowsShareFiles.MAX_BYTES);
        check(files.directory.getParentFile().equals(root) && files.directory.getName().startsWith("share-"),
                "One private directory per share under the root");
        check(files.files.size() == 3 && files.files.get(0).getName().equals("same.txt")
                && files.files.get(1).getName().equals("same.txt") && files.files.get(2).getName().equals("shared-3.bin")
                && !files.files.get(0).equals(files.files.get(1)), "Each stream keeps its name in its own slot, in order");
        check(new String(Files.readAllBytes(files.files.get(0).toPath()), StandardCharsets.UTF_8).equals("first stream")
                && new String(Files.readAllBytes(files.files.get(1).toPath()), StandardCharsets.UTF_8).equals("second stream")
                && java.util.Arrays.equals(Files.readAllBytes(files.files.get(2).toPath()), new byte[]{0, 1, 2, (byte) 0xff}),
                "The copies are the streams' exact bytes");
        fails(UnsupportedOperationException.class, () -> files.files.add(new File("x")), "The file list is immutable");
        check(files.delete() && !files.directory.exists(), "Release removes every copy");
        check(files.delete(), "Removing twice is harmless");
        check(entries(root) == 0, "Nothing remains after release");
    }

    private static void failures(File root) throws Exception {
        Source good = new Source("a.txt", null, bytes("a"));
        Source broken = new Source("b.txt", null, null, new IOException("provider failed"));
        fails(IOException.class, () -> WindowsShareFiles.copy(root, List.of(good, broken), () -> true, 1 << 20),
                "A failing stream fails the share");
        check(entries(root) == 0, "A failed share leaves no partial copies");

        fails(IOException.class, () -> WindowsShareFiles.copy(root, List.of(new Source("n.txt", null, null)), () -> true, 1 << 20),
                "A provider without a stream fails the share");
        check(entries(root) == 0, "No copy remains for a missing stream");

        byte[] big = new byte[200 * 1024];
        fails(IOException.class, () -> WindowsShareFiles.copy(root, List.of(new Source("big.bin", null, big)), () -> true, 100 * 1024),
                "The byte bound is enforced");
        check(entries(root) == 0, "An oversized share leaves nothing");

        AtomicBoolean active = new AtomicBoolean(true);
        Source abandon = new Source("slow.bin", null, big) {
            @Override public InputStream open() throws IOException {
                InputStream in = super.open();
                return new InputStream() {
                    @Override public int read() throws IOException { return in.read(); }
                    @Override public int read(byte[] b, int off, int len) throws IOException {
                        active.set(false);  // the chooser closes while copying
                        return in.read(b, off, len);
                    }
                };
            }
        };
        fails(InterruptedIOException.class, () -> WindowsShareFiles.copy(root, List.of(abandon), active::get, WindowsShareFiles.MAX_BYTES),
                "An abandoned chooser stops the copy");
        check(entries(root) == 0, "An abandoned share leaves nothing");

        Source unopened = new Source("never.txt", null, bytes("x"));
        fails(InterruptedIOException.class, () -> WindowsShareFiles.copy(root, List.of(unopened), () -> false, 1 << 20),
                "An inactive chooser opens no stream");
        check(unopened.opened.get() == 0 && entries(root) == 0, "No provider read for an inactive chooser");

        List<Source> many = new ArrayList<>();
        for (int i = 0; i <= WindowsShareFiles.MAX_FILES; ++i) many.add(new Source("f" + i, null, bytes("x")));
        fails(IOException.class, () -> WindowsShareFiles.copy(root, many, () -> true, 1 << 20), "The stream count is bounded");
        check(many.get(0).opened.get() == 0 && entries(root) == 0, "An over-long share reads nothing");
    }

    private static void sweep(File root) throws Exception {
        WindowsShareFiles stale = WindowsShareFiles.copy(root, List.of(new Source("old.txt", null, bytes("old"))),
                () -> true, 1 << 20);
        WindowsShareFiles fresh = WindowsShareFiles.copy(root, List.of(new Source("new.txt", null, bytes("new"))),
                () -> true, 1 << 20);
        File unrelated = new File(root, "keep.txt");
        Files.write(unrelated.toPath(), bytes("unrelated"));
        long now = System.currentTimeMillis();
        check(stale.directory.setLastModified(now - 2 * WindowsShareFiles.STALE_MS)
                && unrelated.setLastModified(now - 2 * WindowsShareFiles.STALE_MS), "Fixture ages its files");
        WindowsShareFiles.sweep(root, now, WindowsShareFiles.STALE_MS);
        check(!stale.directory.exists(), "A crashed server's copies are removed by the next sweep");
        check(fresh.directory.exists() && fresh.files.get(0).exists(), "A current share is not swept");
        check(unrelated.exists(), "The sweep removes only share directories");
        check(fresh.delete() && unrelated.delete(), "Fixture cleanup");
        WindowsShareFiles.sweep(new File(root, "missing"), now, 0);
        checks++;
    }

    public static void main(String[] args) throws Exception {
        File root = Files.createTempDirectory("gesher-share-files-").toFile();
        try {
            names();
            copies(root);
            failures(root);
            sweep(root);
        } finally {
            File[] left = root.listFiles();
            if (left != null) for (File f : left) f.delete();
            root.delete();
        }
        System.out.println("WindowsShareFilesTest all passed: " + checks + " checks");
    }
}
