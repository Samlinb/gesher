/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.portablefixture;

import android.accounts.*;
import android.app.Activity;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.security.keystore.*;
import android.util.Log;
import java.io.*;
import java.security.*;
import java.util.Arrays;
import javax.crypto.*;
import javax.crypto.spec.GCMParameterSpec;

/** Synthetic data only. The source seeds; every later process must verify it. */
public final class TransferActivity extends Activity {
    private static final String TAG = "PortableTransfer";
    private static final Account ACCOUNT = new Account("portable-fixture", "com.gesher.portablefixture");
    private static final String PASSWORD = "Synthetic account password for portable CI";

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        new Thread(() -> {
            try {
                Log.i(TAG, "PortableTransfer code path: " + getApplicationInfo().sourceDir);
                SharedPreferences prefs = getSharedPreferences("transfer", MODE_PRIVATE);
                boolean seeded = prefs.getBoolean("seeded", false);
                if (!seeded) seed(prefs);
                verify();
                Log.i(TAG, seeded ? "VERIFY PASS: original AES/HMAC, authorizations, account password/token/data" :
                        "SEED PASS: original AES/HMAC and account created through public Android APIs");
            } catch (Exception | AssertionError failure) { Log.e(TAG, "FAIL", failure); }
            finally { runOnUiThread(this::finish); }
        }, "portable-transfer-fixture").start();
    }
    private static void require(boolean value, String message) { if (!value) throw new AssertionError(message); }
    private void seed(SharedPreferences prefs) throws Exception {
        byte[] message = new byte[32]; new SecureRandom().nextBytes(message);
        KeyGenerator aes = KeyGenerator.getInstance("AES", "AndroidKeyStore");
        aes.init(new KeyGenParameterSpec.Builder("portable-aes", KeyProperties.PURPOSE_ENCRYPT | KeyProperties.PURPOSE_DECRYPT)
                .setKeySize(128).setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE).build());
        SecretKey key = aes.generateKey();
        Cipher encrypt = Cipher.getInstance("AES/GCM/NoPadding"); encrypt.init(Cipher.ENCRYPT_MODE, key);
        byte[] ciphertext = encrypt.doFinal(message), iv = encrypt.getIV();
        KeyGenerator hmac = KeyGenerator.getInstance("HmacSHA256", "AndroidKeyStore");
        hmac.init(new KeyGenParameterSpec.Builder("portable-mac", KeyProperties.PURPOSE_SIGN | KeyProperties.PURPOSE_VERIFY).build());
        Mac mac = Mac.getInstance("HmacSHA256"); mac.init(hmac.generateKey());
        try (DataOutputStream out = new DataOutputStream(openFileOutput("known-outputs", MODE_PRIVATE))) {
            out.write(message); out.write(iv); out.write(ciphertext); out.write(mac.doFinal(message));
        }
        AccountManager manager = AccountManager.get(this);
        Bundle data = new Bundle(); data.putString("source", "actual-portable-fixture");
        require(manager.addAccountExplicitly(ACCOUNT, PASSWORD, data), "create original account");
        manager.setAuthToken(ACCOUNT, "fixture", "original-portable-token");
        require(prefs.edit().putBoolean("seeded", true).commit(), "persist original app state");
    }
    private void verify() throws Exception {
        byte[] message, iv, ciphertext, digest;
        try (DataInputStream in = new DataInputStream(openFileInput("known-outputs"))) {
            message = in.readNBytes(32); iv = in.readNBytes(12); ciphertext = in.readNBytes(48); digest = in.readNBytes(32);
            require(message.length == 32 && iv.length == 12 && ciphertext.length == 48 && digest.length == 32 && in.read() == -1,
                    "complete original app data");
        }
        KeyStore store = KeyStore.getInstance("AndroidKeyStore"); store.load(null);
        SecretKey aes = (SecretKey)store.getKey("portable-aes", null), hmac = (SecretKey)store.getKey("portable-mac", null);
        require(aes != null && hmac != null, "original software keys survived");
        KeyInfo info = (KeyInfo)SecretKeyFactory.getInstance("AES", "AndroidKeyStore").getKeySpec(aes, KeyInfo.class);
        require(info.getKeySize() == 128 && Arrays.equals(info.getBlockModes(), new String[]{KeyProperties.BLOCK_MODE_GCM}),
                "original key authorization survived");
        try { Cipher.getInstance("AES/CBC/NoPadding").init(Cipher.ENCRYPT_MODE, aes); throw new AssertionError("GCM key accepted CBC"); }
        catch (InvalidKeyException expected) { }
        Cipher decrypt = Cipher.getInstance("AES/GCM/NoPadding"); decrypt.init(Cipher.DECRYPT_MODE, aes, new GCMParameterSpec(128, iv));
        require(Arrays.equals(message, decrypt.doFinal(ciphertext)), "decrypt original ciphertext");
        Mac mac = Mac.getInstance("HmacSHA256"); mac.init(hmac);
        require(Arrays.equals(digest, mac.doFinal(message)), "same original HMAC key");
        AccountManager manager = AccountManager.get(this);
        require(Arrays.asList(manager.getAccountsByType(ACCOUNT.type)).contains(ACCOUNT), "original account present");
        require(PASSWORD.equals(manager.getPassword(ACCOUNT)), "original account password");
        require("original-portable-token".equals(manager.peekAuthToken(ACCOUNT, "fixture")), "original auth token");
        require("actual-portable-fixture".equals(manager.getUserData(ACCOUNT, "source")), "original account metadata");
    }
}
