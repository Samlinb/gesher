/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package android.nfc;

import android.app.Activity;
import android.app.ActivityThread;
import android.app.PendingIntent;
import android.content.Context;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.util.Log;

/**
 * NFC reader mode over the PC's contactless PC/SC reader
 * (docs/decisions/0099-nfc-reader-mode-over-pcsc.md).
 *
 * <p>An adapter exists only on a PC whose system server found a reader the user marked as
 * the PC's contactless reader (the {@code nfc-readers} file) when the device started: then
 * PackageManager reports {@code android.hardware.nfc}. Elsewhere
 * {@link #getDefaultAdapter(Context)} is null, Android's answer for a device without NFC.
 * Reader mode and foreground dispatch deliver ISO-DEP cards as {@code IsoDep} tags while
 * the activity that enabled them is resumed. Card emulation, Android Beam, NDEF tags and
 * the other technologies are not available.
 */
public final class NfcAdapter {
    public static final String ACTION_TECH_DISCOVERED = "android.nfc.action.TECH_DISCOVERED";
    public static final String ACTION_TAG_DISCOVERED = "android.nfc.action.TAG_DISCOVERED";
    public static final String ACTION_NDEF_DISCOVERED = "android.nfc.action.NDEF_DISCOVERED";
    public static final String ACTION_ADAPTER_STATE_CHANGED = "android.nfc.action.ADAPTER_STATE_CHANGED";
    public static final String EXTRA_TAG = "android.nfc.extra.TAG";
    public static final String EXTRA_ID = "android.nfc.extra.ID";
    public static final String EXTRA_NDEF_MESSAGES = "android.nfc.extra.NDEF_MESSAGES";
    public static final String EXTRA_ADAPTER_STATE = "android.nfc.extra.ADAPTER_STATE";
    public static final String EXTRA_READER_PRESENCE_CHECK_DELAY = "presence";

    public static final int STATE_OFF = 1;
    public static final int STATE_TURNING_ON = 2;
    public static final int STATE_ON = 3;
    public static final int STATE_TURNING_OFF = 4;

    public static final int FLAG_READER_NFC_A = 0x1;
    public static final int FLAG_READER_NFC_B = 0x2;
    public static final int FLAG_READER_NFC_F = 0x4;
    public static final int FLAG_READER_NFC_V = 0x8;
    public static final int FLAG_READER_NFC_BARCODE = 0x10;
    public static final int FLAG_READER_SKIP_NDEF_CHECK = 0x80;
    public static final int FLAG_READER_NO_PLATFORM_SOUNDS = 0x100;

    public interface ReaderCallback {
        void onTagDiscovered(Tag tag);
    }

    public interface OnNdefPushCompleteCallback {
        void onNdefPushComplete(NfcEvent event);
    }

    public interface CreateNdefMessageCallback {
        NdefMessage createNdefMessage(NfcEvent event);
    }

    public interface CreateBeamUrisCallback {
        android.net.Uri[] createBeamUris(NfcEvent event);
    }

    private static NfcAdapter sDefault;  // guarded by NfcAdapter.class

    private final Context mContext;
    private final NfcHost mHost;

    /** @hide An adapter over {@code backend}: the production one, or a test's own. */
    public NfcAdapter(Context context, NfcHost.Backend backend) {
        if (backend == null) throw new NullPointerException("backend");
        mContext = context;
        mHost = new NfcHost(backend);
    }

    /**
     * The adapter, or null when the device has no NFC: no reader counted as NFC was found
     * when the device started ({@code android.hardware.nfc} is not reported).
     */
    public static NfcAdapter getDefaultAdapter(Context context) {
        if (context == null) throw new IllegalArgumentException("context cannot be null");
        Context application = context;
        try {
            Context app = context.getApplicationContext();
            if (app != null) application = app;
        } catch (RuntimeException e) {
            // A context without a base (a test's wrapper): ask the one given.
        }
        if (!hasNfcFeature(application)) return null;
        synchronized (NfcAdapter.class) {
            if (sDefault == null) {
                sDefault = new NfcAdapter(application, com.gesher.server.WindowsNfc.BACKEND);
            }
            return sDefault;
        }
    }

    @Deprecated
    public static NfcAdapter getDefaultAdapter() {
        Log.w(NfcHost.TAG, "WARNING: NfcAdapter.getDefaultAdapter() is deprecated, use "
                + "NfcAdapter.getDefaultAdapter(Context) instead");
        Context application;
        try {
            application = ActivityThread.currentApplication();
        } catch (RuntimeException | LinkageError e) {
            application = null;
        }
        return application == null ? null : getDefaultAdapter(application);
    }

    private static boolean hasNfcFeature(Context context) {
        try {
            PackageManager pm = context.getPackageManager();
            return pm != null && pm.hasSystemFeature(PackageManager.FEATURE_NFC);
        } catch (RuntimeException e) {
            return false;
        }
    }

    /** @hide */
    public Context getContext() {
        return mContext;
    }

    /** Whether a reader counted as NFC is there now (Gesher has no NFC switch of its own). */
    public boolean isEnabled() {
        return mHost.enabled();
    }

    /**
     * Polls for tags while {@code activity} is resumed and delivers each new one to
     * {@code callback} on a background thread. {@code FLAG_READER_NFC_A} or
     * {@code _NFC_B} selects the ISO-DEP cards the reader can present; NFC-F, NFC-V and
     * barcode tags are not found.
     */
    public void enableReaderMode(Activity activity, ReaderCallback callback, int flags,
            Bundle extras) {
        if (activity == null) throw new NullPointerException("activity cannot be null");
        NfcHost.enforceNfc(activity);
        mHost.enableReaderMode(activity, callback, flags, extras);
    }

    public void disableReaderMode(Activity activity) {
        if (activity == null) throw new NullPointerException("activity cannot be null");
        mHost.disableReaderMode(activity);
    }

    /**
     * Delivers tags to {@code intent} while {@code activity} is resumed: an
     * ACTION_TECH_DISCOVERED intent when one of {@code techLists} matches the tag, else
     * ACTION_TAG_DISCOVERED when {@code filters} accept it (or none is given).
     */
    public void enableForegroundDispatch(Activity activity, PendingIntent intent,
            IntentFilter[] filters, String[][] techLists) {
        if (activity == null || intent == null) throw new NullPointerException();
        if (!activity.isResumed()) {
            throw new IllegalStateException("Foreground dispatch can only be enabled "
                    + "when your activity is resumed");
        }
        NfcHost.enforceNfc(activity);
        mHost.enableForegroundDispatch(activity, intent, filters, techLists);
    }

    public void disableForegroundDispatch(Activity activity) {
        if (activity == null) throw new NullPointerException();
        if (!activity.isResumed()) {
            throw new IllegalStateException("You must disable foreground dispatching "
                    + "while your activity is still resumed");
        }
        mHost.disableForegroundDispatch(activity);
    }

    public void setNdefPushMessage(NdefMessage message, Activity activity, Activity... activities) {}

    public void setNdefPushMessageCallback(CreateNdefMessageCallback callback, Activity activity, Activity... activities) {}

    public void setOnNdefPushCompleteCallback(OnNdefPushCompleteCallback callback, Activity activity, Activity... activities) {}
}
