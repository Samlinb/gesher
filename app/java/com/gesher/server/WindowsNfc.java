/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.nfc.NfcHost;

import java.nio.charset.StandardCharsets;

/**
 * The PC's contactless PC/SC readers for Android's NFC reader mode
 * (docs/decisions/0099-nfc-reader-mode-over-pcsc.md); the natives are
 * compat/devices/nfc/nfc_jni.cc.
 *
 * <p>A reader counts as the PC's NFC reader only when the user marked it so: a "+NAME" line,
 * NAME the exact PC/SC reader name, in the {@code nfc-readers} file in the desktop Gesher
 * directory (docs/devices.md, "NFC reader mode"), which gesher-app passes as
 * {@code GESHER_NFC_READERS} and the protected runtime's desktop resources snapshot carries.
 * The marking is the user's explicit approval: no reader name counts a reader, so a contact
 * slot or an unmarked reader is not counted, whatever card lies on it, and a contact-only
 * reader must not be marked. In an AppContainer the process does not call PC/SC: its
 * sessions go through the broker, whose host applies the markings the authority gives it.
 *
 * @hide
 */
public final class WindowsNfc {
    private static final String MARKINGS_ENV = "GESHER_NFC_READERS";
    private static final int MAX_MARKINGS = 4096;  // nfc_session.h's kMaxMarkingsText

    private WindowsNfc() {
    }

    /** The production backend of {@link android.nfc.NfcAdapter}. */
    public static final NfcHost.Backend BACKEND = new NfcHost.Backend() {
        @Override
        public boolean enabled() {
            return WindowsNfc.enabled();
        }

        @Override
        public NfcHost.Session open(int flags, int[] status) {
            return NativeSession.open(flags, status);
        }
    };

    /**
     * The user's reader markings: {@code GESHER_NFC_READERS} (gesher-app sets it from the
     * {@code nfc-readers} file in the desktop Gesher directory), else the {@code nfc-readers}
     * file in the protected runtime's desktop resources snapshot. Empty when the user marked
     * none or the text is too long; null when the file could not be read.
     */
    public static String markings() {
        String value = System.getenv(MARKINGS_ENV);
        if (value != null && !value.isEmpty()) return value.length() <= MAX_MARKINGS ? value : "";
        String desktop = System.getenv("GESHER_DESKTOP_RESOURCES");
        if (desktop == null || desktop.isEmpty()) return "";
        try (var input = java.nio.file.Files.newInputStream(
                java.nio.file.Path.of(desktop, "nfc-readers"),
                java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
            byte[] bytes = input.readNBytes(MAX_MARKINGS + 1);
            return bytes.length <= MAX_MARKINGS ? new String(bytes, StandardCharsets.UTF_8) : "";
        } catch (java.io.IOException | RuntimeException unavailable) {
            return null;
        }
    }

    /**
     * How many readers count as the PC's NFC readers now; 0 when the user marked no reader
     * as NFC (nothing is asked then) or the Smart Card service does not run (Windows stops
     * it while the PC has no reader); -1 when that cannot be known (the service refused, the
     * desktop host did not answer within a few seconds, or an application process, which
     * never calls PC/SC). The private system server's identity may not use the Smart Card
     * service: its count comes from the desktop-user host through binderd, a number only.
     * Never connects to a card.
     */
    public static int readerCount() {
        try {
            return nativeReaderCount(markings());
        } catch (UnsatisfiedLinkError e) {
            return -1;  // Not Gesher's runtime: no readers.
        }
    }

    /** Whether this process's sessions go through the broker (an AppContainer app). */
    public static boolean brokered() {
        try {
            return nativeBrokered();
        } catch (UnsatisfiedLinkError e) {
            return false;
        }
    }

    /**
     * NfcAdapter.isEnabled: a reader counted as NFC is present now. An AppContainer app
     * cannot ask the Smart Card service; there the adapter's existence (the reader the
     * system server found at the device's start) is all it knows.
     */
    static boolean enabled() {
        return brokered() || readerCount() > 0;
    }

    /** A reader-mode session over the natives; every call is serialized. */
    static final class NativeSession implements NfcHost.Session {
        private long mHandle;

        private NativeSession(long handle) {
            mHandle = handle;
        }

        static NativeSession open(int flags, int[] status) {
            try {
                long handle = nativeOpen(markings(), flags, status);
                return handle == 0 ? null : new NativeSession(handle);
            } catch (UnsatisfiedLinkError e) {
                if (status != null && status.length > 0) status[0] = NfcHost.BROKER_LOST;
                return null;
            }
        }

        @Override
        public synchronized int next(int timeoutMs, long[] found, Object[] bytes) {
            return mHandle == 0 ? NfcHost.BROKER_LOST : nativeNext(mHandle, timeoutMs, found, bytes);
        }

        @Override
        public synchronized byte[] transceive(long serial, byte[] command, int[] status) {
            if (mHandle == 0) {
                status[0] = NfcHost.REMOVED_CARD;
                return null;
            }
            return nativeTransceive(mHandle, serial, command, status);
        }

        @Override
        public synchronized int present(long serial) {
            return mHandle == 0 ? NfcHost.REMOVED_CARD : nativePresent(mHandle, serial);
        }

        @Override
        public synchronized void release(long serial) {
            if (mHandle != 0) nativeRelease(mHandle, serial);
        }

        @Override
        public synchronized void close() {
            if (mHandle != 0) nativeClose(mHandle);
            mHandle = 0;
        }
    }

    private static native int nativeReaderCount(String markings);
    private static native long nativeOpen(String markings, int flags, int[] status);
    private static native int nativeNext(long session, int timeoutMs, long[] found, Object[] bytes);
    private static native byte[] nativeTransceive(long session, long serial, byte[] command,
            int[] status);
    private static native int nativePresent(long session, long serial);
    private static native void nativeRelease(long session, long serial);
    private static native void nativeClose(long session);
    private static native boolean nativeBrokered();
}
