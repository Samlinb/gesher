/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.nio.file.*;
import java.nio.charset.StandardCharsets;
import java.util.*;
import java.io.*;
import com.gesher.net.ProxySetting;

/** Fixed public desktop settings, never arbitrary private files or paths. */
public final class DesktopControl {
    private DesktopControl() {}
    private static Path system() { return Path.of(Device.dataDir(), "system"); }
    private static boolean requestName(String name) {
        return name != null && name.matches("[0-9]{19}-(host-)?[0-9a-f]{32}\\.request");
    }
    private static void emit(StringBuilder out, String name, byte[] bytes) {
        out.append(name).append('\t').append(Base64.getEncoder().encodeToString(bytes)).append('\n');
    }
    static synchronized String publicState(String selector) throws IOException {
        if (selector.startsWith("@panel-claim:")) {
            String name = selector.substring("@panel-claim:".length());
            if (!requestName(name)) throw new IllegalArgumentException("Invalid panel request receipt");
            Files.deleteIfExists(system().resolve("control-panel-requests").resolve(name));
            return "claimed\n";
        }
        if (!selector.equals("@desktop")) throw new IllegalArgumentException("Unknown desktop state");
        StringBuilder out = new StringBuilder();
        for (String name : List.of("camera.properties", "pc-storage.properties", "app-windows.properties", "proxy.properties")) {
            Properties source = PrivateStateFile.read(system().resolve(name)), clean = new Properties();
            if (name.equals("pc-storage.properties") && source != null && !PortableContext.acceptsSettings(source))
                source = null;
            if (source != null) for (String key : source.stringPropertyNames()) {
                String value = source.getProperty(key);
                boolean allowed = switch (name) {
                    case "camera.properties" -> key.equals("image_picker_fallback") && Set.of("true", "false").contains(value);
                    case "pc-storage.properties" -> key.equals("pc_storage_enabled") && Set.of("true", "false").contains(value)
                        || key.equals("pc_drives") && value.matches("([A-Z](,[A-Z])*)?");
                    case "app-windows.properties" -> key.matches("separate\\.[A-Za-z_][A-Za-z0-9_.]*") && Set.of("true", "false").contains(value);
                    case "proxy.properties" -> (key.equals("proxy") || key.matches("proxy\\.[A-Za-z_][A-Za-z0-9_.]*")) && ProxySetting.parse(value) != null;
                    default -> false;
                };
                if (allowed) clean.setProperty(key, value);
            }
            ByteArrayOutputStream bytes = new ByteArrayOutputStream(); clean.store(bytes, "Gesher public desktop settings");
            String stable = bytes.toString(StandardCharsets.ISO_8859_1).lines()
                .filter(line -> !line.startsWith("#")).collect(java.util.stream.Collectors.joining("\n", "", "\n"));
            emit(out, name, stable.getBytes(StandardCharsets.ISO_8859_1));
        }
        Path queue = system().resolve("control-panel-requests");
        if (Files.isDirectory(queue, LinkOption.NOFOLLOW_LINKS)) {
            int count = 0;
            try (var entries = Files.newDirectoryStream(queue)) {
                for (Path path : entries) {
                    String name = path.getFileName().toString();
                    if (!requestName(name)) continue;
                    if (++count > ControlCenter.MAX_QUEUED || !Files.isRegularFile(path, LinkOption.NOFOLLOW_LINKS))
                        throw new IOException("Invalid public panel queue");
                    byte[] bytes;
                    try (var stream = Files.newInputStream(path, LinkOption.NOFOLLOW_LINKS)) { bytes = stream.readNBytes(1025); }
                    if (bytes.length > 1024) throw new IOException("Invalid public panel request");
                    String[] fields = new String(bytes, StandardCharsets.UTF_8).split("\n", -1);
                    if (fields.length < 2 || fields.length > 3 || !fields[0].matches("([A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+)?")
                            || !fields[1].matches("([0-9a-f]{32})?")) throw new IOException("Invalid public panel request");
                    emit(out, "request/" + name, bytes);
                }
            }
        }
        return out.toString();
    }
    public static synchronized int command(List<String> args) throws IOException {
        if (!ProtectedRuntime.enabled() || !SystemServer.isProtectedDevice())
            throw new SecurityException("Installed private device required");
        if (args.size() < 2 || args.size() > 3 || !Set.of("true", "false").contains(args.get(1)))
            throw new IllegalArgumentException("Invalid desktop setting");
        Properties values = new Properties(); String name;
        switch (args.get(0)) {
            case "camera":
                if (args.size() != 2) throw new IllegalArgumentException("Invalid camera setting");
                name = "camera.properties"; values.setProperty("image_picker_fallback", args.get(1)); break;
            case "storage":
                if (args.size() != 3 || !args.get(2).matches("([A-Z](,[A-Z])*)?|-" ))
                    throw new IllegalArgumentException("Invalid storage drives");
                name = "pc-storage.properties"; values.setProperty("pc_storage_enabled", args.get(1));
                values.setProperty("pc_drives", args.get(2).equals("-") ? "" : args.get(2)); break;
            default: throw new IllegalArgumentException("Unknown desktop setting");
        }
        if (name.equals("pc-storage.properties")) PortableContext.bindSettings(values);
        PrivateStateFile.write(system().resolve(name), values);
        return 0;
    }
}
