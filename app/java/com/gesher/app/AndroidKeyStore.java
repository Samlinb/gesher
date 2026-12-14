package com.gesher.app;

import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyPermanentlyInvalidatedException;
import android.security.keystore.KeyProperties;
import android.security.keystore.KeyProtection;

import com.gesher.app.AndroidKeyStoreSecretKeys.Authorization;
import com.gesher.app.AndroidKeyStoreSecretKeys.StoredKey;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.math.BigInteger;
import java.nio.channels.FileLock;
import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.security.InvalidAlgorithmParameterException;
import java.security.InvalidKeyException;
import java.security.InvalidParameterException;
import java.security.Key;
import java.security.KeyFactory;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.KeyPairGeneratorSpi;
import java.security.KeyStore;
import java.security.KeyStoreException;
import java.security.KeyStoreSpi;
import java.security.NoSuchAlgorithmException;
import java.security.PrivateKey;
import java.security.Provider;
import java.security.SecureRandom;
import java.security.Security;
import java.security.Signature;
import java.security.cert.Certificate;
import java.security.cert.CertificateException;
import java.security.cert.CertificateFactory;
import java.security.spec.AlgorithmParameterSpec;
import java.security.spec.ECGenParameterSpec;
import java.security.spec.PKCS8EncodedKeySpec;
import java.security.spec.RSAKeyGenParameterSpec;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.nio.channels.FileChannel;
import java.nio.channels.OverlappingFileLockException;
import java.nio.file.LinkOption;
import java.nio.file.StandardOpenOption;
import java.nio.file.FileSystemException;
import java.nio.file.AccessDeniedException;
import java.util.Calendar;
import java.util.Collections;
import java.util.Date;
import java.util.Enumeration;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import java.util.function.Predicate;
import java.util.TimeZone;
import javax.crypto.KeyGeneratorSpi;
import javax.crypto.SecretKey;
import javax.crypto.spec.SecretKeySpec;
import javax.security.auth.x500.X500Principal;

/**
 * The "AndroidKeyStore" JCA provider, in the app's own process.
 *
 * <p>On a device the zygote installs android.security.keystore2.AndroidKeyStoreProvider
 * (ZygoteInit.warmUpJcaProviders), whose keys live in the keystore2 service and KeyMint,
 * and are used through the provider's own Cipher, Signature and Mac. Gesher has no zygote
 * and no keystore2 service, so KeyStore.getInstance("AndroidKeyStore") failed with
 * "AndroidKeyStore not found" (ForgeRock's SecretKeyEncryptor, androidx.security, Tink).
 *
 * <p>This provider keeps the same API over software keys: KeyStore "AndroidKeyStore",
 * KeyGenerator AES and HmacSHA*, KeyPairGenerator RSA and EC (with a self-signed
 * certificate) and KeyFactory RSA and EC, initialized with a KeyGenParameterSpec (or
 * the older KeyPairGeneratorSpec) or imported with KeyProtection. Apps get opaque key
 * handles: no encoding and no key material. Each Cipher, Mac, Signature and
 * KeyAgreement initialization checks the key's stored authorization (purpose, digest,
 * block mode, padding, validity), then runs the operation in a platform provider; a
 * finished operation uses a key with a usage count once, and the last use deletes it.
 * Keys requiring user authentication are refused as on a device without a secure lock
 * screen or an enrolled biometric, which is what Gesher reports.
 *
 * <p>Stored keys with unknown historical authorizations are archived by the trusted
 * host before application startup. Their aliases and public certificates survive,
 * but their key bytes cannot be used by this provider. Explicit authorizations,
 * opaque handles, purpose/digest/mode/padding/validity checks and usage counts
 * survive migration and restart.
 *
 * <p>Stores are sealed with Windows user-scoped DPAPI under the runtime's Windows
 * identity. This is software at-rest protection, not a hardware or authentication
 * binding or an OS boundary against code running as that same Windows identity.
 * Before Application exists, keys remain in memory and are written once it does.
 */
public final class AndroidKeyStore extends Provider {
    static final String NAME = "AndroidKeyStore";
    static final String FILE = ".gesher-keystore";

    public AndroidKeyStore() {
        super(NAME, 1.0, "Gesher's AndroidKeyStore: software keys in the app's data directory");
        put("KeyStore." + NAME, Spi.class.getName());
        put("KeyGenerator.AES", Aes.class.getName());
        put("KeyGenerator.HmacSHA1", HmacSha1.class.getName());
        put("KeyGenerator.HmacSHA224", HmacSha224.class.getName());
        put("KeyGenerator.HmacSHA256", HmacSha256.class.getName());
        put("KeyGenerator.HmacSHA384", HmacSha384.class.getName());
        put("KeyGenerator.HmacSHA512", HmacSha512.class.getName());
        put("KeyPairGenerator.RSA", Rsa.class.getName());
        put("KeyPairGenerator.EC", Ec.class.getName());
        AndroidKeyStoreSecretKeys.registerFactories(this);
        AndroidKeyStorePrivateKeys.registerFactories(this);
    }

    /** Handles opaque keys ahead of providers which probe their key encoding. */
    public static final class CryptoOperations extends Provider {
        public CryptoOperations() {
            super("AndroidKeyStoreBCWorkaround", 1.0, "Gesher's AndroidKeyStore operations");
            AndroidKeyStoreSecretKeys.registerOperations(this);
            AndroidKeyStorePrivateKeys.registerOperations(this);
        }
    }

    /**
     * Match Android's provider order. Conscrypt filters symmetric keys by format.
     * Bouncy Castle can attempt to read an opaque key before our SPI if it comes
     * first. Libcore would then report its failure instead of our checked rejection.
     * Keep the providers configured by class name so boot can still load them lazily.
     */
    static void configure(List<String> configured) {
        boolean writeProperties = configured == null;
        if (writeProperties) {
            configured = new ArrayList<>();
            for (int i = 1; ; i++) {
                String provider = Security.getProperty("security.provider." + i);
                if (provider == null || provider.isBlank()) break;
                configured.add(provider);
            }
        }
        String operations = CryptoOperations.class.getName();
        if (!configured.contains(operations)) {
            int index = configured.size();
            for (int i = 0; i < configured.size(); i++) {
                String name = configured.get(i).trim().split("\\s+", 2)[0];
                if ("com.android.org.bouncycastle.jce.provider.BouncyCastleProvider".equals(name)) {
                    index = i;
                    break;
                }
            }
            configured.add(index, operations);
        }
        String className = AndroidKeyStore.class.getName();
        if (!configured.contains(className)) configured.add(className);
        if (writeProperties) {
            for (int i = 0; i < configured.size(); i++) {
                Security.setProperty("security.provider." + (i + 1), configured.get(i));
            }
        }
    }

    // --- the keys --------------------------------------------------------

    private static final int SECRET = 1;
    private static final int PRIVATE = 2;
    private static final int TRUSTED = 3;
    private static final int LEGACY_MAGIC = 0x474b5331;  // "GKS1"
    private static final int AUTH_MAGIC = 0x474b5332;  // "GKS2", optional symmetric authorization
    private static final int REVISION_MAGIC = 0x474b5333;  // "GKS3", persistent revision
    private static final int MAGIC = 0x474b5334;  // "GKS4", revision and every key's authorization
    /**
     * "GKS5": GKS4 with each authorization's remaining usage count. Written only while a key
     * has a usage count, so a store without one stays readable by versions that know GKS4.
     */
    private static final int USES_MAGIC = 0x474b5335;

    private static final int SEALED_MAGIC = 0x474b5031; // GKP1: DPAPI envelope
    private static final int ARCHIVE_METADATA = 0x474b4131; // GKA1: host-sanitized metadata
    private static final int ARCHIVED_MAGIC = 0x474b5336; // GKS6: archived flags + usage counts
    private static final int MAX_STORE_BYTES = 16 * 1024 * 1024;
    private static final class ProtectionFailure extends java.security.ProviderException {
        ProtectionFailure(String message, Throwable cause) { super(message, cause); }
    }

