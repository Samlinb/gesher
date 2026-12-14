/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.app;

import android.security.keystore.KeyExpiredException;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyInfo;
import android.security.keystore.KeyNotYetValidException;
import android.security.keystore.KeyPermanentlyInvalidatedException;
import android.security.keystore.KeyProperties;
import android.security.keystore.KeyProtection;
import android.security.keystore.StrongBoxUnavailableException;

import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.math.BigInteger;
import java.nio.file.Files;
import java.nio.file.attribute.FileTime;
import java.security.InvalidAlgorithmParameterException;
import java.security.InvalidKeyException;
import java.security.Key;
import java.security.KeyFactory;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.KeyStore;
import java.security.PrivateKey;
import java.security.PublicKey;
import java.security.SecureRandom;
import java.security.Security;
import java.security.Signature;
import java.security.cert.Certificate;
import java.security.interfaces.ECKey;
import java.security.interfaces.ECPrivateKey;
import java.security.interfaces.RSAKey;
import java.security.interfaces.RSAPrivateKey;
import java.security.spec.ECGenParameterSpec;
import java.security.spec.InvalidKeySpecException;
import java.security.spec.RSAPrivateKeySpec;
import java.util.Arrays;
import java.util.Collections;
import java.util.Date;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

import javax.crypto.Cipher;
import javax.crypto.KeyAgreement;
import javax.crypto.KeyGenerator;
import javax.crypto.Mac;
import javax.crypto.SecretKey;
import javax.crypto.SecretKeyFactory;
import javax.crypto.spec.SecretKeySpec;

import static android.security.keystore.KeyProperties.*;

/**
 * The real AndroidKeyStore provider classes on a JVM with the platform's JCA providers:
 * key generation, import, authorization enforcement on every operation, the on-disk store
 * (format upgrade, unchanged-file reads, unreadable files, abandoned temporaries) and
 * concurrent writers in separate processes. No hardware keystore is involved or claimed.
 */
