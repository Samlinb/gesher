package com.gesher.tests;

import javax.crypto.Cipher;
import javax.crypto.spec.GCMParameterSpec;
import javax.crypto.spec.SecretKeySpec;
import java.util.Arrays;
import java.security.SecureRandom;

/** Isolated Linux serialization fixture. It provides no Windows protection evidence. */
public final class ProtectionFixture {
    public static byte[] crypt(byte[] input, boolean protect) throws Exception {
        byte[] nonce = protect ? new byte[12] : Arrays.copyOf(input, 12);
        if (protect) new SecureRandom().nextBytes(nonce);
        Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
        cipher.init(protect ? Cipher.ENCRYPT_MODE : Cipher.DECRYPT_MODE,
                new SecretKeySpec(new byte[16], "AES"), new GCMParameterSpec(128, nonce));
        byte[] body = cipher.doFinal(protect ? input : Arrays.copyOfRange(input, 12, input.length));
        if (!protect) return body;
        byte[] output = Arrays.copyOf(nonce, nonce.length + body.length);
        System.arraycopy(body, 0, output, nonce.length, body.length);
        return output;
    }
}