    private static boolean cryptoLoaded;
    private static synchronized void loadCrypto() throws IOException {
        if (cryptoLoaded) return;
        String boot = System.getProperty("java.boot.class.path", "");
        for (String entry : boot.split(java.util.regex.Pattern.quote(File.pathSeparator))) {
            if (entry.replace('\\', '/').endsWith("/gesher-app.jar")) {
                try {
                    System.load(new File(new File(entry).getParentFile(),
                            "libgesher_account_crypto.so").getAbsolutePath());
                    cryptoLoaded = true;
                    return;
                } catch (LinkageError failure) {
                    throw new IOException("Windows key storage is unavailable", failure);
                }
            }
        }
        throw new IOException("Cannot locate Windows key storage");
    }

    private static native byte[] nativeCrypt(byte[] bytes, boolean protect);

    private static final class WipingOutput extends ByteArrayOutputStream {
        void wipe() { Arrays.fill(buf, (byte) 0); reset(); }
    }

    private static byte[] crypt(byte[] bytes, boolean protect) throws IOException {
        try { loadCrypto(); } catch (IOException failure) { throw new ProtectionFailure("Windows key storage is unavailable", failure); }
        try {
            byte[] result = nativeCrypt(bytes, protect);
            if (result == null || result.length == 0 || result.length > MAX_STORE_BYTES - (protect ? 4 : 0)) {
                throw new ProtectionFailure("Invalid Windows key storage payload", null);
            }
            return result;
        } catch (LinkageError | SecurityException failure) {
            throw new ProtectionFailure("Windows key storage protection failed", failure);
        }
    }

    /** One alias: a secret key, a private key and its chain, or a trusted certificate. */
    static final class Entry {
        final int kind;
        final Key key;               // SECRET, PRIVATE
        final Certificate[] chain;   // PRIVATE: the key's chain; TRUSTED: the certificate
        final Date created;
        final Authorization authorization;
        boolean archivedLegacy;
        /**
         * A stored key this provider cannot use (a private key other than RSA or EC, or a
         * legacy secret key other than AES or HMAC, accepted by older versions): kept byte
         * for byte in the file and hidden from apps.
         */
        final byte[] preserved;
        final String preservedAlgorithm;

        Entry(int kind, Key key, Certificate[] chain, Date created) {
            this(kind, key, chain, created, null);
        }

        private Entry(int kind, Certificate[] chain, Date created, String algorithm, byte[] encoded) {
            this.kind = kind;
            this.key = null;
            this.chain = chain;
            this.created = created;
            this.authorization = null;
            this.preserved = encoded;
            this.preservedAlgorithm = algorithm;
        }

        static Entry preserved(int kind, Certificate[] chain, Date created, String algorithm,
                byte[] encoded) {
            return new Entry(kind, chain, created, algorithm, encoded);
        }

        static Entry archived(int kind, Certificate[] chain, Date created, String algorithm) {
            Entry entry = new Entry(kind, chain, created, algorithm, new byte[0]);
            entry.archivedLegacy = true;
            return entry;
        }

        boolean hidden() { return preserved != null && !archivedLegacy; }

        Entry(int kind, Key key, Certificate[] chain, Date created, Authorization authorization) {
            this.kind = kind;
            this.key = key;
            this.chain = chain;
            this.created = created;
            this.authorization = authorization;
            this.preserved = null;
            this.preservedAlgorithm = null;
        }

        Entry withAuthorization(Authorization next) {
            return new Entry(kind, key, chain, created, next);
        }

        Key appKey(String alias) {
            if (authorization == null) return null;  // a trusted certificate
            if (kind == PRIVATE) {
                return AndroidKeyStorePrivateKeys.handle(alias, authorization.id, chain[0].getPublicKey());
            }
            return new StoredKey(alias, authorization.id, key.getAlgorithm());
        }
    }

    /** Every process of an app shares the same atomically published key snapshot. */
    static final class Store {
        /**
         * {@code modified} and {@code size}: the file's attributes when it was read, so an
         * unchanged store is not opened again. {@code current}: written in format GKS4 or GKS5.
         */
        private record Snapshot(UUID revision, Map<String, Entry> entries, long modified, long size,
                boolean current) { }

        /** The store could not be parsed: its contents are not a key store this code can read. */
        private static final class UnreadableStore extends IOException {
            UnreadableStore(String message, Throwable cause) { super(message, cause); }
        }

        private static final long LOCK_WAIT_NANOS = TimeUnit.SECONDS.toNanos(10);
        private static boolean sLockHeld;
        private record StoreLock(FileChannel channel, FileLock fileLock) implements AutoCloseable {
            @Override public void close() throws IOException {
                try {
                    try { fileLock.close(); }
                    finally { channel.close(); }
                } finally {
                    sLockHeld = false;
                }
            }
        }

        private static StoreLock lock(Path file) throws IOException {
            // POSIX may release all this process's locks for an inode when a
            // second descriptor closes. Never open one during a callback from write().
            if (sLockHeld) throw new IOException("Recursive AndroidKeyStore update");
            long start = System.nanoTime();
            FileChannel channel;
            while (true) {
                try {
                    channel = FileChannel.open(file.resolveSibling(FILE + ".lock"),
                            StandardOpenOption.CREATE, StandardOpenOption.WRITE,
                            LinkOption.NOFOLLOW_LINKS);
                    break;
                } catch (FileSystemException busy) {
                    // During host archiving, Windows may deny opening the lock file
                    // until the host closes its exclusive handle.
                    if (!(busy instanceof AccessDeniedException)
                            && !"Device or resource busy".equals(busy.getReason())
                            && !"Resource temporarily unavailable".equals(busy.getReason())) throw busy;
                    waitForLock(start);
                }
            }
            try {
                for (;;) {
                    try {
                        FileLock fileLock = channel.tryLock();
                        if (fileLock != null) {
                            StoreLock lock = new StoreLock(channel, fileLock);
                            sLockHeld = true;
                            return lock;
                        }
                    } catch (OverlappingFileLockException busy) {
                        // A lock in the same JVM is reported as an exception.
                    }
                    waitForLock(start);
                }
            } catch (IOException | RuntimeException failure) {
                try { channel.close(); }
                catch (IOException closeFailure) { failure.addSuppressed(closeFailure); }
                throw failure;
            }
        }

        private static void waitForLock(long start) throws IOException {
            if (System.nanoTime() - start >= LOCK_WAIT_NANOS) {
                throw new IOException("Timed out waiting for AndroidKeyStore");
            }
            try {
                Thread.sleep(10);
            } catch (InterruptedException interrupted) {
                Thread.currentThread().interrupt();
                throw new IOException("Interrupted while waiting for AndroidKeyStore", interrupted);
            }
        }

        private static Snapshot sSnapshot = empty();
        private static File sFile;

        private static Snapshot empty() {
            return new Snapshot(null, new LinkedHashMap<>(), -1, -1, true);
        }

        /** Test seam: the data directory's store once "the Application exists". */
        private static File sAttachedForTesting;

        private static File file() {
            if (sAttachedForTesting != null) return sAttachedForTesting;
            android.app.Application app = android.app.ActivityThread.currentApplication();
            return app == null ? null : new File(app.getDataDir().getAbsoluteFile(), FILE);
        }

        private static void sync() throws KeyStoreException {
            if (sFile == null) {
                File file = file();
                if (file == null) return;
                if (sSnapshot.entries().isEmpty()) {
                    sSnapshot = load(file, null);
                } else {
                    Map<String, Entry> early = sSnapshot.entries();
                    sSnapshot = update(file, entries -> {
                        for (Map.Entry<String, Entry> item : early.entrySet()) {
                            // A key made before the Application existed may take the alias
                            // of a hidden entry: keep the hidden entry's bytes first.
                            preserveAsideIfHidden(file, item.getKey(), entries.get(item.getKey()));
                            entries.put(item.getKey(), item.getValue());
                        }
                        return true;
                    });
                }
                sFile = file;
            } else {
                sSnapshot = load(sFile, sSnapshot);
            }
        }

        /**
         * The current snapshot. KeyStoreSpi reads never throw: if the file cannot be read
         * (I/O failure), the last snapshot this process read stays in use.
         */
        private static Snapshot snapshot() {
            try {
                sync();
            } catch (KeyStoreException failure) {
                android.util.Log.w("AndroidKeyStore", "Cannot read the key store; using the last snapshot",
                        failure);
            }
            return sSnapshot;
        }

