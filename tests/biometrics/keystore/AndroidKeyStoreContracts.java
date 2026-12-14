package com.gesher.tests;

import android.app.ActivityThread;
import android.app.Application;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyProperties;
import com.gesher.app.AndroidKeyStore;
import java.io.*;
import java.nio.file.*;
import java.nio.channels.*;
import java.security.*;
import java.util.*;
import javax.crypto.*;

/** Production persistence contracts; native crypt is real DPAPI on Windows only. */
public final class AndroidKeyStoreContracts {
    static final String FILE = ".gesher-keystore";
    interface Action { void run() throws Exception; }
    static void check(boolean value, String why) { if (!value) throw new AssertionError(why); }
    static void rejects(Class<? extends Throwable> type, Action action) throws Exception {
        try { action.run(); } catch (Throwable failure) { if (type.isInstance(failure)) return; throw failure; }
        throw new AssertionError("Expected " + type.getName());
    }
    static KeyStore open() throws Exception { KeyStore s = KeyStore.getInstance("AndroidKeyStore"); s.load(null); return s; }
    static KeyGenParameterSpec spec(String alias, boolean auth) {
        return new KeyGenParameterSpec.Builder(alias, KeyProperties.PURPOSE_ENCRYPT | KeyProperties.PURPOSE_DECRYPT)
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM).setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setUserAuthenticationRequired(auth).build();
    }
    static Key generate(String alias) throws Exception {
        KeyGenerator g = KeyGenerator.getInstance("AES", "AndroidKeyStore"); g.init(spec(alias, false)); return g.generateKey();
    }
    static void archived(Path dir) throws Exception {
        try (DataOutputStream out = new DataOutputStream(Files.newOutputStream(dir.resolve(FILE)))) {
            out.writeInt(0x474b4131); out.writeInt(1); out.writeUTF("old-secret"); out.writeByte(1);
            out.writeLong(11); out.writeUTF("AES"); out.writeByte(2); out.writeInt(0); out.writeInt(0);
        }
    }
    static void await(Path marker) throws Exception {
        long deadline = System.nanoTime() + 8_000_000_000L;
        while (!Files.exists(marker)) { if (System.nanoTime() > deadline) throw new AssertionError("Barrier timeout"); Thread.sleep(10); }
    }
    static void usable(KeyStore store) throws Exception {
        Key key = store.getKey("modern", null);
        check(key != null && key.getEncoded() == null, "Opaque key survives reload");
        Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding"); cipher.init(Cipher.ENCRYPT_MODE, key);
        check(cipher.doFinal(new byte[]{1,2,3}).length == 19, "Real authorized operation succeeds");
    }
    public static void main(String[] args) throws Exception {
        Path dir = Path.of(args[1]); Path runtime = Path.of(args[2]);
        System.setProperty("java.boot.class.path", runtime.resolve("gesher-app.jar").toString());
        Security.insertProviderAt(new AndroidKeyStore.CryptoOperations(), 1);
        Security.addProvider(new AndroidKeyStore());
        String phase = args[0];
        if (!phase.equals("race-second")) ActivityThread.application = new Application(dir.toFile());
        Path file = dir.resolve(FILE);
        switch (phase) {
            case "seed" -> {
                try (DataOutputStream out = new DataOutputStream(Files.newOutputStream(file))) {
                    out.writeInt(0x474b5331); out.writeInt(1); out.writeUTF("unknown-auth"); out.writeByte(1);
                    out.writeLong(1); out.writeUTF("AES"); out.writeInt(16); out.write(new byte[16]); out.writeInt(0);
                }
                Files.copy(file, dir.resolve("original.gks1"));
            }
            case "reject-unarchived" -> {
                check(!open().containsAlias("unknown-auth"), "Unknown authorization cannot become a usable key");
                try (var files = Files.list(dir)) {
                    Path kept = files.filter(p -> p.getFileName().toString().contains(".unreadable-")).findFirst().orElseThrow();
                    check(Arrays.equals(Files.readAllBytes(kept), Files.readAllBytes(dir.resolve("original.gks1"))), "Unknown bytes retained exactly");
                }
            }
            case "seed-scrubbed-fixture" -> archived(dir);
            case "missing-native" -> {
                byte[] before = Files.readAllBytes(file);
                System.setProperty("java.boot.class.path", runtime.resolve("missing/gesher-app.jar").toString());
                rejects(ProviderException.class, () -> open().containsAlias("old-secret"));
                check(Arrays.equals(before, Files.readAllBytes(file)), "No plaintext fallback when crypto is missing");
            }
            case "failed-persistence" -> {
                KeyStore store = open(); check(store.containsAlias("old-secret"), "Archived metadata retained");
                byte[] original = Files.readAllBytes(file);
                check(new DataInputStream(new ByteArrayInputStream(original)).readInt() == 0x474b5031, "First read seals GKA1");
                byte[] corrupt = Arrays.copyOf(original, 8); Files.write(file, corrupt);
                rejects(ProviderException.class, () -> store.containsAlias("old-secret"));
                check(Arrays.equals(corrupt, Files.readAllBytes(file)), "Authentication failure does not rewrite bytes");
                Files.write(file, original);
            }
            case "migrate", "reload" -> {
                KeyStore store = open(); check(store.containsAlias("old-secret"), "Archived alias retained");
                rejects(UnrecoverableKeyException.class, () -> store.getKey("old-secret", null));
                if (phase.equals("migrate")) {
                    KeyGenerator g = KeyGenerator.getInstance("AES", "AndroidKeyStore");
                    rejects(InvalidAlgorithmParameterException.class, () -> g.init(spec("rejected", true)));
                    Key key = generate("modern"); check(key.getEncoded() == null, "No raw encoding exposed");
                }
                usable(store);
            }
            case "recursive" -> {
                // Public imports canonicalize before entering Store. The process lock
                // itself remains exercised by the separate true writer processes.
                generate("another"); check(open().containsAlias("another"), "Further mutation retained");
            }
            case "tamper" -> {
                byte[] original = Files.readAllBytes(file);
                for (byte[] damaged : new byte[][] {Arrays.copyOf(original, 8), original.clone()}) {
                    damaged[damaged.length - 1] ^= 1; Files.write(file, damaged);
                    rejects(ProviderException.class, () -> open().containsAlias("modern"));
                    check(Arrays.equals(damaged, Files.readAllBytes(file)), "Tampering preserved without usable keys");
                }
                Files.write(file, original); usable(open());
            }
            case "race-seed" -> generate("remove-target");
            case "race-first" -> {
                try (FileChannel channel = FileChannel.open(dir.resolve(FILE + ".lock"), StandardOpenOption.WRITE);
                     FileLock lock = channel.lock()) {
                    Files.createFile(dir.resolve("first-in-write")); await(dir.resolve("release-first"));
                }
                generate("first");
            }
            case "race-second" -> {
                generate("pending"); ActivityThread.application = new Application(dir.toFile());
                await(dir.resolve("first-in-write")); Files.createFile(dir.resolve("second-attempt"));
                KeyStore store = open(); generate("second"); store.deleteEntry("remove-target"); Files.createFile(dir.resolve("second-finished"));
            }
            case "race-check" -> {
                KeyStore store = open();
                for (String alias : new String[]{"first", "second", "pending"}) check(store.getKey(alias, null) != null, "Lost concurrent key " + alias);
                check(!store.containsAlias("remove-target"), "Lost deletion");
            }
            case "read-lock-holder" -> {
                try (FileChannel channel = FileChannel.open(dir.resolve(FILE + ".lock"), StandardOpenOption.WRITE);
                     FileLock lock = channel.lock()) {
                    Files.createFile(dir.resolve("read-lock-held")); await(dir.resolve("read-release"));
                }
            }
            case "read-fresh", "read-cached" -> {
                KeyStore store = open();
                if (phase.equals("read-cached")) check(store.containsAlias("first"), "Prime the actual production read cache");
                Files.createFile(dir.resolve("read-ready")); await(dir.resolve("read-go"));
                Files.createFile(dir.resolve("read-attempt"));
                for (String alias : new String[]{"first", "second", "pending"}) {
                    check(store.getKey(alias, null) != null, "Actual reader lost published key " + alias);
                }
                check(!store.containsAlias("remove-target"), "Reader lost published deletion");
                Files.createFile(dir.resolve("read-finished"));
            }
            default -> throw new IllegalArgumentException(phase);
        }
        System.out.println("PASS AndroidKeyStore " + phase);
    }
}