public final class AndroidKeyStoreContractTest {
    private static int checks;

    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
        checks++;
    }

    private interface Work { void run() throws Exception; }

    private static void rejects(Class<? extends Throwable> expected, String message, Work work) throws Exception {
        try {
            work.run();
        } catch (Throwable failure) {
            if (expected.isInstance(failure)) { checks++; return; }
            throw new AssertionError(message + ": expected " + expected.getSimpleName() + ", got " + failure, failure);
        }
        throw new AssertionError(message + ": expected " + expected.getSimpleName());
    }

    /** {@code expected}, caused by {@code cause} with {@code message}, as Android's provider wraps it. */
    private static void rejectsWithCause(Class<? extends Throwable> expected, Class<? extends Throwable> cause,
            String causeMessage, String message, Work work) throws Exception {
        try {
            work.run();
        } catch (Throwable failure) {
            if (expected.isInstance(failure) && cause.isInstance(failure.getCause())
                    && causeMessage.equals(failure.getCause().getMessage())) {
                checks++;
                return;
            }
            throw new AssertionError(message + ": expected " + expected.getSimpleName() + " caused by "
                    + cause.getSimpleName() + " (" + causeMessage + "), got " + failure, failure);
        }
        throw new AssertionError(message + ": expected " + expected.getSimpleName());
    }

    private static void install() {
        if (Security.getProvider("AndroidKeyStore") != null) return;
        Security.insertProviderAt(new AndroidKeyStore.CryptoOperations(), 1);
        Security.addProvider(new AndroidKeyStore());
    }

    private static KeyStore keyStore() throws Exception {
        KeyStore store = KeyStore.getInstance("AndroidKeyStore");
        store.load(null);
        return store;
    }

    private static KeyPair pair(String algorithm, KeyGenParameterSpec spec) throws Exception {
        KeyPairGenerator generator = KeyPairGenerator.getInstance(algorithm, "AndroidKeyStore");
        generator.initialize(spec);
        return generator.generateKeyPair();
    }

    private static byte[] sign(String algorithm, PrivateKey key, byte[] data) throws Exception {
        Signature signature = Signature.getInstance(algorithm);
        signature.initSign(key);
        signature.update(data);
        return signature.sign();
    }

    private static boolean verify(String algorithm, PublicKey key, byte[] data, byte[] sig) throws Exception {
        Signature signature = Signature.getInstance(algorithm);
        signature.initVerify(key);
        signature.update(data);
        return signature.verify(sig);
    }

    private static KeyInfo info(Key key) throws Exception {
        return KeyFactory.getInstance(key.getAlgorithm(), "AndroidKeyStore").getKeySpec(key, KeyInfo.class);
    }

    private static void opaque(Key key, String why) {
        check(key.getEncoded() == null && key.getFormat() == null, why + ": the private key has no encoding");
        check(!(key instanceof RSAPrivateKey) && !(key instanceof ECPrivateKey),
                why + ": the private key exposes no key material");
    }

    private static final byte[] DATA = "AndroidKeyStore contract".getBytes(java.nio.charset.StandardCharsets.UTF_8);

    // --- RSA and EC --------------------------------------------------------------------

    private static void rsaSignatures() throws Exception {
        KeyPair pair = pair("RSA", new KeyGenParameterSpec.Builder("rsa-sign", PURPOSE_SIGN | PURPOSE_VERIFY)
                .setKeySize(2048).setDigests(DIGEST_SHA256).setSignaturePaddings(SIGNATURE_PADDING_RSA_PKCS1)
                .build());
        opaque(pair.getPrivate(), "generated RSA");
        check(pair.getPrivate() instanceof RSAKey
                        && ((RSAKey) pair.getPrivate()).getModulus().bitLength() == 2048,
                "The RSA handle reports its modulus size");
        KeyStore store = keyStore();
        Key stored = store.getKey("rsa-sign", null);
        opaque(stored, "stored RSA");
        check(store.getCertificate("rsa-sign").getPublicKey().equals(pair.getPublic()),
                "The self-signed certificate carries the generated public key");
        KeyStore.Entry entry = store.getEntry("rsa-sign", null);
        check(entry instanceof KeyStore.PrivateKeyEntry
                        && ((KeyStore.PrivateKeyEntry) entry).getPrivateKey().getEncoded() == null,
                "The private key entry holds the opaque handle");

        byte[] sig = sign("SHA256withRSA", (PrivateKey) stored, DATA);
        check(verify("SHA256withRSA", pair.getPublic(), DATA, sig), "An authorized RSA signature verifies");
        rejects(InvalidKeyException.class, "an unauthorized digest",
                () -> sign("SHA512withRSA", (PrivateKey) stored, DATA));
        rejects(InvalidKeyException.class, "an unauthorized signature padding",
                () -> Signature.getInstance("SHA256withRSA/PSS").initSign((PrivateKey) stored));
        rejects(InvalidKeyException.class, "an unauthorized purpose", () ->
                Cipher.getInstance("RSA/ECB/PKCS1Padding").init(Cipher.DECRYPT_MODE, stored));

        KeyInfo info = info(stored);
        check(info.getKeySize() == 2048 && info.getPurposes() == (PURPOSE_SIGN | PURPOSE_VERIFY)
                        && Arrays.equals(info.getDigests(), new String[] {DIGEST_SHA256})
                        && Arrays.equals(info.getSignaturePaddings(), new String[] {SIGNATURE_PADDING_RSA_PKCS1})
                        && info.getOrigin() == ORIGIN_GENERATED && !info.isInsideSecureHardware(),
                "KeyInfo reports the stored authorization");
        rejects(InvalidKeySpecException.class, "private key material export",
                () -> KeyFactory.getInstance("RSA", "AndroidKeyStore").getKeySpec(stored, RSAPrivateKeySpec.class));
    }

    private static void rsaEncryption() throws Exception {
        KeyPair pair = pair("RSA", new KeyGenParameterSpec.Builder("rsa-crypt", PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                .setKeySize(2048).setDigests(DIGEST_SHA256).setEncryptionPaddings(ENCRYPTION_PADDING_RSA_OAEP)
                .build());
        // The public side states MGF1-SHA1, Android's keystore default, explicitly: a platform
        // provider's own default (SunJCE's SHA-1, Conscrypt's OAEP digest) must not matter.
        Cipher encrypt = Cipher.getInstance("RSA/ECB/OAEPPadding");
        encrypt.init(Cipher.ENCRYPT_MODE, pair.getPublic(), new javax.crypto.spec.OAEPParameterSpec("SHA-256",
                "MGF1", java.security.spec.MGF1ParameterSpec.SHA1, javax.crypto.spec.PSource.PSpecified.DEFAULT));
        byte[] ciphertext = encrypt.doFinal(DATA);
        Cipher decrypt = Cipher.getInstance("RSA/ECB/OAEPWithSHA-256AndMGF1Padding");
        decrypt.init(Cipher.DECRYPT_MODE, pair.getPrivate());
        check(Arrays.equals(DATA, decrypt.doFinal(ciphertext)), "Authorized OAEP decryption round-trips");
        rejects(InvalidAlgorithmParameterException.class, "non-OAEP parameters for OAEP", () ->
                Cipher.getInstance("RSA/ECB/OAEPPadding").init(Cipher.DECRYPT_MODE, pair.getPrivate(),
                        new javax.crypto.spec.IvParameterSpec(new byte[16])));
        rejects(InvalidAlgorithmParameterException.class, "an OAEP label", () ->
                Cipher.getInstance("RSA/ECB/OAEPPadding").init(Cipher.DECRYPT_MODE, pair.getPrivate(),
                        new javax.crypto.spec.OAEPParameterSpec("SHA-256", "MGF1",
                                java.security.spec.MGF1ParameterSpec.SHA1,
                                new javax.crypto.spec.PSource.PSpecified(new byte[] {1}))));

        // A reused cipher opens a new keystore operation and is authorized again.
        Date consumptionEnd = new Date(System.currentTimeMillis() + 5000);
        KeyPair expiring = pair("RSA", new KeyGenParameterSpec.Builder("rsa-expiring", PURPOSE_DECRYPT)
                .setKeySize(2048).setEncryptionPaddings(ENCRYPTION_PADDING_RSA_PKCS1)
                .setKeyValidityForConsumptionEnd(consumptionEnd).build());
        Cipher sealer = Cipher.getInstance("RSA/ECB/PKCS1Padding");
        sealer.init(Cipher.ENCRYPT_MODE, expiring.getPublic());
        byte[] sealed = sealer.doFinal(DATA);
        Cipher reused = Cipher.getInstance("RSA/ECB/PKCS1Padding");
        reused.init(Cipher.DECRYPT_MODE, expiring.getPrivate());
        check(Arrays.equals(DATA, reused.doFinal(sealed)), "The key decrypts while valid");
        while (System.currentTimeMillis() <= consumptionEnd.getTime() + 100) Thread.sleep(100);
        rejects(java.security.ProviderException.class, "a reused cipher after the consumption end",
                () -> reused.doFinal(sealed));
        KeyPair doomed = pair("RSA", new KeyGenParameterSpec.Builder("rsa-deleted", PURPOSE_DECRYPT)
                .setKeySize(2048).setEncryptionPaddings(ENCRYPTION_PADDING_RSA_PKCS1).build());
        Cipher doomedSealer = Cipher.getInstance("RSA/ECB/PKCS1Padding");
        doomedSealer.init(Cipher.ENCRYPT_MODE, doomed.getPublic());
        byte[] doomedSealed = doomedSealer.doFinal(DATA);
        Cipher deleted = Cipher.getInstance("RSA/ECB/PKCS1Padding");
        deleted.init(Cipher.DECRYPT_MODE, doomed.getPrivate());
        check(Arrays.equals(DATA, deleted.doFinal(doomedSealed)), "The key decrypts before deletion");
        keyStore().deleteEntry("rsa-deleted");
        rejects(java.security.ProviderException.class, "a reused cipher after the key was deleted",
                () -> deleted.doFinal(doomedSealed));
        rejects(InvalidKeyException.class, "an unauthorized encryption padding", () ->
                Cipher.getInstance("RSA/ECB/PKCS1Padding").init(Cipher.DECRYPT_MODE, pair.getPrivate()));
        rejects(InvalidKeyException.class, "an unauthorized OAEP digest", () ->
                Cipher.getInstance("RSA/ECB/OAEPWithSHA-1AndMGF1Padding").init(Cipher.DECRYPT_MODE, pair.getPrivate()));
        rejects(InvalidKeyException.class, "an unauthorized signature purpose",
                () -> sign("SHA256withRSA", pair.getPrivate(), DATA));
        // Android's keystore default for OAEP is MGF1 with SHA-1, whatever the platform
        // provider would use; explicit specs keep this independent of that provider.
        javax.crypto.spec.OAEPParameterSpec sha1Mgf = new javax.crypto.spec.OAEPParameterSpec("SHA-256", "MGF1",
                java.security.spec.MGF1ParameterSpec.SHA1, javax.crypto.spec.PSource.PSpecified.DEFAULT);
        javax.crypto.spec.OAEPParameterSpec sha256Mgf = new javax.crypto.spec.OAEPParameterSpec("SHA-256", "MGF1",
                java.security.spec.MGF1ParameterSpec.SHA256, javax.crypto.spec.PSource.PSpecified.DEFAULT);
        Cipher explicitEncrypt = Cipher.getInstance("RSA/ECB/OAEPPadding");
        explicitEncrypt.init(Cipher.ENCRYPT_MODE, pair.getPublic(), sha1Mgf);
        byte[] sha1Sealed = explicitEncrypt.doFinal(DATA);
        Cipher defaultDecrypt = Cipher.getInstance("RSA/ECB/OAEPWithSHA-256AndMGF1Padding");
        defaultDecrypt.init(Cipher.DECRYPT_MODE, pair.getPrivate());
        check(Arrays.equals(DATA, defaultDecrypt.doFinal(sha1Sealed)), "OAEP decryption defaults to MGF1 with SHA-1");
        rejects(InvalidKeyException.class, "an unauthorized MGF1 digest", () ->
                Cipher.getInstance("RSA/ECB/OAEPPadding").init(Cipher.DECRYPT_MODE, pair.getPrivate(), sha256Mgf));
        Cipher bouncyName = Cipher.getInstance("RSA/None/OAEPWithSHA-256AndMGF1Padding");
        bouncyName.init(Cipher.DECRYPT_MODE, pair.getPrivate());
        check(Arrays.equals(DATA, bouncyName.doFinal(sha1Sealed)), "The RSA/None/... name reaches the keystore cipher");
        KeyPair mgf = pair("RSA", new KeyGenParameterSpec.Builder("rsa-mgf1", PURPOSE_DECRYPT).setKeySize(2048)
                .setDigests(DIGEST_SHA256).setMgf1Digests(DIGEST_SHA256)
                .setEncryptionPaddings(ENCRYPTION_PADDING_RSA_OAEP).build());
        Cipher sha256Encrypt = Cipher.getInstance("RSA/ECB/OAEPPadding");
        sha256Encrypt.init(Cipher.ENCRYPT_MODE, mgf.getPublic(), sha256Mgf);
        byte[] sha256Sealed = sha256Encrypt.doFinal(DATA);
        Cipher authorizedMgf = Cipher.getInstance("RSA/ECB/OAEPPadding");
        authorizedMgf.init(Cipher.DECRYPT_MODE, mgf.getPrivate(), sha256Mgf);
        check(Arrays.equals(DATA, authorizedMgf.doFinal(sha256Sealed)), "An authorized MGF1 digest decrypts");

        // A raw private-key operation, as Android's: signing through Cipher with PKCS#1.
        KeyPair raw = pair("RSA", new KeyGenParameterSpec.Builder("rsa-raw-sign", PURPOSE_SIGN).setKeySize(2048)
                .setDigests(DIGEST_NONE).setSignaturePaddings(SIGNATURE_PADDING_RSA_PKCS1).build());
        Cipher rawSign = Cipher.getInstance("RSA/ECB/PKCS1Padding");
        rawSign.init(Cipher.ENCRYPT_MODE, raw.getPrivate());
        byte[] rawSignature = rawSign.doFinal(DATA);
        Cipher rawVerify = Cipher.getInstance("RSA/ECB/PKCS1Padding");
        rawVerify.init(Cipher.DECRYPT_MODE, raw.getPublic());
        check(Arrays.equals(DATA, rawVerify.doFinal(rawSignature)), "A raw PKCS#1 private-key operation verifies");
        rejects(InvalidKeyException.class, "a raw private-key operation without the NONE digest", () ->
                Cipher.getInstance("RSA/ECB/PKCS1Padding").init(Cipher.ENCRYPT_MODE,
                        keyStore().getKey("rsa-sign", null)));
        rejects(UnsupportedOperationException.class, "signature parameters", () -> {
            Signature signature = Signature.getInstance("SHA256withRSA");
            signature.initSign((PrivateKey) keyStore().getKey("rsa-sign", null));
            signature.setParameter(new java.security.spec.PSSParameterSpec(32));
        });
        rejects(InvalidAlgorithmParameterException.class, "randomized encryption with NoPadding", () ->
                KeyPairGenerator.getInstance("RSA", "AndroidKeyStore").initialize(
                        new KeyGenParameterSpec.Builder("rsa-raw", PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                                .setEncryptionPaddings(ENCRYPTION_PADDING_NONE).build()));
    }

    private static void ecOperations() throws Exception {
        KeyPair signing = pair("EC", new KeyGenParameterSpec.Builder("ec-sign", PURPOSE_SIGN)
                .setAlgorithmParameterSpec(new ECGenParameterSpec("secp256r1")).setDigests(DIGEST_SHA256).build());
        opaque(signing.getPrivate(), "generated EC");
        check(signing.getPrivate() instanceof ECKey
                        && ((ECKey) signing.getPrivate()).getParams().getCurve().getField().getFieldSize() == 256,
                "The EC handle reports its curve");
        byte[] sig = sign("SHA256withECDSA", signing.getPrivate(), DATA);
        check(verify("SHA256withECDSA", signing.getPublic(), DATA, sig), "An authorized ECDSA signature verifies");
        rejects(InvalidKeyException.class, "an unauthorized ECDSA digest",
                () -> sign("SHA384withECDSA", signing.getPrivate(), DATA));
        rejects(InvalidKeyException.class, "key agreement with a signing key",
                () -> KeyAgreement.getInstance("ECDH").init(signing.getPrivate()));

        KeyPair agreeing = pair("EC", new KeyGenParameterSpec.Builder("ec-agree", PURPOSE_AGREE_KEY)
                .setAlgorithmParameterSpec(new ECGenParameterSpec("secp256r1")).build());
        KeyPairGenerator peerGenerator = KeyPairGenerator.getInstance("EC");
        peerGenerator.initialize(new ECGenParameterSpec("secp256r1"));
        KeyPair peer = peerGenerator.generateKeyPair();
        KeyAgreement ours = KeyAgreement.getInstance("ECDH");
        ours.init(agreeing.getPrivate());
        ours.doPhase(peer.getPublic(), true);
        KeyAgreement theirs = KeyAgreement.getInstance("ECDH");
        theirs.init(peer.getPrivate());
        theirs.doPhase(agreeing.getPublic(), true);
        check(Arrays.equals(ours.generateSecret(), theirs.generateSecret()), "Authorized ECDH agrees");
        rejects(InvalidKeyException.class, "signing with an agreement key",
                () -> sign("SHA256withECDSA", agreeing.getPrivate(), DATA));
        keyStore().deleteEntry("ec-agree");
        rejects(IllegalStateException.class, "a reused key agreement after the key was deleted",
                () -> ours.doPhase(peer.getPublic(), true));
        rejects(InvalidAlgorithmParameterException.class, "an EC encryption purpose", () ->
                KeyPairGenerator.getInstance("EC", "AndroidKeyStore").initialize(
                        new KeyGenParameterSpec.Builder("ec-crypt", PURPOSE_ENCRYPT).build()));
    }

    private static void validity() throws Exception {
        Date future = new Date(System.currentTimeMillis() + 86_400_000L);
        Date past = new Date(System.currentTimeMillis() - 86_400_000L);
        KeyPair early = pair("EC", new KeyGenParameterSpec.Builder("ec-future", PURPOSE_SIGN)
                .setDigests(DIGEST_SHA256).setKeyValidityStart(future).build());
        rejects(KeyNotYetValidException.class, "a key before its validity start",
                () -> sign("SHA256withECDSA", early.getPrivate(), DATA));
        KeyPair expired = pair("EC", new KeyGenParameterSpec.Builder("ec-expired", PURPOSE_SIGN)
                .setDigests(DIGEST_SHA256).setKeyValidityForOriginationEnd(past).build());
        rejects(KeyExpiredException.class, "a signing key after its origination end",
                () -> sign("SHA256withECDSA", expired.getPrivate(), DATA));
        KeyPair consumed = pair("RSA", new KeyGenParameterSpec.Builder("rsa-consumed", PURPOSE_DECRYPT)
                .setEncryptionPaddings(ENCRYPTION_PADDING_RSA_PKCS1).setKeyValidityForConsumptionEnd(past).build());
        rejects(KeyExpiredException.class, "a decryption key after its consumption end", () ->
                Cipher.getInstance("RSA/ECB/PKCS1Padding").init(Cipher.DECRYPT_MODE, consumed.getPrivate()));
    }

    private static void imports(File pkcs12) throws Exception {
        KeyStore source = KeyStore.getInstance("PKCS12");
        try (FileInputStream in = new FileInputStream(pkcs12)) {
            source.load(in, "android".toCharArray());
        }
        PrivateKey rsa = (PrivateKey) source.getKey("rsa", "android".toCharArray());
        Certificate[] rsaChain = source.getCertificateChain("rsa");
        KeyStore store = keyStore();
        store.setEntry("imported-rsa", new KeyStore.PrivateKeyEntry(rsa, rsaChain),
                new KeyProtection.Builder(PURPOSE_SIGN).setDigests(DIGEST_SHA256)
                        .setSignaturePaddings(SIGNATURE_PADDING_RSA_PKCS1).build());
        PrivateKey imported = (PrivateKey) store.getKey("imported-rsa", null);
        opaque(imported, "imported RSA");
        byte[] sig = sign("SHA256withRSA", imported, DATA);
        check(verify("SHA256withRSA", rsaChain[0].getPublicKey(), DATA, sig), "The imported key signs");
        rejects(InvalidKeyException.class, "an import's unauthorized digest",
                () -> sign("SHA1withRSA", imported, DATA));
        rejects(InvalidKeyException.class, "an import's unauthorized purpose", () ->
                Cipher.getInstance("RSA/ECB/PKCS1Padding").init(Cipher.DECRYPT_MODE, imported));
        KeyInfo importedInfo = info(imported);
        check(importedInfo.getOrigin() == ORIGIN_IMPORTED && importedInfo.getPurposes() == PURPOSE_SIGN
                        && Arrays.equals(importedInfo.getDigests(), new String[] {DIGEST_SHA256}),
                "An import keeps its KeyProtection authorization");

        PrivateKey ec = (PrivateKey) source.getKey("ec", "android".toCharArray());
        store.setKeyEntry("legacy-import", ec, null, source.getCertificateChain("ec"));
        PrivateKey legacy = (PrivateKey) store.getKey("legacy-import", null);
        opaque(legacy, "an import without KeyProtection");
        check(verify("SHA1withECDSA", source.getCertificate("ec").getPublicKey(), DATA,
                        sign("SHA1withECDSA", legacy, DATA)),
                "An import without KeyProtection has Android's unrestricted legacy authorization");
    }

    private static void strongBox() throws Exception {
        KeyGenerator generator = KeyGenerator.getInstance("AES", "AndroidKeyStore");
        generator.init(new KeyGenParameterSpec.Builder("strongbox", PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE)
                .setIsStrongBoxBacked(true).build());
        rejects(StrongBoxUnavailableException.class, "StrongBox at key generation", generator::generateKey);
        check(!keyStore().containsAlias("strongbox"), "A refused StrongBox key is not stored");
        KeyPairGenerator pairs = KeyPairGenerator.getInstance("EC", "AndroidKeyStore");
        pairs.initialize(new KeyGenParameterSpec.Builder("strongbox-ec", PURPOSE_SIGN).setIsStrongBoxBacked(true).build());
        rejects(StrongBoxUnavailableException.class, "StrongBox at key pair generation", pairs::generateKeyPair);
    }

    // --- symmetric keys ----------------------------------------------------------------

    private static SecretKey secret(String algorithm, KeyGenParameterSpec spec) throws Exception {
        KeyGenerator generator = KeyGenerator.getInstance(algorithm, "AndroidKeyStore");
        generator.init(spec);
        return generator.generateKey();
    }

    private static KeyInfo secretInfo(SecretKey key) throws Exception {
        return (KeyInfo) SecretKeyFactory.getInstance(key.getAlgorithm(), "AndroidKeyStore")
                .getKeySpec(key, KeyInfo.class);
    }

    private static byte[] randomBytes(int length) {
        byte[] bytes = new byte[length];
        new SecureRandom().nextBytes(bytes);
        return bytes;
    }

    private static byte[] mac(String algorithm, SecretKey key) throws Exception {
        Mac mac = Mac.getInstance(algorithm);
        mac.init(key);
        return mac.doFinal(DATA);
    }

    /** Purposes, block modes, paddings, randomized encryption and digests of AES and HMAC keys. */
    private static void symmetricOperations() throws Exception {
        SecretKey gcm = secret("AES", new KeyGenParameterSpec.Builder("aes-gcm", PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE).build());
        check(gcm.getEncoded() == null && gcm.getFormat() == null, "A generated AES key is opaque");
        Cipher encrypt = Cipher.getInstance("AES/GCM/NoPadding");
        encrypt.init(Cipher.ENCRYPT_MODE, gcm);
        byte[] sealed = encrypt.doFinal(DATA);
        Cipher decrypt = Cipher.getInstance("AES/GCM/NoPadding");
        decrypt.init(Cipher.DECRYPT_MODE, gcm, encrypt.getParameters());
        check(Arrays.equals(DATA, decrypt.doFinal(sealed)), "An authorized AES/GCM round trip");
        rejects(InvalidAlgorithmParameterException.class, "a caller-provided IV with randomized encryption", () ->
                Cipher.getInstance("AES/GCM/NoPadding").init(Cipher.ENCRYPT_MODE, gcm,
                        new javax.crypto.spec.GCMParameterSpec(128, randomBytes(12))));
        rejects(InvalidKeyException.class, "an unauthorized block mode", () ->
                Cipher.getInstance("AES/CBC/NoPadding").init(Cipher.ENCRYPT_MODE, gcm));
        rejects(InvalidKeyException.class, "an HMAC operation with an AES key", () -> mac("HmacSHA256", gcm));

        SecretKey cbc = secret("AES", new KeyGenParameterSpec.Builder("aes-cbc", PURPOSE_DECRYPT)
                .setBlockModes(BLOCK_MODE_CBC).setEncryptionPaddings(ENCRYPTION_PADDING_NONE)
                .setRandomizedEncryptionRequired(false).build());
        rejects(InvalidKeyException.class, "an unauthorized encryption purpose", () ->
                Cipher.getInstance("AES/CBC/NoPadding").init(Cipher.ENCRYPT_MODE, cbc));
        rejects(InvalidKeyException.class, "an unauthorized encryption padding", () ->
                Cipher.getInstance("AES/CBC/PKCS7Padding").init(Cipher.DECRYPT_MODE, cbc,
                        new javax.crypto.spec.IvParameterSpec(randomBytes(16))));
        Cipher cbcDecrypt = Cipher.getInstance("AES/CBC/NoPadding");
        cbcDecrypt.init(Cipher.DECRYPT_MODE, cbc, new javax.crypto.spec.IvParameterSpec(randomBytes(16)));
        check(cbcDecrypt.doFinal(new byte[16]).length == 16, "An authorized AES/CBC decryption");
        rejects(InvalidAlgorithmParameterException.class, "randomized encryption with ECB", () ->
                KeyGenerator.getInstance("AES", "AndroidKeyStore").init(
                        new KeyGenParameterSpec.Builder("aes-ecb", PURPOSE_ENCRYPT)
                                .setBlockModes(BLOCK_MODE_ECB).setEncryptionPaddings(ENCRYPTION_PADDING_NONE)
                                .build()));

        SecretKey hmac = secret("HmacSHA256", new KeyGenParameterSpec.Builder("hmac", PURPOSE_SIGN).build());
        check(mac("HmacSHA256", hmac).length == 32, "An authorized HMAC");
        rejects(InvalidKeyException.class, "an HMAC with another digest", () -> mac("HmacSHA512", hmac));
        rejects(InvalidAlgorithmParameterException.class, "an HMAC key with another digest", () ->
                KeyGenerator.getInstance("HmacSHA256", "AndroidKeyStore").init(
                        new KeyGenParameterSpec.Builder("hmac-sha512", PURPOSE_SIGN).setDigests(DIGEST_SHA512).build()));
        SecretKey verifyOnly = secret("HmacSHA256", new KeyGenParameterSpec.Builder("hmac-verify", PURPOSE_VERIFY)
                .build());
        rejects(InvalidKeyException.class, "an HMAC without the sign purpose", () -> mac("HmacSHA256", verifyOnly));

        Date future = new Date(System.currentTimeMillis() + 86_400_000L);
        Date past = new Date(System.currentTimeMillis() - 86_400_000L);
        SecretKey early = secret("AES", new KeyGenParameterSpec.Builder("aes-future", PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE)
                .setKeyValidityStart(future).build());
        rejects(KeyNotYetValidException.class, "an AES key before its validity start", () ->
                Cipher.getInstance("AES/GCM/NoPadding").init(Cipher.ENCRYPT_MODE, early));
        SecretKey ended = secret("AES", new KeyGenParameterSpec.Builder("aes-ended", PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE)
                .setKeyValidityForOriginationEnd(past).build());
        rejects(KeyExpiredException.class, "AES encryption after the origination end", () ->
                Cipher.getInstance("AES/GCM/NoPadding").init(Cipher.ENCRYPT_MODE, ended));
        Cipher stillDecrypts = Cipher.getInstance("AES/GCM/NoPadding");
        stillDecrypts.init(Cipher.DECRYPT_MODE, ended, new javax.crypto.spec.GCMParameterSpec(128, randomBytes(12)));
        check(stillDecrypts.getProvider() instanceof AndroidKeyStore.CryptoOperations,
                "The origination end does not limit decryption");
        SecretKey consumed = secret("HmacSHA256", new KeyGenParameterSpec.Builder("hmac-consumed", PURPOSE_SIGN)
                .setKeyValidityForConsumptionEnd(past).build());
        check(mac("HmacSHA256", consumed).length == 32, "The consumption end does not limit signing");

        KeyInfo info = secretInfo(gcm);
        check(info.getKeystoreAlias().equals("aes-gcm") && info.getKeySize() == 128
                        && info.getOrigin() == ORIGIN_GENERATED
                        && info.getPurposes() == (PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                        && Arrays.equals(info.getBlockModes(), new String[] {BLOCK_MODE_GCM})
                        && Arrays.equals(info.getEncryptionPaddings(), new String[] {ENCRYPTION_PADDING_NONE}),
                "AES KeyInfo reports the stored authorization");
        check(!info.isInsideSecureHardware() && info.getSecurityLevel() == SECURITY_LEVEL_SOFTWARE
                        && !info.isUserAuthenticationRequired()
                        && !info.isUserAuthenticationRequirementEnforcedBySecureHardware()
                        && !info.isUserAuthenticationValidWhileOnBody()
                        && !info.isInvalidatedByBiometricEnrollment()
                        && !info.isTrustedUserPresenceRequired() && !info.isUserConfirmationRequired()
                        && info.getRemainingUsageCount() == UNRESTRICTED_USAGE_COUNT,
                "KeyInfo reports a software key without user authentication or a usage count");
        check(Arrays.equals(secretInfo(hmac).getDigests(), new String[] {DIGEST_SHA256}),
                "HMAC KeyInfo reports the key's digest");
        KeyInfo endedInfo = secretInfo(ended);
        check(past.equals(endedInfo.getKeyValidityForOriginationEnd()) && endedInfo.getKeyValidityStart() == null,
                "KeyInfo reports the validity dates");

        // An AES import with KeyProtection keeps exactly its authorization.
        KeyStore store = keyStore();
        byte[] raw = new byte[32];
        new SecureRandom().nextBytes(raw);
        store.setEntry("aes-import", new KeyStore.SecretKeyEntry(new SecretKeySpec(raw, "AES")),
                new KeyProtection.Builder(PURPOSE_DECRYPT).setBlockModes(BLOCK_MODE_GCM)
                        .setEncryptionPaddings(ENCRYPTION_PADDING_NONE).build());
        SecretKey imported = (SecretKey) store.getKey("aes-import", null);
        check(imported.getEncoded() == null, "An imported AES key is opaque");
        Cipher outside = Cipher.getInstance("AES/GCM/NoPadding");
        outside.init(Cipher.ENCRYPT_MODE, new SecretKeySpec(raw, "AES"));
        byte[] outsideText = outside.doFinal(DATA);
        Cipher inside = Cipher.getInstance("AES/GCM/NoPadding");
        inside.init(Cipher.DECRYPT_MODE, imported, outside.getParameters());
        check(Arrays.equals(DATA, inside.doFinal(outsideText)), "An imported AES key decrypts");
        rejects(InvalidKeyException.class, "an import's unauthorized purpose", () ->
                Cipher.getInstance("AES/GCM/NoPadding").init(Cipher.ENCRYPT_MODE, imported));
        KeyInfo importedInfo = secretInfo(imported);
        check(importedInfo.getOrigin() == ORIGIN_IMPORTED && importedInfo.getKeySize() == 256
                        && importedInfo.getPurposes() == PURPOSE_DECRYPT
                        && Arrays.equals(importedInfo.getBlockModes(), new String[] {BLOCK_MODE_GCM}),
                "An AES import's KeyInfo reports its KeyProtection");
        rejects(java.security.KeyStoreException.class, "a secret key import without KeyProtection", () ->
                store.setEntry("aes-unprotected", new KeyStore.SecretKeyEntry(new SecretKeySpec(raw, "AES")), null));
        Arrays.fill(raw, (byte) 0);
    }

    /**
     * setMaxUsageCount: keystore2 counts each finished operation (Enforcements.after_finish)
     * and deletes the key with its last use; KeyInfo reports the uses left.
     */
    private static void usageCounts(File dir) throws Exception {
        File file = new File(dir, ".gesher-keystore");
        KeyStore store = keyStore();
        SecretKey hmac = secret("HmacSHA256", new KeyGenParameterSpec.Builder("hmac-twice", PURPOSE_SIGN)
                .setMaxUsageCount(2).build());
        check(secretInfo(hmac).getRemainingUsageCount() == 2, "KeyInfo reports the usage count");
        check(magic(file) == 0x474b5335, "A store with a usage count is written as GKS5");
        Mac first = Mac.getInstance("HmacSHA256");
        first.init(hmac);
        first.update(DATA);
        first.reset();  // an abandoned operation is not a use
        check(secretInfo(hmac).getRemainingUsageCount() == 2, "An operation that did not finish is not a use");
        byte[] tag = mac("HmacSHA256", hmac);
        check(secretInfo(hmac).getRemainingUsageCount() == 1, "A finished operation uses the key once");
        // A restart reads back the uses left.
        AndroidKeyStore.Store.useFileForTesting(file);
        check(secretInfo((SecretKey) keyStore().getKey("hmac-twice", null)).getRemainingUsageCount() == 1,
                "The uses left survive a restart");
        check(Arrays.equals(tag, mac("HmacSHA256", hmac)), "The last use runs");
        check(!keyStore().containsAlias("hmac-twice"), "The last use deletes the key");
        rejects(KeyPermanentlyInvalidatedException.class, "a used-up key", () -> mac("HmacSHA256", hmac));

        KeyPair once = pair("EC", new KeyGenParameterSpec.Builder("ec-once", PURPOSE_SIGN)
                .setDigests(DIGEST_SHA256).setMaxUsageCount(1).build());
        check(info(once.getPrivate()).getRemainingUsageCount() == 1, "An EC key reports its usage count");
        Signature concurrent = Signature.getInstance("SHA256withECDSA");
        concurrent.initSign(once.getPrivate());
        byte[] sig = sign("SHA256withECDSA", once.getPrivate(), DATA);
        check(verify("SHA256withECDSA", once.getPublic(), DATA, sig)
                        && verify("SHA256withECDSA", once.getPublic(), DATA, sig),
                "Public-key verification does not use the private key");
        check(!keyStore().containsAlias("ec-once"), "A single-use key is deleted after its use");
        concurrent.update(DATA);
        rejects(java.security.SignatureException.class, "a second operation started before the last use",
                concurrent::sign);
        rejects(KeyPermanentlyInvalidatedException.class, "a deleted single-use key",
                () -> sign("SHA256withECDSA", once.getPrivate(), DATA));

        byte[] raw = new byte[16];
        new SecureRandom().nextBytes(raw);
        store.setEntry("aes-limited", new KeyStore.SecretKeyEntry(new SecretKeySpec(raw, "AES")),
                new KeyProtection.Builder(PURPOSE_ENCRYPT | PURPOSE_DECRYPT).setBlockModes(BLOCK_MODE_GCM)
                        .setEncryptionPaddings(ENCRYPTION_PADDING_NONE).setMaxUsageCount(2).build());
        SecretKey limited = (SecretKey) keyStore().getKey("aes-limited", null);
        check(secretInfo(limited).getRemainingUsageCount() == 2, "An import keeps its usage count");
        Cipher encrypt = Cipher.getInstance("AES/GCM/NoPadding");
        encrypt.init(Cipher.ENCRYPT_MODE, limited);
        byte[] sealed = encrypt.doFinal(DATA);
        Cipher decrypt = Cipher.getInstance("AES/GCM/NoPadding");
        decrypt.init(Cipher.DECRYPT_MODE, limited, encrypt.getParameters());
        check(Arrays.equals(DATA, decrypt.doFinal(sealed)), "Each finished cipher operation is one use");
        check(!keyStore().containsAlias("aes-limited") && magic(file) == 0x474b5334,
                "Without a key with a usage count the store is GKS4 again");
        rejects(KeyPermanentlyInvalidatedException.class, "a used-up imported key", () ->
                Cipher.getInstance("AES/GCM/NoPadding").init(Cipher.ENCRYPT_MODE, limited));
        Arrays.fill(raw, (byte) 0);
    }

    /**
     * Gesher has no secure lock screen and no biometric (KeyguardManager.isDeviceSecure() is
     * false, ADR 0091): keys requiring user authentication are refused as on such a device,
     * never created without the protection.
     */
    private static void userAuthentication(File pkcs12) throws Exception {
        String biometric = "At least one biometric must be enrolled to create keys requiring user"
                + " authentication for every use";
        String lockScreen = "Secure lock screen must be enabled to create keys requiring user authentication";
        KeyGenerator aes = KeyGenerator.getInstance("AES", "AndroidKeyStore");
        rejectsWithCause(InvalidAlgorithmParameterException.class, IllegalStateException.class, biometric,
                "a key requiring biometric authentication", () -> aes.init(
                        new KeyGenParameterSpec.Builder("auth-biometric", PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE)
                                .setUserAuthenticationRequired(true).build()));
        rejectsWithCause(InvalidAlgorithmParameterException.class, IllegalStateException.class, lockScreen,
                "a key requiring the device credential", () -> aes.init(
                        new KeyGenParameterSpec.Builder("auth-credential", PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE)
                                .setUserAuthenticationRequired(true)
                                .setUserAuthenticationParameters(30, AUTH_DEVICE_CREDENTIAL).build()));
        rejectsWithCause(InvalidAlgorithmParameterException.class, IllegalStateException.class, lockScreen,
                "a key requiring a biometric or the device credential", () -> aes.init(
                        new KeyGenParameterSpec.Builder("auth-either", PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE)
                                .setUserAuthenticationRequired(true)
                                .setUserAuthenticationParameters(0, AUTH_BIOMETRIC_STRONG | AUTH_DEVICE_CREDENTIAL)
                                .build()));
        rejects(IllegalStateException.class, "a generator after a refused initialization", aes::generateKey);
        KeyPairGenerator ec = KeyPairGenerator.getInstance("EC", "AndroidKeyStore");
        rejectsWithCause(InvalidAlgorithmParameterException.class, IllegalStateException.class, biometric,
                "a key pair requiring user authentication", () -> ec.initialize(
                        new KeyGenParameterSpec.Builder("auth-ec", PURPOSE_SIGN).setDigests(DIGEST_SHA256)
                                .setUserAuthenticationRequired(true).setInvalidatedByBiometricEnrollment(true)
                                .build()));
        KeyStore store = keyStore();
        rejectsWithCause(java.security.KeyStoreException.class, IllegalStateException.class, lockScreen,
                "an import requiring user authentication", () -> store.setEntry("auth-import",
                        new KeyStore.SecretKeyEntry(new SecretKeySpec(new byte[16], "AES")),
                        new KeyProtection.Builder(PURPOSE_DECRYPT).setBlockModes(BLOCK_MODE_GCM)
                                .setEncryptionPaddings(ENCRYPTION_PADDING_NONE).setUserAuthenticationRequired(true)
                                .setUserAuthenticationParameters(60, AUTH_DEVICE_CREDENTIAL).build()));
        KeyStore source = KeyStore.getInstance("PKCS12");
        try (FileInputStream in = new FileInputStream(pkcs12)) {
            source.load(in, "android".toCharArray());
        }
        rejectsWithCause(java.security.KeyStoreException.class, IllegalStateException.class, biometric,
                "a private key import requiring user authentication", () -> store.setEntry("auth-import-ec",
                        new KeyStore.PrivateKeyEntry((PrivateKey) source.getKey("ec", "android".toCharArray()),
                                source.getCertificateChain("ec")),
                        new KeyProtection.Builder(PURPOSE_SIGN).setDigests(DIGEST_SHA256)
                                .setUserAuthenticationRequired(true).build()));
        for (String alias : new String[] {"auth-biometric", "auth-credential", "auth-either", "auth-ec",
                "auth-import", "auth-import-ec"}) {
            check(!store.containsAlias(alias), "A key requiring user authentication is not stored: " + alias);
        }
        rejects(InvalidAlgorithmParameterException.class, "an unlocked-device binding", () -> aes.init(
                new KeyGenParameterSpec.Builder("unlocked", PURPOSE_ENCRYPT | PURPOSE_DECRYPT)
                        .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE)
                        .setUnlockedDeviceRequired(true).build()));
        // Settings that only qualify user authentication do nothing without it, as on Android.
        SecretKey plain = secret("AES", new KeyGenParameterSpec.Builder("auth-qualifiers", PURPOSE_ENCRYPT)
                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE)
                .setInvalidatedByBiometricEnrollment(false).setUserAuthenticationValidWhileOnBody(true).build());
        KeyInfo info = secretInfo(plain);
        check(!info.isUserAuthenticationRequired() && !info.isInvalidatedByBiometricEnrollment()
                        && !info.isUserAuthenticationValidWhileOnBody(),
                "Authentication qualifiers without authentication are not reported");
    }

    // --- the store ---------------------------------------------------------------------

    private static void writeBytes(DataOutputStream out, byte[] bytes) throws Exception {
        out.writeInt(bytes.length);
        out.write(bytes);
    }

    /** An explicitly authorized historical-policy fixture; unknown GKS1 is tested separately. */
    private static byte[] legacyStore(byte[] aes, byte[] hmac, PrivateKey rsa, Certificate cert, Date created)
            throws Exception {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(bytes);
        out.writeInt(0x474b5334); out.writeLong(11); out.writeLong(22);
        out.writeInt(3);
        out.writeUTF("legacy-aes"); out.writeByte(1); out.writeLong(created.getTime()); out.writeUTF("AES");
        writeBytes(out, aes); out.writeInt(0); out.writeBoolean(true);
        AndroidKeyStoreSecretKeys.legacy("AES", aes.length * 8, new java.util.UUID(1, 1)).write(out, false);
        out.writeUTF("legacy-hmac"); out.writeByte(1); out.writeLong(created.getTime()); out.writeUTF("HmacSHA256");
        writeBytes(out, hmac); out.writeInt(0); out.writeBoolean(true);
        AndroidKeyStoreSecretKeys.legacy("HmacSHA256", hmac.length * 8, new java.util.UUID(2, 2)).write(out, false);
        out.writeUTF("legacy-rsa"); out.writeByte(2); out.writeLong(created.getTime()); out.writeUTF("RSA");
        writeBytes(out, rsa.getEncoded()); out.writeInt(1); writeBytes(out, cert.getEncoded()); out.writeBoolean(true);
        AndroidKeyStorePrivateKeys.unrestricted("RSA", AndroidKeyStorePrivateKeys.bits(rsa), ORIGIN_UNKNOWN, new java.util.UUID(3, 3)).write(out, false);
        out.flush();
        return bytes.toByteArray();
    }

    /** A known-policy pre-encryption store with an AES key and a DSA private key, which older versions accepted. */
    private static byte[] legacyStoreWithDsa(byte[] aes, byte[] dsa, Certificate cert) throws Exception {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(bytes);
        out.writeInt(0x474b5334); out.writeLong(11); out.writeLong(22);
        out.writeInt(2);
        out.writeUTF("kept-aes"); out.writeByte(1); out.writeLong(1_700_000_000_000L); out.writeUTF("AES");
        writeBytes(out, aes); out.writeInt(0); out.writeBoolean(true);
        AndroidKeyStoreSecretKeys.legacy("AES", aes.length * 8, new java.util.UUID(1, 1)).write(out, false);
        out.writeUTF("legacy-dsa"); out.writeByte(2); out.writeLong(1_700_000_000_000L); out.writeUTF("DSA");
        writeBytes(out, dsa); out.writeInt(1); writeBytes(out, cert.getEncoded()); out.writeBoolean(false);
        out.flush();
        return bytes.toByteArray();
    }

    private static boolean contains(byte[] haystack, byte[] needle) {
        outer:
        for (int i = 0; i + needle.length <= haystack.length; i++) {
            for (int j = 0; j < needle.length; j++) if (haystack[i + j] != needle[j]) continue outer;
            return true;
        }
        return false;
    }

    private static void unsupportedLegacyKey(File dir, File pkcs12) throws Exception {
        File file = new File(dir, "dsa/.gesher-keystore");
        Files.createDirectories(file.getParentFile().toPath());
        KeyStore source = KeyStore.getInstance("PKCS12");
        try (FileInputStream in = new FileInputStream(pkcs12)) {
            source.load(in, "android".toCharArray());
        }
        byte[] dsa = ((PrivateKey) source.getKey("dsa", "android".toCharArray())).getEncoded();
        byte[] aes = new byte[16];
        new SecureRandom().nextBytes(aes);
        Files.write(file.toPath(), legacyStoreWithDsa(aes, dsa, source.getCertificate("dsa")));
        // Main's known-policy pre-encryption writer's temporary name, left by a writer that died.
        File oldTemporary = new File(file.getParentFile(), ".gesher-keystore.tmp");
        Files.write(oldTemporary.toPath(), new byte[] {1, 2, 3});
        AndroidKeyStore.Store.useFileForTesting(file);
        KeyStore store = keyStore();
        Key keptAes = store.getKey("kept-aes", null);
        check(keptAes != null && keptAes.getEncoded() == null,
                "An unsupported legacy key does not cost the store its other keys");
        check(!store.containsAlias("legacy-dsa") && !Collections.list(store.aliases()).contains("legacy-dsa"),
                "An unsupported legacy private key is hidden from apps");
        check(magic(file) == 0x474b5334 && contains(contents(file), dsa)
                        && siblings(file, ".gesher-keystore.unreadable-").length == 0,
                "The unsupported key stays byte for byte in the rewritten store");
        File[] keptTemporary = siblings(file, ".gesher-keystore.abandoned-");
        check(!oldTemporary.exists() && keptTemporary.length == 1
                        && Arrays.equals(new byte[] {1, 2, 3}, Files.readAllBytes(keptTemporary[0].toPath())),
                "The known-policy pre-encryption temporary next to a store is kept under an abandoned name, not deleted");

        // An app that cannot see the hidden key creates one under the same alias: the hidden
        // key's bytes move to a side store first instead of being lost.
        KeyGenerator generator = KeyGenerator.getInstance("AES", "AndroidKeyStore");
        generator.init(new KeyGenParameterSpec.Builder("legacy-dsa", PURPOSE_ENCRYPT)
                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE).build());
        generator.generateKey();
        File[] kept = siblings(file, ".gesher-keystore.preserved-");
        check(store.containsAlias("legacy-dsa") && kept.length == 1 && contains(contents(kept[0]), dsa)
                        && !contains(contents(file), dsa),
                "Replacing a hidden entry kept its key bytes in a side store");
        // Deleting a hidden entry keeps its bytes the same way.
        File other = new File(dir, "dsa-delete/.gesher-keystore");
        Files.createDirectories(other.getParentFile().toPath());
        Files.write(other.toPath(), legacyStoreWithDsa(aes, dsa, source.getCertificate("dsa")));
        AndroidKeyStore.Store.useFileForTesting(other);
        keyStore().deleteEntry("legacy-dsa");
        File[] keptAfterDelete = siblings(other, ".gesher-keystore.preserved-");
        check(keptAfterDelete.length == 1 && contains(contents(keptAfterDelete[0]), dsa)
                        && keyStore().containsAlias("kept-aes"),
                "Deleting a hidden entry kept its key bytes in a side store");
    }

    /** A known-policy pre-encryption writer that died between deleting the store and renaming its temporary. */
    private static void adoptedLegacyTemporary(File dir, File pkcs12) throws Exception {
        File file = new File(dir, "gks1-temporary/.gesher-keystore");
        Files.createDirectories(file.getParentFile().toPath());
        KeyStore source = KeyStore.getInstance("PKCS12");
        try (FileInputStream in = new FileInputStream(pkcs12)) {
            source.load(in, "android".toCharArray());
        }
        byte[] dsa = ((PrivateKey) source.getKey("dsa", "android".toCharArray())).getEncoded();
        byte[] aes = new byte[16];
        new SecureRandom().nextBytes(aes);
        File temporary = new File(file.getParentFile(), ".gesher-keystore.tmp");
        Files.write(temporary.toPath(), legacyStoreWithDsa(aes, dsa, source.getCertificate("dsa")));
        AndroidKeyStore.Store.useFileForTesting(file);
        check(keyStore().containsAlias("kept-aes") && !temporary.exists() && magic(file) == 0x474b5334,
                "A known-policy pre-encryption temporary without its store is adopted as the store");
    }

    /** Keys made before the Application exists do not replace hidden entries' bytes. */
    private static void earlyKeysKeepHiddenEntries(File dir, File pkcs12) throws Exception {
        File file = new File(dir, "early/.gesher-keystore");
        Files.createDirectories(file.getParentFile().toPath());
        KeyStore source = KeyStore.getInstance("PKCS12");
        try (FileInputStream in = new FileInputStream(pkcs12)) {
            source.load(in, "android".toCharArray());
        }
        byte[] dsa = ((PrivateKey) source.getKey("dsa", "android".toCharArray())).getEncoded();
        byte[] aes = new byte[16];
        new SecureRandom().nextBytes(aes);
        Files.write(file.toPath(), legacyStoreWithDsa(aes, dsa, source.getCertificate("dsa")));
        AndroidKeyStore.Store.startInMemoryForTesting();
        KeyGenerator generator = KeyGenerator.getInstance("AES", "AndroidKeyStore");
        generator.init(new KeyGenParameterSpec.Builder("legacy-dsa", PURPOSE_ENCRYPT)
                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE).build());
        generator.generateKey();
        AndroidKeyStore.Store.attachForTesting(file);
        KeyStore store = keyStore();
        // KeyStore.load does not read the store; the first access merges the early keys.
        check(store.containsAlias("legacy-dsa") && store.containsAlias("kept-aes"),
                "Early keys merge into the store once the Application exists, keeping its other keys");
        File[] kept = siblings(file, ".gesher-keystore.preserved-");
        check(kept.length == 1 && contains(contents(kept[0]), dsa),
                "An early key under a hidden entry's alias kept the hidden key's bytes in a side store: "
                        + Arrays.toString(file.getParentFile().list()));
    }

    /** An app-inserted provider never receives raw key bytes. */
    public static final class RecordingProvider extends java.security.Provider {
        static volatile int factories;
        public RecordingProvider() {
            super("RecordingProvider", 1.0, "Records key factory use");
            put("KeyFactory.RSA", RecordingFactory.class.getName());
            put("KeyFactory.EC", RecordingFactory.class.getName());
        }
    }

    public static final class RecordingFactory extends java.security.KeyFactorySpi {
        public RecordingFactory() { RecordingProvider.factories++; }
        @Override protected PublicKey engineGeneratePublic(java.security.spec.KeySpec spec) { throw new AssertionError(); }
        @Override protected PrivateKey engineGeneratePrivate(java.security.spec.KeySpec spec) { throw new AssertionError(); }
        @Override protected <T extends java.security.spec.KeySpec> T engineGetKeySpec(Key key, Class<T> type) {
            throw new AssertionError();
        }
        @Override protected Key engineTranslateKey(Key key) { throw new AssertionError(); }
    }

    private static void appProviders(File pkcs12) throws Exception {
        KeyStore source = KeyStore.getInstance("PKCS12");
        try (FileInputStream in = new FileInputStream(pkcs12)) {
            source.load(in, "android".toCharArray());
        }
        Key rsa = source.getKey("rsa", "android".toCharArray());
        Certificate[] chain = source.getCertificateChain("rsa");
        Security.insertProviderAt(new RecordingProvider(), 1);
        try {
            keyStore().setKeyEntry("app-provider-import", rsa, null, chain);
            AndroidKeyStore.Store.useFileForTesting(new File(pkcs12.getParentFile(), "contracts/.gesher-keystore"));
            check(keyStore().getKey("app-provider-import", null) != null && RecordingProvider.factories == 0,
                    "An app-inserted provider received raw key bytes");
        } finally {
            Security.removeProvider("RecordingProvider");
        }
    }

    /** Decode only inside the isolated storage-inspection fixture. */
    private static byte[] contents(File file) throws Exception {
        byte[] bytes = Files.readAllBytes(file.toPath());
        if (bytes.length >= 4 && bytes[0] == 'G' && bytes[1] == 'K' && bytes[2] == 'P' && bytes[3] == '1') {
            var decrypt = AndroidKeyStore.class.getDeclaredMethod("nativeCrypt", byte[].class, boolean.class);
            decrypt.setAccessible(true);
            return (byte[]) decrypt.invoke(null, Arrays.copyOfRange(bytes, 4, bytes.length), false);
        }
        return bytes;
    }

    private static int magic(File file) throws Exception {
        byte[] bytes = contents(file);
        return ((bytes[0] & 0xff) << 24) | ((bytes[1] & 0xff) << 16) | ((bytes[2] & 0xff) << 8) | (bytes[3] & 0xff);
    }

    private static File[] siblings(File file, String prefix) {
        File[] found = file.getParentFile().listFiles((dir, name) -> name.startsWith(prefix));
        return found == null ? new File[0] : found;
    }

    private static void legacyUpgrade(File dir, File pkcs12) throws Exception {
        File file = new File(dir, "legacy/.gesher-keystore");
        Files.createDirectories(file.getParentFile().toPath());
        KeyStore source = KeyStore.getInstance("PKCS12");
        try (FileInputStream in = new FileInputStream(pkcs12)) {
            source.load(in, "android".toCharArray());
        }
        byte[] aes = new byte[16];
        new SecureRandom().nextBytes(aes);
        byte[] hmac = new byte[32];
        new SecureRandom().nextBytes(hmac);
        // Ciphertext and a tag the app made with the raw keys before the upgrade.
        SecretKeySpec rawAes = new SecretKeySpec(aes, "AES");
        byte[] iv = new byte[16];
        new SecureRandom().nextBytes(iv);
        Cipher oldCbc = Cipher.getInstance("AES/CBC/PKCS5Padding");
        oldCbc.init(Cipher.ENCRYPT_MODE, rawAes, new javax.crypto.spec.IvParameterSpec(iv));
        byte[] oldCbcText = oldCbc.doFinal(DATA);
        byte[] nonce = Arrays.copyOf(iv, 12);
        Cipher oldGcm = Cipher.getInstance("AES/GCM/NoPadding");
        oldGcm.init(Cipher.ENCRYPT_MODE, rawAes, new javax.crypto.spec.GCMParameterSpec(128, nonce));
        byte[] oldGcmText = oldGcm.doFinal(DATA);
        Cipher oldEcb = Cipher.getInstance("AES");
        oldEcb.init(Cipher.ENCRYPT_MODE, rawAes);
        byte[] oldEcbText = oldEcb.doFinal(DATA);
        javax.crypto.Mac oldMac = javax.crypto.Mac.getInstance("HmacSHA256");
        oldMac.init(new SecretKeySpec(hmac, "HmacSHA256"));
        byte[] oldTag = oldMac.doFinal(DATA);
        Files.write(file.toPath(), legacyStore(aes, hmac, (PrivateKey) source.getKey("rsa", "android".toCharArray()),
                source.getCertificate("rsa"), new Date(1_700_000_000_000L)));
        AndroidKeyStore.Store.useFileForTesting(file);
        KeyStore store = keyStore();
        Key legacyAes = store.getKey("legacy-aes", null);
        check(legacyAes instanceof SecretKey && !(legacyAes instanceof SecretKeySpec)
                        && legacyAes.getEncoded() == null && legacyAes.getFormat() == null,
                "A known-policy pre-encryption secret key becomes an opaque, non-exportable keystore handle");
        check(magic(file) == 0x474b5334,
                "Reading a known-policy pre-encryption store rewrites it once in the current format");
        Cipher newCbc = Cipher.getInstance("AES/CBC/PKCS5Padding");
        newCbc.init(Cipher.DECRYPT_MODE, legacyAes, new javax.crypto.spec.IvParameterSpec(iv));
        check(newCbc.getProvider() instanceof AndroidKeyStore.CryptoOperations
                        && Arrays.equals(DATA, newCbc.doFinal(oldCbcText)),
                "Old AES/CBC/PKCS5Padding ciphertext decrypts through the keystore with the same transformation");
        Cipher newGcm = Cipher.getInstance("AES/GCM/NoPadding");
        newGcm.init(Cipher.DECRYPT_MODE, legacyAes, new javax.crypto.spec.GCMParameterSpec(128, nonce));
        check(Arrays.equals(DATA, newGcm.doFinal(oldGcmText)), "Old AES/GCM ciphertext decrypts through the keystore");
        Cipher newEcb = Cipher.getInstance("AES");
        newEcb.init(Cipher.DECRYPT_MODE, legacyAes);
        check(Arrays.equals(DATA, newEcb.doFinal(oldEcbText)), "Old \"AES\" ciphertext decrypts through the keystore");
        Cipher again = Cipher.getInstance("AES/GCM/NoPadding");
        byte[] otherNonce = new byte[12];
        new SecureRandom().nextBytes(otherNonce);
        again.init(Cipher.ENCRYPT_MODE, legacyAes, new javax.crypto.spec.GCMParameterSpec(128, otherNonce));
        byte[] sealedAgain = again.doFinal(DATA);
        oldGcm.init(Cipher.DECRYPT_MODE, rawAes, new javax.crypto.spec.GCMParameterSpec(128, otherNonce));
        check(Arrays.equals(DATA, oldGcm.doFinal(sealedAgain)),
                "The legacy key still encrypts with a caller-provided IV, as the raw key did");
        KeyInfo legacyAesInfo = (KeyInfo) javax.crypto.SecretKeyFactory.getInstance("AES", "AndroidKeyStore")
                .getKeySpec((SecretKey) legacyAes, KeyInfo.class);
        check(legacyAesInfo.getOrigin() == ORIGIN_UNKNOWN && legacyAesInfo.getKeySize() == 128
                        && legacyAesInfo.getPurposes() == (PURPOSE_ENCRYPT | PURPOSE_DECRYPT),
                "A known-policy pre-encryption AES key reports its legacy authorization");
        Key legacyHmac = store.getKey("legacy-hmac", null);
        check(legacyHmac != null && legacyHmac.getEncoded() == null, "A known-policy pre-encryption HMAC key becomes an opaque handle");
        javax.crypto.Mac newMac = javax.crypto.Mac.getInstance("HmacSHA256");
        newMac.init(legacyHmac);
        check(Arrays.equals(oldTag, newMac.doFinal(DATA)), "A known-policy pre-encryption HMAC key computes the same tag through the keystore");
        rejects(InvalidKeyException.class, "a known-policy pre-encryption HMAC key with another digest",
                () -> javax.crypto.Mac.getInstance("HmacSHA512").init(legacyHmac));
        PrivateKey legacyRsa = (PrivateKey) store.getKey("legacy-rsa", null);
        opaque(legacyRsa, "a known-policy pre-encryption RSA key");
        KeyInfo legacyInfo = info(legacyRsa);
        check(legacyInfo.getOrigin() == ORIGIN_UNKNOWN
                        && (legacyInfo.getPurposes() & (PURPOSE_SIGN | PURPOSE_DECRYPT)) == (PURPOSE_SIGN | PURPOSE_DECRYPT),
                "A known-policy pre-encryption RSA key gets Android's legacy authorization");

        // Another process's view: the same file read again from scratch.
        AndroidKeyStore.Store.useFileForTesting(file);
        check(verify("SHA256withRSA", source.getCertificate("rsa").getPublicKey(), DATA,
                        sign("SHA256withRSA", legacyRsa, DATA)),
                "A handle from before a reload still names the same upgraded key");

        // An unchanged file (same modification time and size) is not read again.
        byte[] good = Files.readAllBytes(file.toPath());
        FileTime modified = Files.getLastModifiedTime(file.toPath());
        byte[] garbage = new byte[good.length];
        Arrays.fill(garbage, (byte) 0x5a);
        Files.write(file.toPath(), garbage);
        Files.setLastModifiedTime(file.toPath(), modified);
        check(store.getKey("legacy-aes", null) != null && store.containsAlias("legacy-rsa"),
                "An unchanged store is served from the snapshot without being parsed");

        // A changed, unreadable store is moved aside (bytes kept) and an empty store continues.
        Files.setLastModifiedTime(file.toPath(), FileTime.fromMillis(modified.toMillis() + 60_000));
        check(Collections.list(store.aliases()).isEmpty() && !store.containsAlias("legacy-aes"),
                "KeyStore reads of an unreadable store return an empty store without throwing");
        File[] quarantined = siblings(file, ".gesher-keystore.unreadable-");
        check(quarantined.length == 1 && Arrays.equals(garbage, Files.readAllBytes(quarantined[0].toPath()))
                        && !file.exists(),
                "The unreadable store is kept unchanged under a quarantine name");
        store.deleteEntry("legacy-aes");
        KeyGenerator generator = KeyGenerator.getInstance("AES", "AndroidKeyStore");
        generator.init(new KeyGenParameterSpec.Builder("after-quarantine", PURPOSE_ENCRYPT)
                .setBlockModes(BLOCK_MODE_GCM).setEncryptionPaddings(ENCRYPTION_PADDING_NONE).build());
        generator.generateKey();
        AndroidKeyStore.Store.useFileForTesting(file);
        check(keyStore().containsAlias("after-quarantine"), "Keys can be created and persisted after a quarantine");
    }

    private static void abandonedTemporaries(File dir) throws Exception {
        File file = new File(dir, "temporaries/.gesher-keystore");
        Files.createDirectories(file.getParentFile().toPath());
        AndroidKeyStore.Store.useFileForTesting(file);
        KeyStore store = keyStore();
        store.setEntry("before-crash", new KeyStore.SecretKeyEntry(new SecretKeySpec(new byte[16], "AES")),
                new KeyProtection.Builder(PURPOSE_ENCRYPT).setBlockModes(BLOCK_MODE_GCM)
                        .setEncryptionPaddings(ENCRYPTION_PADDING_NONE).build());
        byte[] published = Files.readAllBytes(file.toPath());
        // A writer that died after writing part of its temporary file, before publishing it.
        File partial = new File(file.getParentFile(), ".gesher-keystore-4242.tmp");
        Files.write(partial.toPath(), Arrays.copyOf(published, published.length / 2));
        AndroidKeyStore.Store.useFileForTesting(file);
        check(keyStore().containsAlias("before-crash") && Arrays.equals(published, Files.readAllBytes(file.toPath())),
                "An unpublished temporary file does not replace the published store");
        keyStore().setEntry("after-crash", new KeyStore.SecretKeyEntry(new SecretKeySpec(new byte[32], "AES")),
                new KeyProtection.Builder(PURPOSE_DECRYPT).setBlockModes(BLOCK_MODE_GCM)
                        .setEncryptionPaddings(ENCRYPTION_PADDING_NONE).build());
        check(!partial.exists() && siblings(file, ".gesher-keystore-").length == 0,
                "The next writer removes abandoned temporary files under the lock");
        AndroidKeyStore.Store.useFileForTesting(file);
        Set<String> aliases = new HashSet<>(Collections.list(keyStore().aliases()));
        check(aliases.equals(Set.of("before-crash", "after-crash")), "Both writes are published");
    }

    // --- processes ---------------------------------------------------------------------

    private static void writer(File file, String prefix, int count) throws Exception {
        AndroidKeyStore.Store.useFileForTesting(file);
        KeyStore store = keyStore();
        SecureRandom random = new SecureRandom();
        for (int i = 0; i < count; i++) {
            byte[] raw = new byte[16];
            random.nextBytes(raw);
            store.setEntry(prefix + i, new KeyStore.SecretKeyEntry(new SecretKeySpec(raw, "AES")),
                    new KeyProtection.Builder(PURPOSE_ENCRYPT | PURPOSE_DECRYPT).setBlockModes(BLOCK_MODE_GCM)
                            .setEncryptionPaddings(ENCRYPTION_PADDING_NONE).build());
        }
    }

    private static void verifyWriters(File file, int count, List<String> prefixes) throws Exception {
        AndroidKeyStore.Store.useFileForTesting(file);
        Set<String> aliases = new HashSet<>(Collections.list(keyStore().aliases()));
        for (String prefix : prefixes) {
            for (int i = 0; i < count; i++) check(aliases.contains(prefix + i), "Lost concurrent write " + prefix + i);
        }
        check(aliases.size() == count * prefixes.size(), "Concurrent writers published exactly their entries");
        check(siblings(file, ".gesher-keystore-").length == 0, "Concurrent writers leave no temporary files");
        SecretKey key = (SecretKey) keyStore().getKey(prefixes.get(0) + "0", null);
        Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
        cipher.init(Cipher.ENCRYPT_MODE, key);
        check(cipher.doFinal(DATA).length == DATA.length + 16, "A concurrently written key is usable");
    }

    public static void main(String[] args) throws Exception {
        System.load(args[0]);
        System.setProperty("java.boot.class.path", new File(new File(args[0]).getParentFile(), "gesher-app.jar").getAbsolutePath());
        install();
        switch (args[1]) {
            case "contracts" -> {
                File dir = new File(args[2]);
                File pkcs12 = new File(args[3]);
                AndroidKeyStore.Store.useFileForTesting(new File(dir, ".gesher-keystore"));
                rsaSignatures();
                rsaEncryption();
                ecOperations();
                validity();
                imports(pkcs12);
                strongBox();
                symmetricOperations();
                usageCounts(dir);
                userAuthentication(pkcs12);
                // The same keys and authorizations after a restart (a fresh read of the file).
                AndroidKeyStore.Store.useFileForTesting(new File(dir, ".gesher-keystore"));
                KeyInfo restarted = info(keyStore().getKey("rsa-sign", null));
                check(Arrays.equals(restarted.getDigests(), new String[] {DIGEST_SHA256})
                                && restarted.getPurposes() == (PURPOSE_SIGN | PURPOSE_VERIFY),
                        "A restart reads back the stored RSA authorization");
                appProviders(pkcs12);
                legacyUpgrade(dir, pkcs12);
                unsupportedLegacyKey(dir, pkcs12);
                adoptedLegacyTemporary(dir, pkcs12);
                earlyKeysKeepHiddenEntries(dir, pkcs12);
                abandonedTemporaries(dir);
                System.out.println("AndroidKeyStoreContractTest passed: " + checks + " checks");
            }
            case "writer" -> writer(new File(args[2]), args[3], Integer.parseInt(args[4]));
            case "verify" -> {
                verifyWriters(new File(args[2]), Integer.parseInt(args[3]),
                        List.of(Arrays.copyOfRange(args, 4, args.length)));
                System.out.println("AndroidKeyStore concurrent writers passed: " + checks + " checks");
            }
            default -> throw new IllegalArgumentException(args[1]);
        }
    }
}
