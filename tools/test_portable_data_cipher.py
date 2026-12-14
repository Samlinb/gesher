#!/usr/bin/env python3
"""Check the Windows primitive and independent Java crypto interoperability."""
import argparse
from pathlib import Path
import subprocess
import tempfile

JAVA = r'''
import java.nio.*;
import java.nio.file.*;
import java.util.*;
import java.nio.charset.StandardCharsets;
import javax.crypto.*;
import javax.crypto.spec.*;
public class PortableCipherInterop {
  static byte[] transform(boolean encrypt, byte[] header, byte[] frame, byte[] input) throws Exception {
    byte[] salt = Arrays.copyOfRange(header, 24, 56);
    var spec = new PBEKeySpec("Portable test password".toCharArray(), salt, 600000, 256);
    byte[] master;
    try { master = SecretKeyFactory.getInstance("PBKDF2WithHmacSHA256").generateSecret(spec).getEncoded(); }
    finally { spec.clearPassword(); }
    Mac hmac = Mac.getInstance("HmacSHA256"); hmac.init(new SecretKeySpec(master, "HmacSHA256"));
    hmac.update("Gesher portable data snapshot key v2".getBytes(StandardCharsets.US_ASCII));
    byte[] key = hmac.doFinal(Arrays.copyOfRange(header, 64, 96)); Arrays.fill(master, (byte)0);
    byte[] nonce = new byte[12]; System.arraycopy(header, 56, nonce, 0, 8); System.arraycopy(frame, 0, nonce, 8, 4);
    Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
    cipher.init(encrypt ? Cipher.ENCRYPT_MODE : Cipher.DECRYPT_MODE, new SecretKeySpec(key, "AES"), new GCMParameterSpec(128, nonce));
    Arrays.fill(key, (byte)0); cipher.updateAAD(header); cipher.updateAAD(frame);
    return cipher.doFinal(input);
  }
  public static void main(String[] args) throws Exception {
    Path root = Path.of(args[0]); byte[] bytes = Files.readAllBytes(root.resolve("native.enc"));
    byte[] header = Arrays.copyOf(bytes, 96); int at = 96, sequence = 0;
    var plain = new java.io.ByteArrayOutputStream();
    while (true) {
      byte[] frame = Arrays.copyOfRange(bytes, at, at + 12); at += 12;
      ByteBuffer fields = ByteBuffer.wrap(frame).order(ByteOrder.LITTLE_ENDIAN);
      if (fields.getInt() != sequence++) throw new AssertionError("sequence");
      int length = fields.getInt(), end = fields.getInt();
      byte[] block = Arrays.copyOfRange(bytes, at, at + length + 16); at += length + 16;
      plain.write(transform(false, header, frame, block));
      if (end == 1) break;
    }
    if (at != bytes.length || !Arrays.equals(plain.toByteArray(), Files.readAllBytes(root.resolve("plain.bin")))) throw new AssertionError("CNG/Java mismatch");
    // Use a fresh salt/nonce, never reuse the native envelope's key/nonce pair.
    var random = new java.security.SecureRandom(); byte[] fresh = new byte[72]; random.nextBytes(fresh);
    System.arraycopy(fresh, 0, header, 24, 72);
    var result = new java.io.ByteArrayOutputStream(); result.write(header);
    byte[] source = plain.toByteArray(); int offset = 0; sequence = 0;
    while (true) {
      int length = Math.min(1048576, source.length - offset);
      byte[] frame = ByteBuffer.allocate(12).order(ByteOrder.LITTLE_ENDIAN).putInt(sequence++).putInt(length).putInt(length == 0 ? 1 : 0).array();
      result.write(frame); result.write(transform(true, header, frame, Arrays.copyOfRange(source, offset, offset + length)));
      offset += length; if (length == 0) break;
    }
    Files.write(root.resolve("java.enc"), result.toByteArray());
    System.out.println("PASS: independent Java PBKDF2/AES-GCM verified native bytes");
  }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fixture', type=Path, required=True)
    parser.add_argument('--java-home', type=Path, required=True)
    args = parser.parse_args()
    fixture = args.fixture.resolve()
    with tempfile.TemporaryDirectory(prefix='gesher-portable-cipher-') as temporary:
        root = Path(temporary)
        subprocess.run([str(fixture), str(root)], check=True)
        source = root / 'PortableCipherInterop.java'
        source.write_text(JAVA, encoding='utf-8')
        subprocess.run([str(args.java_home / 'bin/javac.exe'), str(source)], check=True)
        subprocess.run([str(args.java_home / 'bin/java.exe'), '-cp', str(root), 'PortableCipherInterop', str(root)], check=True)
        subprocess.run([str(fixture), str(root), 'verify-java'], check=True)


if __name__ == '__main__':
    main()