        /**
         * Reads the store. A store in an older format is rewritten as GKS4 under the lock, so
         * it is parsed once instead of on every query. An unreadable store is moved aside.
         */
        private static Snapshot load(File file, Snapshot cached) throws KeyStoreException {
            Snapshot read;
            boolean recoverLegacy;
            // Windows' classic atomic replacement cannot replace an open target.
            // Readers must share the writers' lock, including the metadata/cache
            // path. Release it before update() can acquire it for migration.
            try (StoreLock ignored = lock(file.toPath())) {
                read = read(file, cached);
                recoverLegacy = read.revision() == null && read.entries().isEmpty() && !file.exists()
                        && new File(file.getAbsoluteFile().getParentFile(), FILE + ".tmp").exists();
            } catch (UnreadableStore unreadable) {
                return update(file, entries -> false);  // quarantines it under the lock
            } catch (IOException failure) {
                throw new KeyStoreException("Cannot read AndroidKeyStore", failure);
            }
            if (recoverLegacy) {
                // No store, but format GKS1's temporary: its writer died between deleting the
                // store and renaming the new version in. The sweep under the lock adopts it.
                return update(file, entries -> false);
            }
            if (read.current()) return read;
            try {
                return update(file, entries -> true);
            } catch (KeyStoreException failure) {
                // Never expose a newly loaded plaintext snapshot as if protected
                // persistence had succeeded. A later access retries migration.
                throw failure;
            }
        }

        /** Test seam: use {@code file} as the store, as an app's data directory provides. */
        static synchronized void useFileForTesting(File file) {
            sFile = file;
            sAttachedForTesting = null;
            sSnapshot = empty();
        }

        /**
         * Test seam: keys stay in memory, as before the app's Application exists, until
         * {@link #attachForTesting} names its data directory's store.
         */
        static synchronized void startInMemoryForTesting() {
            sFile = null;
            sAttachedForTesting = null;
            sSnapshot = empty();
        }

        static synchronized void attachForTesting(File file) {
            sAttachedForTesting = file;
        }

        static synchronized Entry get(String alias) {
            Entry entry = snapshot().entries().get(alias);
            return entry == null || entry.hidden() ? null : entry;
        }

        static synchronized List<String> aliases() {
            List<String> aliases = new ArrayList<>();
            for (Map.Entry<String, Entry> item : snapshot().entries().entrySet()) {
                if (!item.getValue().hidden()) aliases.add(item.getKey());
            }
            return aliases;
        }

        static synchronized void put(String alias, Entry entry) throws KeyStoreException {
            java.util.Arrays.fill(encode(entry)[0], (byte) 0);
            if (sFile == null) sync();
            if (sFile == null) {
                sSnapshot.entries().put(alias, entry);
                return;
            }
            File file = sFile;
            sSnapshot = update(file, entries -> {
                preserveAsideIfHidden(file, alias, entries.get(alias));
                entries.put(alias, entry);
                return true;
            });
        }

        /**
         * One completed use of a key with a usage count, as keystore2 records it after a
         * successful finish: the count goes down by one, and the last use deletes the key.
         * Other processes of the app share the count (the update holds the store lock).
         *
         * @throws KeyPermanentlyInvalidatedException when the key no longer exists (deleted,
         *     replaced, or its last use was taken by another operation)
         */
        static synchronized void consume(String alias, UUID id) throws KeyStoreException,
                KeyPermanentlyInvalidatedException {
            if (sFile == null) sync();
            boolean[] found = {false};
            Predicate<Map<String, Entry>> change = entries -> {
                Entry entry = entries.get(alias);
                if (entry == null || entry.hidden() || entry.authorization == null
                        || !entry.authorization.id.equals(id)) {
                    return false;
                }
                found[0] = true;
                if (!entry.authorization.limited()) return false;
                if (entry.authorization.uses <= 1) {
                    entries.remove(alias);
                } else {
                    entries.put(alias, entry.withAuthorization(entry.authorization.usedOnce()));
                }
                return true;
            };
            if (sFile == null) {
                change.test(sSnapshot.entries());
            } else {
                sSnapshot = update(sFile, change);
            }
            if (!found[0]) throw new KeyPermanentlyInvalidatedException();
        }

        static synchronized void remove(String alias) throws KeyStoreException {
            if (sFile == null) sync();
            if (sFile == null) {
                sSnapshot.entries().remove(alias);
                return;
            }
            File file = sFile;
            sSnapshot = update(file, entries -> {
                preserveAsideIfHidden(file, alias, entries.get(alias));
                return entries.remove(alias) != null;
            });
        }

        /**
         * Called with the lock held, before a hidden entry (a key this provider cannot use)
         * is replaced or removed: its bytes go to a side store of their own, so key material
         * is never deleted by an app that cannot see it.
         */
        private static void preserveAsideIfHidden(File file, String alias, Entry entry) {
            if (entry == null || !entry.hidden()) return;
            File side = new File(file.getAbsoluteFile().getParentFile(), FILE + ".preserved-"
                    + System.currentTimeMillis() + "-" + UUID.randomUUID());
            Map<String, Entry> kept = new LinkedHashMap<>();
            kept.put(alias, entry);
            try {
                write(side, new Snapshot(UUID.randomUUID(), kept, -1, -1, true));
            } catch (IOException | KeyStoreException failure) {
                throw new java.io.UncheckedIOException(new IOException("Cannot keep hidden entry " + alias, failure));
            }
            android.util.Log.w("AndroidKeyStore", "Moved hidden entry " + alias + " to " + side
                    + " before replacing it");
        }

        private static Snapshot update(File file, Predicate<Map<String, Entry>> change)
                throws KeyStoreException {
            try (StoreLock ignored = lock(file.toPath())) {
                // No writer is publishing while this process holds the lock: a temporary
                // file left here is from a writer that died before publishing it.
                sweepAbandonedTemporaries(file);
                // Reload while holding the process-shared lock. The other writer may
                // have changed entries since this process last read the store.
                Snapshot current;
                try {
                    current = read(file, null);
                } catch (UnreadableStore unreadable) {
                    quarantine(file, unreadable);
                    current = empty();
                }
                boolean changed = change.test(current.entries());
                if (!changed && current.current()) return current;
                Snapshot next = new Snapshot(UUID.randomUUID(), current.entries(), -1, -1, true);
                if (!changed && next.entries().isEmpty() && !file.exists()) return next;
                write(file, next);
                return withAttributes(file, next);
            } catch (IOException failure) {
                throw new KeyStoreException("Cannot update AndroidKeyStore", failure);
            } catch (java.io.UncheckedIOException failure) {
                throw new KeyStoreException("Cannot update AndroidKeyStore", failure.getCause());
            }
        }

        private static Snapshot withAttributes(File file, Snapshot snapshot) throws IOException {
            BasicFileAttributes attributes = Files.readAttributes(file.toPath(), BasicFileAttributes.class);
            return new Snapshot(snapshot.revision(), snapshot.entries(),
                    attributes.lastModifiedTime().to(TimeUnit.NANOSECONDS), attributes.size(), true);
        }

        /**
         * Called with the lock held. Keeps the unreadable bytes (key material is never
         * deleted) under a new name, and lets the app continue with an empty store.
         */
        private static void quarantine(File file, IOException reason) throws IOException {
            Path target = file.toPath().resolveSibling(FILE + ".unreadable-" + System.currentTimeMillis()
                    + "-" + UUID.randomUUID());
            Files.move(file.toPath(), target, StandardCopyOption.ATOMIC_MOVE);
            android.util.Log.e("AndroidKeyStore", "Unreadable key store moved to " + target
                    + "; continuing with an empty key store", reason);
        }

        /**
         * Called with the lock held. This code's temporaries are only ever renamed over the
         * store, so one left behind is removed. Format GKS1's writer deleted the store before
         * renaming its temporary: a store missing next to that temporary means the
         * temporary is the newest version, which is adopted; otherwise it is kept under an
         * abandoned name. Its bytes are never deleted.
         */
        private static void sweepAbandonedTemporaries(File file) {
            File legacy = new File(file.getAbsoluteFile().getParentFile(), FILE + ".tmp");
            if (legacy.exists()) {
                try {
                    if (!file.exists()) {
                        Files.move(legacy.toPath(), file.toPath(), StandardCopyOption.ATOMIC_MOVE);
                        android.util.Log.w("AndroidKeyStore", "Adopted " + legacy
                                + ", left by a format GKS1 writer before it renamed it");
                    } else {
                        Path kept = legacy.toPath().resolveSibling(FILE + ".abandoned-"
                                + System.currentTimeMillis() + "-" + UUID.randomUUID());
                        Files.move(legacy.toPath(), kept, StandardCopyOption.ATOMIC_MOVE);
                        android.util.Log.w("AndroidKeyStore", "Kept " + legacy + " as " + kept);
                    }
                } catch (IOException failure) {
                    android.util.Log.w("AndroidKeyStore", "Cannot move " + legacy, failure);
                }
            }
            File[] abandoned = file.getAbsoluteFile().getParentFile().listFiles(
                    (dir, name) -> name.startsWith(FILE + "-") && name.endsWith(".tmp"));
            if (abandoned == null) return;
            for (File temporary : abandoned) {
                try {
                    Files.deleteIfExists(temporary.toPath());
                } catch (IOException failure) {
                    android.util.Log.w("AndroidKeyStore", "Cannot remove " + temporary, failure);
                }
            }
        }

