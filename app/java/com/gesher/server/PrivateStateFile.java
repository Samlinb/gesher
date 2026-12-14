/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.file.*;
import java.util.Properties;

/** Durable private control metadata; no delete-then-rename fallback. */
final class PrivateStateFile {
    private PrivateStateFile() {}
    static Properties read(Path path) throws IOException {
        if (!Files.exists(path, LinkOption.NOFOLLOW_LINKS)) return null;
        if (!Files.isRegularFile(path, LinkOption.NOFOLLOW_LINKS)) throw new IOException("Invalid private journal");
        byte[] bytes;
        try (var input = Files.newInputStream(path, LinkOption.NOFOLLOW_LINKS)) {
            bytes = input.readNBytes(1024 * 1024 + 1);
        }
        if (bytes.length > 1024 * 1024) throw new IOException("Private journal exceeds its limit");
        Properties values = new Properties();
        try { values.load(new ByteArrayInputStream(bytes)); }
        catch (IllegalArgumentException malformed) { throw new IOException("Malformed private journal", malformed); }
        return values;
    }
    static void write(Path path, Properties values) throws IOException {
        Files.createDirectories(path.getParent());
        ByteArrayOutputStream encoded = new ByteArrayOutputStream();
        values.store(encoded, "Gesher private control state");
        byte[] bytes = encoded.toByteArray();
        if (bytes.length > 1024 * 1024) throw new IOException("Private journal exceeds its limit");
        Path temporary = Files.createTempFile(path.getParent(), ".private-state-", ".tmp");
        try {
            try (FileChannel output = FileChannel.open(temporary, StandardOpenOption.WRITE,
                    LinkOption.NOFOLLOW_LINKS)) {
                ByteBuffer buffer = ByteBuffer.wrap(bytes);
                while (buffer.hasRemaining()) output.write(buffer);
                output.force(true);
            }
            Files.move(temporary, path, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        } finally { Files.deleteIfExists(temporary); }
    }
}