        /**
         * @throws UnreadableStore when the bytes are not a key store this code can parse;
         *     other IOExceptions are I/O failures and leave the file alone.
         */
        private static Snapshot read(File f, Snapshot cached) throws IOException {
            BasicFileAttributes attributes;
            byte[] bytes;
            try {
                attributes = Files.readAttributes(f.toPath(), BasicFileAttributes.class, java.nio.file.LinkOption.NOFOLLOW_LINKS);
                long modified = attributes.lastModifiedTime().to(TimeUnit.NANOSECONDS);
                // An unchanged file is not opened: publication replaces the whole file.
                if (cached != null && cached.revision() != null && cached.modified() == modified
                        && cached.size() == attributes.size()) {
                    return cached;
                }
                if (!attributes.isRegularFile() || attributes.size() > MAX_STORE_BYTES) throw new IOException("Invalid key store size");
                try (InputStream source = Files.newInputStream(f.toPath(), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                    bytes = source.readNBytes(MAX_STORE_BYTES + 1);
                }
                if (bytes.length > MAX_STORE_BYTES) throw new IOException("AndroidKeyStore is full");
            } catch (NoSuchFileException absent) {
                return empty();
            }
            long modified = attributes.lastModifiedTime().to(TimeUnit.NANOSECONDS);
            byte[] plaintext = bytes;
            boolean sealed = bytes.length >= 4 && new DataInputStream(new ByteArrayInputStream(bytes)).readInt() == SEALED_MAGIC;
            try {
                if (sealed) plaintext = crypt(java.util.Arrays.copyOfRange(bytes, 4, bytes.length), false);
                Snapshot parsed = parse(plaintext, cached, modified, bytes.length);
                return new Snapshot(parsed.revision(), parsed.entries(), modified, bytes.length, sealed && parsed.current());
            } catch (ProtectionFailure failure) {
                throw failure;
            } catch (IOException | java.security.GeneralSecurityException | RuntimeException failure) {
                // The bytes are in memory: every failure from here on is in their content.
                throw new UnreadableStore("Cannot parse AndroidKeyStore", failure);
            } finally {
                java.util.Arrays.fill(bytes, (byte) 0);
                if (plaintext != bytes) java.util.Arrays.fill(plaintext, (byte) 0);
            }
        }

        private static Snapshot parse(byte[] bytes, Snapshot cached, long modified, long size)
                throws IOException, java.security.GeneralSecurityException {
            DataInputStream in = new DataInputStream(new ByteArrayInputStream(bytes));
            int magic = in.readInt();
            if (magic == ARCHIVE_METADATA) return parseArchived(in, modified, size);
            if (magic != ARCHIVED_MAGIC && magic != USES_MAGIC && magic != MAGIC && magic != REVISION_MAGIC && magic != AUTH_MAGIC
                    && magic != LEGACY_MAGIC) {
                throw new IOException("not a Gesher key store");
            }
            boolean current = magic == MAGIC || magic == USES_MAGIC || magic == ARCHIVED_MAGIC;
            UUID revision = current || magic == REVISION_MAGIC
                    ? new UUID(in.readLong(), in.readLong()) : null;
            if (cached != null && revision != null && revision.equals(cached.revision())) {
                return new Snapshot(cached.revision(), cached.entries(), modified, size, cached.current());
            }
            int n = in.readInt();
            if (n < 0 || n > in.available()) throw new IOException("Invalid AndroidKeyStore entry count");
            Map<String, Entry> out = new LinkedHashMap<>();
            CertificateFactory x509 = null;
            for (int i = 0; i < n; i++) {
                String alias = in.readUTF();
                int kind = in.readByte();
                Date created = new Date(in.readLong());
                String algorithm = in.readUTF();
                boolean archived = magic == ARCHIVED_MAGIC && in.readBoolean();
                byte[] encoded = bytes(in);
                int count = in.readInt();
                if (count < 0 || count > in.available() / Integer.BYTES) {
                    throw new IOException("Invalid AndroidKeyStore certificate count");
                }
                Certificate[] chain = new Certificate[count];
                for (int c = 0; c < chain.length; c++) {
                    if (x509 == null) x509 = CertificateFactory.getInstance("X.509");
                    chain[c] = x509.generateCertificate(new ByteArrayInputStream(bytes(in)));
                }
                if (archived) {
                    if (kind == TRUSTED || encoded.length != 0 || in.readBoolean()) throw new IOException("Invalid archived key");
                    out.put(alias, Entry.archived(kind, chain, created, algorithm));
                    continue;
                }
                if (kind == PRIVATE && !KeyProperties.KEY_ALGORITHM_RSA.equalsIgnoreCase(algorithm)
                        && !KeyProperties.KEY_ALGORITHM_EC.equalsIgnoreCase(algorithm)) {
                    // Older versions accepted any private key. Keep it unchanged in the file and
                    // hide it, rather than losing every other key with it.
                    if (magic != LEGACY_MAGIC && in.readBoolean()) {
                        throw new IOException("Invalid AndroidKeyStore authorization");
                    }
                    android.util.Log.w("AndroidKeyStore", "Hiding unsupported " + algorithm
                            + " private key entry " + alias + "; its bytes stay in the store");
                    out.put(alias, Entry.preserved(PRIVATE, chain, created, algorithm, encoded));
                    continue;
                }
                Key key = null;
                try {
                    if (kind == SECRET) {
                        key = new SecretKeySpec(encoded, algorithm);
                    } else if (kind == PRIVATE) {
                        if (chain.length == 0) throw new IOException("A private key without its certificate");
                        key = KeyFactory.getInstance(algorithm, other("KeyFactory", algorithm))
                                .generatePrivate(new PKCS8EncodedKeySpec(encoded));
                    } else if (kind != TRUSTED || chain.length != 1) {
                        throw new IOException("Invalid AndroidKeyStore entry kind");
                    }
                } finally {
                    java.util.Arrays.fill(encoded, (byte) 0);
                }
                Authorization authorization = null;
                if (magic != LEGACY_MAGIC && in.readBoolean()) {
                    if (!current && kind != SECRET || kind == TRUSTED) {
                        throw new IOException("Invalid AndroidKeyStore authorization");
                    }
                    authorization = Authorization.read(in, current, magic == USES_MAGIC || magic == ARCHIVED_MAGIC);
                }
                if ((kind == SECRET || kind == PRIVATE) && authorization == null) {
                    throw new IOException("AndroidKeyStore host migration required for unknown authorizations");
                }
                out.put(alias, new Entry(kind, key, chain, created, authorization));
            }
            if (in.read() != -1) throw new IOException("Trailing bytes after the AndroidKeyStore entries");
            return new Snapshot(revision, out, modified, size, current);
        }

        private static Snapshot parseArchived(DataInputStream in, long modified, long size)
                throws IOException, java.security.GeneralSecurityException {
            int count = in.readInt();
            if (count < 0 || count > in.available() / 21) throw new IOException("Invalid archived metadata count");
            Map<String, Entry> entries = new LinkedHashMap<>();
            CertificateFactory x509 = CertificateFactory.getInstance("X.509");
            for (int i = 0; i < count; i++) {
                String alias = in.readUTF(); int kind = in.readUnsignedByte();
                Date created = new Date(in.readLong()); String algorithm = in.readUTF();
                int flag = in.readUnsignedByte(); byte[] encoded = bytes(in);
                int certificates = in.readInt();
                if (certificates < 0 || certificates > in.available() / 4) throw new IOException("Invalid certificate count");
                Certificate[] chain = new Certificate[certificates];
                for (int c = 0; c < certificates; c++) chain[c] = x509.generateCertificate(new ByteArrayInputStream(bytes(in)));
                Entry entry;
                if (kind == TRUSTED && flag == 0 && encoded.length == 0 && chain.length == 1) {
                    entry = new Entry(kind, null, chain, created);
                } else if ((kind == SECRET || kind == PRIVATE) && flag == 2 && encoded.length == 0) {
                    entry = Entry.archived(kind, chain, created, algorithm);
                } else if ((kind == SECRET || kind == PRIVATE) && flag == 0 && encoded.length > 0) {
                    // This is the old PR's explicit non-authenticated GKS2 entry,
                    // not an unknown-authentication legacy key.
                    Key key;
                    Authorization auth;
                    if (kind == SECRET) {
                        auth = AndroidKeyStoreSecretKeys.legacy(algorithm, encoded.length * 8,
                                AndroidKeyStorePrivateKeys.legacyId(alias, created));
                        if (auth == null) throw new IOException("Unsupported archived-store secret algorithm");
                        key = new SecretKeySpec(encoded, AndroidKeyStoreSecretKeys.canonicalAlgorithm(algorithm));
                    } else {
                        if (chain.length == 0) throw new IOException("Private key without certificate");
                        key = KeyFactory.getInstance(algorithm, other("KeyFactory", algorithm))
                                .generatePrivate(new PKCS8EncodedKeySpec(encoded));
                        auth = AndroidKeyStorePrivateKeys.unrestricted(algorithm,
                                AndroidKeyStorePrivateKeys.bits(key), KeyProperties.ORIGIN_UNKNOWN,
                                AndroidKeyStorePrivateKeys.legacyId(alias, created));
                    }
                    entry = new Entry(kind, key, chain, created, auth);
                    Arrays.fill(encoded, (byte) 0);
                } else {
                    throw new IOException("Invalid archived metadata; host migration required");
                }
                if (entries.put(alias, entry) != null) throw new IOException("Duplicate archived alias");
            }
            if (in.read() != -1) throw new IOException("Trailing archived metadata");
            return new Snapshot(null, entries, modified, size, false);
        }

        private static void write(File file, Snapshot next) throws IOException, KeyStoreException {
            WipingOutput encoded = new WipingOutput();
            byte[] sealed;
            try {
                try (DataOutputStream out = new DataOutputStream(encoded)) {
                    boolean uses = false;
                    for (Entry entry : next.entries().values()) {
                        uses |= entry.authorization != null && entry.authorization.limited();
                    }
                    boolean archived = next.entries().values().stream().anyMatch(e -> e.archivedLegacy);
                    uses |= archived;
                    out.writeInt(archived ? ARCHIVED_MAGIC : uses ? USES_MAGIC : MAGIC);
                    out.writeLong(next.revision().getMostSignificantBits());
                    out.writeLong(next.revision().getLeastSignificantBits());
                    out.writeInt(next.entries().size());
                    for (Map.Entry<String, Entry> item : next.entries().entrySet()) {
                        Entry entry = item.getValue();
                        out.writeUTF(item.getKey());
                        out.writeByte(entry.kind);
                        out.writeLong(entry.created.getTime());
                        out.writeUTF((entry.hidden() || entry.archivedLegacy) ? entry.preservedAlgorithm
                                : entry.key != null ? entry.key.getAlgorithm() : "");
                        if (archived) out.writeBoolean(entry.archivedLegacy);
                        byte[][] parts = encode(entry);
                        try {
                            writeBytes(out, parts[0]);
                        } finally {
                            java.util.Arrays.fill(parts[0], (byte) 0);
                        }
                        out.writeInt(parts.length - 1);
                        for (int i = 1; i < parts.length; i++) writeBytes(out, parts[i]);
                        out.writeBoolean(entry.authorization != null);
                        if (entry.authorization != null) entry.authorization.write(out, uses);
                    }
                    out.flush();
                }
                byte[] plaintext = encoded.toByteArray();
                try { sealed = crypt(plaintext, true); }
                finally { java.util.Arrays.fill(plaintext, (byte) 0); }
            } finally { encoded.wipe(); }
            Path target = file.toPath();
            Path tmp = Files.createTempFile(target.getParent(), FILE + "-", ".tmp");
            try {
                try (FileOutputStream stream = new FileOutputStream(tmp.toFile());
                        DataOutputStream out = new DataOutputStream(stream)) {
                    out.writeInt(SEALED_MAGIC);
                    out.write(sealed);
                    out.flush();
                    stream.getFD().sync();
                }
                Files.move(tmp, target, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            } catch (IOException | RuntimeException failure) {
                try { Files.deleteIfExists(tmp); }
                catch (IOException cleanup) { failure.addSuppressed(cleanup); }
                throw failure;
            } finally { java.util.Arrays.fill(sealed, (byte) 0); }
        }

        /** The key's encoding, then the chain's. */
        private static byte[][] encode(Entry entry) throws KeyStoreException {
            byte[][] parts = new byte[1 + (entry.chain != null ? entry.chain.length : 0)][];
            parts[0] = new byte[0];
            if (entry.hidden()) {
                parts[0] = entry.preserved.clone();
            } else if (entry.key != null) {
                parts[0] = entry.key.getEncoded();
                if (parts[0] == null) {
                    throw new KeyStoreException("the key has no encoding: "
                            + entry.key.getClass().getName());
                }
            }
            for (int i = 1; i < parts.length; i++) {
                try {
                    parts[i] = entry.chain[i - 1].getEncoded();
                } catch (java.security.cert.CertificateEncodingException e) {
                    throw new KeyStoreException(e);
                }
            }
            return parts;
        }

        private static byte[] bytes(DataInputStream in) throws IOException {
            int length = in.readInt();
            if (length < 0 || length > in.available()) throw new IOException("Invalid AndroidKeyStore field length");
            byte[] b = new byte[length];
            in.readFully(b);
            return b;
        }

        private static void writeBytes(DataOutputStream out, byte[] b) throws IOException {
            if (b.length > MAX_STORE_BYTES - 4096 - 4 - out.size()) throw new IOException("AndroidKeyStore is full");
            out.writeInt(b.length);
            out.write(b);
        }
    }

    /**
     * The handle's stored key. A key that no longer exists (deleted, replaced under its
     * alias, or used up) is KeyPermanentlyInvalidatedException, as Android's provider
     * reports keystore2's KEY_NOT_FOUND (KeyStoreCryptoOperationUtils.getInvalidKeyException).
     */
    static Entry resolveSecret(StoredKey key) throws InvalidKeyException {
        Entry entry = Store.get(key.alias);
        if (entry == null || entry.kind != SECRET || entry.authorization == null
                || !entry.authorization.id.equals(key.id)) {
            throw new KeyPermanentlyInvalidatedException();
        }
        return entry;
    }

    static Entry resolvePrivate(AndroidKeyStorePrivateKeys.Handle key) throws InvalidKeyException {
        Entry entry = Store.get(key.alias);
        if (entry == null || entry.kind != PRIVATE || entry.authorization == null
                || !entry.authorization.id.equals(key.id)) {
            throw new KeyPermanentlyInvalidatedException();
        }
        return entry;
    }

    /**
     * Called after an operation with a key that has a usage count finished: records the use
     * (see {@link Store#consume}). The operation's result is not returned when this fails.
     */
    static void consumeUse(String alias, UUID id) throws InvalidKeyException {
        try {
            Store.consume(alias, id);
        } catch (KeyStoreException e) {
            throw new InvalidKeyException("Cannot record the key's use", e);
        }
    }

    // --- KeyStore --------------------------------------------------------

    /** KeyStore "AndroidKeyStore": load(null) only, the keys are the Store's. */
    public static final class Spi extends KeyStoreSpi {
        @Override
        public Key engineGetKey(String alias, char[] password) throws java.security.UnrecoverableKeyException {
            Entry e = alias != null ? Store.get(alias) : null;
            if (e != null && e.archivedLegacy) throw new java.security.UnrecoverableKeyException("Unknown legacy key authorizations");
            return e != null ? e.appKey(alias) : null;
        }

        @Override
        public Certificate[] engineGetCertificateChain(String alias) {
            Entry e = alias != null ? Store.get(alias) : null;
            return e != null && e.kind == PRIVATE && e.chain.length > 0 ? e.chain.clone() : null;
        }

        @Override
        public Certificate engineGetCertificate(String alias) {
            Entry e = alias != null ? Store.get(alias) : null;
            return e != null && e.chain != null && e.chain.length > 0 ? e.chain[0] : null;
        }

        @Override
        public Date engineGetCreationDate(String alias) {
            Entry e = alias != null ? Store.get(alias) : null;
            return e != null ? new Date(e.created.getTime()) : null;
        }

        @Override
        public void engineSetKeyEntry(String alias, Key key, char[] password,
                Certificate[] chain) throws KeyStoreException {
            if (alias == null || key == null) throw new KeyStoreException("alias and key needed");
            if (key instanceof SecretKey) {
                importSecret(alias, (SecretKey) key, null);
            } else if (key instanceof PrivateKey) {
                importPrivate(alias, (PrivateKey) key, chain, null);
            } else {
                throw new KeyStoreException("unsupported key: " + key.getClass().getName());
            }
        }

        @Override
        public void engineSetKeyEntry(String alias, byte[] key, Certificate[] chain)
                throws KeyStoreException {
            throw new KeyStoreException("encrypted keys are not supported");
        }

        @Override
        public void engineSetCertificateEntry(String alias, Certificate cert)
                throws KeyStoreException {
            if (alias == null || cert == null) throw new KeyStoreException("alias and cert needed");
            Entry old = Store.get(alias);
            if (old != null && old.kind != TRUSTED) {
                throw new KeyStoreException(alias + " is a key entry");
            }
            Store.put(alias, new Entry(TRUSTED, null, new Certificate[] {cert}, new Date()));
        }

        @Override
        public void engineDeleteEntry(String alias) throws KeyStoreException {
            if (alias != null) Store.remove(alias);
        }

        @Override
        public Enumeration<String> engineAliases() {
            return Collections.enumeration(Store.aliases());
        }

        @Override
        public boolean engineContainsAlias(String alias) {
            return alias != null && Store.get(alias) != null;
        }

        @Override
        public int engineSize() {
            return Store.aliases().size();
        }

        @Override
        public boolean engineIsKeyEntry(String alias) {
            Entry e = alias != null ? Store.get(alias) : null;
            return e != null && e.kind != TRUSTED;
        }

        @Override
        public boolean engineIsCertificateEntry(String alias) {
            Entry e = alias != null ? Store.get(alias) : null;
            return e != null && e.kind == TRUSTED;
        }

        @Override
        public String engineGetCertificateAlias(Certificate cert) {
            if (cert == null) return null;
            for (String alias : Store.aliases()) {
                Entry e = Store.get(alias);
                if (e != null && e.chain != null && e.chain.length > 0 && cert.equals(e.chain[0])) {
                    return alias;
                }
            }
            return null;
        }

        @Override
        public void engineStore(OutputStream stream, char[] password) {
            throw new UnsupportedOperationException("Can not serialize AndroidKeyStore to OutputStream");
        }

        @Override
        public void engineLoad(InputStream stream, char[] password) {
            if (stream != null) throw new IllegalArgumentException("InputStream not supported");
            if (password != null) throw new IllegalArgumentException("password not supported");
        }

        @Override
        public void engineLoad(KeyStore.LoadStoreParameter param) {
            // AndroidKeyStoreLoadStoreParameter (a namespace) or null: one key store here.
        }

        /** Entries without a password, as Android's (KeyProtection is a ProtectionParameter). */
        @Override
        public KeyStore.Entry engineGetEntry(String alias, KeyStore.ProtectionParameter param) throws java.security.UnrecoverableEntryException {
            Entry e = alias != null ? Store.get(alias) : null;
            if (e == null) return null;
            if (e.archivedLegacy) throw new java.security.UnrecoverableEntryException("Unknown legacy key authorizations");
            switch (e.kind) {
                case SECRET:
                    return new KeyStore.SecretKeyEntry((SecretKey) e.appKey(alias));
                case PRIVATE:
                    return new KeyStore.PrivateKeyEntry((PrivateKey) e.appKey(alias), e.chain.clone());
                default:
                    return new KeyStore.TrustedCertificateEntry(e.chain[0]);
            }
        }

        /** Imports a key or certificate. Symmetric imports require KeyProtection. */
        @Override
        public void engineSetEntry(String alias, KeyStore.Entry entry,
                KeyStore.ProtectionParameter param) throws KeyStoreException {
            if (entry instanceof KeyStore.SecretKeyEntry) {
                importSecret(alias, ((KeyStore.SecretKeyEntry) entry).getSecretKey(), param);
            } else if (entry instanceof KeyStore.PrivateKeyEntry) {
                KeyStore.PrivateKeyEntry p = (KeyStore.PrivateKeyEntry) entry;
                importPrivate(alias, p.getPrivateKey(), p.getCertificateChain(), param);
            } else if (entry instanceof KeyStore.TrustedCertificateEntry) {
                engineSetCertificateEntry(alias,
                        ((KeyStore.TrustedCertificateEntry) entry).getTrustedCertificate());
            } else {
                throw new KeyStoreException("unsupported entry: " + entry);
            }
        }

        /**
         * An RSA or EC private key with its chain. KeyProtection authorizes it; without one
         * it gets Android's legacy authorization. It is never returned in encoded form.
         */
        private static void importPrivate(String alias, PrivateKey key, Certificate[] chain,
                KeyStore.ProtectionParameter param) throws KeyStoreException {
            if (alias == null) throw new KeyStoreException("alias needed");
            if (key instanceof AndroidKeyStorePrivateKeys.Handle handle) {
                if (!alias.equals(handle.alias) || param != null) {
                    throw new KeyStoreException("Cannot move or reauthorize an AndroidKeyStore key");
                }
                try {
                    resolvePrivate(handle);
                } catch (InvalidKeyException e) {
                    throw new KeyStoreException(e);
                }
                return;
            }
            if (chain == null || chain.length == 0) {
                throw new KeyStoreException("a private key needs its certificate chain");
            }
            if (param != null && !(param instanceof KeyProtection)) {
                throw new KeyStoreException("Unsupported protection parameter " + param.getClass().getName());
            }
            String algorithm = key.getAlgorithm();
            if (!KeyProperties.KEY_ALGORITHM_RSA.equalsIgnoreCase(algorithm)
                    && !KeyProperties.KEY_ALGORITHM_EC.equalsIgnoreCase(algorithm)) {
                throw new KeyStoreException("Unsupported private key algorithm " + algorithm);
            }
            byte[] encoded = key.getEncoded();
            if (!"PKCS#8".equals(key.getFormat()) || encoded == null) {
                throw new KeyStoreException("Expected a PKCS#8 private key");
            }
            try {
                PrivateKey stored = KeyFactory.getInstance(algorithm, other("KeyFactory", algorithm))
                        .generatePrivate(new PKCS8EncodedKeySpec(encoded));
                if (!chain[0].getPublicKey().getAlgorithm().equalsIgnoreCase(stored.getAlgorithm())) {
                    throw new KeyStoreException("The certificate does not match the private key");
                }
                int bits = AndroidKeyStorePrivateKeys.bits(stored);
                Authorization authorization = param instanceof KeyProtection protection
                        ? AndroidKeyStorePrivateKeys.imported(algorithm, protection).withBits(bits).forNewKey()
                        : AndroidKeyStorePrivateKeys.unrestricted(algorithm, bits,
                                KeyProperties.ORIGIN_IMPORTED, UUID.randomUUID());
                Store.put(alias, new Entry(PRIVATE, stored, chain.clone(), new Date(), authorization));
            } catch (java.security.GeneralSecurityException | IllegalStateException e) {
                // IllegalStateException: user authentication (checkUserAuthentication).
                throw new KeyStoreException(e);
            } finally {
                java.util.Arrays.fill(encoded, (byte) 0);
            }
        }

        private static void importSecret(String alias, SecretKey key,
                KeyStore.ProtectionParameter param) throws KeyStoreException {
            if (alias == null) throw new KeyStoreException("alias needed");
            if (key instanceof StoredKey stored) {
                if (!alias.equals(stored.alias) || param != null) {
                    throw new KeyStoreException("Cannot move or reauthorize an AndroidKeyStore key");
                }
                try {
                    resolveSecret(stored);
                } catch (InvalidKeyException e) {
                    throw new KeyStoreException(e);
                }
                return;
            }
            if (!(param instanceof KeyProtection protection)) {
                throw new KeyStoreException("Secret key import requires KeyProtection");
            }
            byte[] encoded = key.getEncoded();
            if (!"RAW".equals(key.getFormat()) || encoded == null) {
                throw new KeyStoreException("Expected a RAW secret key");
            }
            try {
                String algorithm = AndroidKeyStoreSecretKeys.canonicalAlgorithm(key.getAlgorithm());
                if (encoded.length > 64
                        || !AndroidKeyStoreSecretKeys.validSize(algorithm, encoded.length * 8)) {
                    throw new InvalidAlgorithmParameterException("Unsupported secret key size");
                }
                Authorization authorization = AndroidKeyStoreSecretKeys.imported(
                        algorithm, encoded.length * 8, protection);
                Store.put(alias, new Entry(SECRET, new SecretKeySpec(encoded, algorithm),
                        new Certificate[0], new Date(), authorization));
            } catch (InvalidAlgorithmParameterException | IllegalStateException e) {
                // IllegalStateException: user authentication (checkUserAuthentication).
                throw new KeyStoreException(e);
            } finally {
                java.util.Arrays.fill(encoded, (byte) 0);
            }
        }

        @Override
        public boolean engineEntryInstanceOf(String alias,
                Class<? extends KeyStore.Entry> entryClass) {
            Entry e = alias != null ? Store.get(alias) : null;
            if (e == null) return false;
            switch (e.kind) {
                case SECRET: return entryClass == KeyStore.SecretKeyEntry.class;
                case PRIVATE: return entryClass == KeyStore.PrivateKeyEntry.class;
                default: return entryClass == KeyStore.TrustedCertificateEntry.class;
            }
        }
    }

    // --- KeyGenerator ----------------------------------------------------

    /** KeyGenerator: a random key of the spec's size, stored under the spec's alias. */
    abstract static class SecretKeyGenerator extends KeyGeneratorSpi {
        private final String algorithm;
        private final int defaultBits;
        private String alias;
        private Authorization authorization;
        private SecureRandom random;
        private boolean strongBox;

        SecretKeyGenerator(String algorithm, int defaultBits) {
            this.algorithm = algorithm;
            this.defaultBits = defaultBits;
        }

        @Override
        protected void engineInit(SecureRandom random) {
            throw new UnsupportedOperationException("Cannot initialize without a "
                    + "android.security.keystore.KeyGenParameterSpec parameter");
        }

        @Override
        protected void engineInit(int keySize, SecureRandom random) {
            throw new UnsupportedOperationException("Cannot initialize without a "
                    + "android.security.keystore.KeyGenParameterSpec parameter");
        }

        @Override
        protected void engineInit(AlgorithmParameterSpec params, SecureRandom random)
                throws InvalidAlgorithmParameterException {
            // A rejected spec invalidates the previous initialization as on Android.
            alias = null;
            this.random = null;
            if (!(params instanceof KeyGenParameterSpec spec)) {
                throw new InvalidAlgorithmParameterException("Cannot initialize without a "
                        + KeyGenParameterSpec.class.getName() + " parameter");
            }
            int size = spec.getKeySize() == -1 ? defaultBits : spec.getKeySize();
            if (!AndroidKeyStoreSecretKeys.validSize(algorithm, size)) {
                throw new InvalidAlgorithmParameterException("Unsupported key size: " + size);
            }
            authorization = AndroidKeyStoreSecretKeys.generated(algorithm, size, spec);
            strongBox = spec.isStrongBoxBacked();
            alias = spec.getKeystoreAlias();
            this.random = random != null ? random : new SecureRandom();
        }

        @Override
        protected SecretKey engineGenerateKey() {
            if (alias == null) throw new IllegalStateException("Not initialized");
            if (strongBox) {
                throw new android.security.keystore.StrongBoxUnavailableException(
                        "Gesher has no StrongBox provider");
            }
            // Repeated calls on an initialized generator must create distinct alias entries.
            Authorization policy = authorization.forNewKey();
            byte[] raw = new byte[policy.bits / 8];
            random.nextBytes(raw);
            Entry entry;
            try {
                entry = new Entry(SECRET, new SecretKeySpec(raw, algorithm),
                        new Certificate[0], new Date(), policy);
            } finally {
                java.util.Arrays.fill(raw, (byte) 0);
            }
            try {
                Store.put(alias, entry);
            } catch (KeyStoreException e) {
                throw new java.security.ProviderException("Failed to store " + alias, e);
            }
            return (SecretKey) entry.appKey(alias);
        }
    }

    public static final class Aes extends SecretKeyGenerator {
        public Aes() {
            super("AES", 128);
        }
    }

    public static final class HmacSha1 extends SecretKeyGenerator {
        public HmacSha1() {
            super("HmacSHA1", 160);
        }
    }

    public static final class HmacSha224 extends SecretKeyGenerator {
        public HmacSha224() {
            super("HmacSHA224", 224);
        }
    }

    public static final class HmacSha256 extends SecretKeyGenerator {
        public HmacSha256() {
            super("HmacSHA256", 256);
        }
    }

    public static final class HmacSha384 extends SecretKeyGenerator {
        public HmacSha384() {
            super("HmacSHA384", 384);
        }
    }

    public static final class HmacSha512 extends SecretKeyGenerator {
        public HmacSha512() {
            super("HmacSHA512", 512);
        }
    }

    // --- KeyPairGenerator ------------------------------------------------

    /**
     * KeyPairGenerator: a pair from another provider (Conscrypt's), stored under the
     * spec's alias with a self-signed certificate.
     */
    abstract static class PairGenerator extends KeyPairGeneratorSpi {
        private final String algorithm;
        private String alias;
        private int bits;
        private AlgorithmParameterSpec keyParams;
        private X500Principal subject;
        private BigInteger serial;
        private Date notBefore;
        private Date notAfter;
        private SecureRandom random;
        private boolean strongBox;
        private boolean attestation;
        private Authorization authorization;  // null: Android's legacy authorization

        PairGenerator(String algorithm) {
            this.algorithm = algorithm;
        }

        @Override
        public void initialize(int keysize, SecureRandom random) {
            throw new IllegalArgumentException("android.security.keystore.KeyGenParameterSpec"
                    + " or android.security.KeyPairGeneratorSpec required to initialize this"
                    + " KeyPairGenerator");
        }

        @Override
        @SuppressWarnings("deprecation")
        public void initialize(AlgorithmParameterSpec params, SecureRandom random)
                throws InvalidAlgorithmParameterException {
            // A rejected reinitialization must retire any previous authorization.
            alias = null;
            strongBox = false;
            attestation = false;
            authorization = null;
            if (params instanceof android.security.keystore.KeyGenParameterSpec) {
                android.security.keystore.KeyGenParameterSpec spec =
                        (android.security.keystore.KeyGenParameterSpec) params;
                AndroidKeyStoreSecretKeys.validateGeneration(spec, spec.isCriticalToDeviceEncryption());
                if (spec.getNamespace() != android.security.keystore.KeyProperties.NAMESPACE_APPLICATION) {
                    throw new InvalidAlgorithmParameterException("Unsupported asymmetric key namespace");
                }
                Authorization requested = AndroidKeyStorePrivateKeys.generated(algorithm, spec);
                strongBox = spec.isStrongBoxBacked();
                attestation = spec.getAttestationChallenge() != null || spec.getAttestKeyAlias() != null;
                alias = spec.getKeystoreAlias();
                bits = spec.getKeySize();
                keyParams = spec.getAlgorithmParameterSpec();
                subject = spec.getCertificateSubject();
                serial = spec.getCertificateSerialNumber();
                notBefore = spec.getCertificateNotBefore();
                notAfter = spec.getCertificateNotAfter();
                authorization = requested;
            } else if (params instanceof android.security.KeyPairGeneratorSpec) {
                android.security.KeyPairGeneratorSpec spec =
                        (android.security.KeyPairGeneratorSpec) params;
                if (spec.getKeyType() != null && !algorithm.equalsIgnoreCase(spec.getKeyType())) {
                    throw new InvalidAlgorithmParameterException("Key type " + spec.getKeyType()
                            + " does not match " + algorithm);
                }
                if (spec.isEncryptionRequired()) {
                    throw new InvalidAlgorithmParameterException(
                            "The Gesher software keystore cannot enforce device-bound encryption");
                }
                alias = spec.getKeystoreAlias();
                bits = spec.getKeySize();
                keyParams = spec.getAlgorithmParameterSpec();
                subject = spec.getSubjectDN();
                serial = spec.getSerialNumber();
                notBefore = spec.getStartDate();
                notAfter = spec.getEndDate();
            } else {
                throw new InvalidAlgorithmParameterException(
                        "android.security.keystore.KeyGenParameterSpec or"
                        + " android.security.KeyPairGeneratorSpec required");
            }
            if (alias == null) throw new InvalidAlgorithmParameterException("no alias");
            if (subject == null) subject = new X500Principal("CN=fake");
            if (serial == null || serial.signum() <= 0) serial = BigInteger.ONE;
            if (notBefore == null) notBefore = new Date(0L);
            if (notAfter == null) notAfter = new Date(2461449600000L);  // 2048-01-01
            this.random = random != null ? random : new SecureRandom();
        }

        abstract AlgorithmParameterSpec keyGenParams(int bits, AlgorithmParameterSpec given)
                throws InvalidAlgorithmParameterException;

        abstract String signatureAlgorithm();

        abstract byte[] signatureAlgorithmId();

        @Override
        public KeyPair generateKeyPair() {
            if (alias == null) throw new IllegalStateException("Not initialized");
            if (strongBox) {
                throw new android.security.keystore.StrongBoxUnavailableException(
                        "Gesher has no StrongBox provider");
            }
            if (attestation) {
                throw new java.security.ProviderException("Gesher has no key attestation provider");
            }
            try {
                KeyPairGenerator g = KeyPairGenerator.getInstance(algorithm, other("KeyPairGenerator", algorithm));
                g.initialize(keyGenParams(bits, keyParams), random);
                KeyPair pair = g.generateKeyPair();
                Certificate cert = selfSigned(pair);
                int keyBits = AndroidKeyStorePrivateKeys.bits(pair.getPrivate());
                Authorization policy = authorization != null
                        ? authorization.withBits(keyBits).forNewKey()
                        : AndroidKeyStorePrivateKeys.unrestricted(algorithm, keyBits,
                                KeyProperties.ORIGIN_GENERATED, UUID.randomUUID());
                Store.put(alias, new Entry(PRIVATE, pair.getPrivate(), new Certificate[] {cert},
                        new Date(), policy));
                // The app gets the public key and an opaque handle, never the private key.
                return new KeyPair(pair.getPublic(),
                        AndroidKeyStorePrivateKeys.handle(alias, policy.id, pair.getPublic()));
            } catch (java.security.GeneralSecurityException | IOException e) {
                throw new java.security.ProviderException("Failed to generate key pair " + alias, e);
            }
        }

        /** X.509 v3, issuer = subject, signed by the pair's own private key. */
        private Certificate selfSigned(KeyPair pair)
                throws java.security.GeneralSecurityException, IOException {
            byte[] algId = signatureAlgorithmId();
            byte[] name = subject.getEncoded();
            byte[] tbs = Der.seq(
                    Der.tlv(0xa0, Der.integer(BigInteger.valueOf(2))),  // [0] version v3
                    Der.integer(serial),
                    algId,
                    name,
                    Der.seq(Der.time(notBefore), Der.time(notAfter)),
                    name,
                    pair.getPublic().getEncoded());
            Signature s = Signature.getInstance(signatureAlgorithm());
            s.initSign(pair.getPrivate());
            s.update(tbs);
            byte[] sig = s.sign();
            byte[] bits = new byte[sig.length + 1];  // no unused bits
            System.arraycopy(sig, 0, bits, 1, sig.length);
            byte[] der = Der.seq(tbs, algId, Der.tlv(0x03, bits));
            return CertificateFactory.getInstance("X.509")
                    .generateCertificate(new ByteArrayInputStream(der));
        }
    }

    /** The first provider other than this one with the service. */
    static Provider other(String type, String algorithm) throws NoSuchAlgorithmException {
        Provider[] all = Security.getProviders(type + "." + algorithm);
        if (all != null) {
            for (Provider p : all) {
                // Raw key bytes go only to the platform's own providers, never an app's.
                if (AndroidKeyStoreSecretKeys.platformCrypto(p)) return p;
            }
        }
        throw new NoSuchAlgorithmException(type + " " + algorithm + " not available");
    }

    public static final class Rsa extends PairGenerator {
        public Rsa() {
            super("RSA");
        }

        @Override
        AlgorithmParameterSpec keyGenParams(int bits, AlgorithmParameterSpec given)
                throws InvalidAlgorithmParameterException {
            BigInteger e = RSAKeyGenParameterSpec.F4;
            if (given instanceof RSAKeyGenParameterSpec) {
                RSAKeyGenParameterSpec r = (RSAKeyGenParameterSpec) given;
                if (bits <= 0) bits = r.getKeysize();
                e = r.getPublicExponent();
            } else if (given != null) {
                throw new InvalidAlgorithmParameterException("RSA: " + given.getClass().getName());
            }
            return new RSAKeyGenParameterSpec(bits > 0 ? bits : 2048, e);
        }

        @Override
        String signatureAlgorithm() {
            return "SHA256withRSA";
        }

        @Override
        byte[] signatureAlgorithmId() {
            // sha256WithRSAEncryption (1.2.840.113549.1.1.11), NULL parameters
            return Der.seq(Der.tlv(0x06, new byte[] {0x2a, (byte) 0x86, 0x48, (byte) 0x86,
                    (byte) 0xf7, 0x0d, 0x01, 0x01, 0x0b}), new byte[] {0x05, 0x00});
        }
    }

    public static final class Ec extends PairGenerator {
        public Ec() {
            super("EC");
        }

        @Override
        AlgorithmParameterSpec keyGenParams(int bits, AlgorithmParameterSpec given)
                throws InvalidAlgorithmParameterException {
            if (given instanceof ECGenParameterSpec) return given;
            if (given != null) {
                throw new InvalidAlgorithmParameterException("EC: " + given.getClass().getName());
            }
            switch (bits <= 0 ? 256 : bits) {
                case 224: return new ECGenParameterSpec("secp224r1");
                case 256: return new ECGenParameterSpec("secp256r1");
                case 384: return new ECGenParameterSpec("secp384r1");
                case 521: return new ECGenParameterSpec("secp521r1");
                default: throw new InvalidParameterException("Unsupported EC key size: " + bits);
            }
        }

        @Override
        String signatureAlgorithm() {
            return "SHA256withECDSA";
        }

        @Override
        byte[] signatureAlgorithmId() {
            // ecdsa-with-SHA256 (1.2.840.10045.4.3.2), no parameters
            return Der.seq(Der.tlv(0x06, new byte[] {0x2a, (byte) 0x86, 0x48, (byte) 0xce,
                    0x3d, 0x04, 0x03, 0x02}));
        }
    }

    /** Just enough DER for a certificate. */
    private static final class Der {
        static byte[] tlv(int tag, byte[] value) {
            ByteArrayOutputStream out = new ByteArrayOutputStream(value.length + 6);
            out.write(tag);
            int n = value.length;
            if (n < 0x80) {
                out.write(n);
            } else {
                int bytes = n > 0xffffff ? 4 : n > 0xffff ? 3 : n > 0xff ? 2 : 1;
                out.write(0x80 | bytes);
                for (int i = bytes - 1; i >= 0; i--) out.write(n >>> (8 * i));
            }
            out.write(value, 0, n);
            return out.toByteArray();
        }

        static byte[] seq(byte[]... parts) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            for (byte[] p : parts) out.write(p, 0, p.length);
            return tlv(0x30, out.toByteArray());
        }

        static byte[] integer(BigInteger value) {
            return tlv(0x02, value.toByteArray());
        }

        /** UTCTime through 2049, GeneralizedTime after (RFC 5280 4.1.2.5). */
        static byte[] time(Date date) {
            Calendar c = Calendar.getInstance(TimeZone.getTimeZone("UTC"), Locale.US);
            c.setTime(date);
            int year = c.get(Calendar.YEAR);
            boolean utc = year >= 1950 && year < 2050;
            SimpleDateFormat f = new SimpleDateFormat(utc ? "yyMMddHHmmss'Z'"
                    : "yyyyMMddHHmmss'Z'", Locale.US);
            f.setTimeZone(TimeZone.getTimeZone("UTC"));
            return tlv(utc ? 0x17 : 0x18,
                    f.format(date).getBytes(java.nio.charset.StandardCharsets.US_ASCII));
        }
    }
}
