/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.Manifest;
import android.content.pm.PackageManager;

import java.util.HashMap;
import java.util.Map;
import java.util.UUID;

/**
 * Admission of a broker-authenticated NFC reader-mode session
 * (docs/decisions/0099-nfc-reader-mode-over-pcsc.md). binderd supplies the uid and the
 * installation of the authenticated app process; the session may start, and continues,
 * only while that installation is current, holds android.permission.NFC and owns the top
 * resumed activity, as Android's NFC service polls only for the resumed activity that
 * enabled reader mode. The desktop host adds that this process's window is Windows'
 * foreground window (it sees it; this AppContainer cannot open the app's process). A
 * refused check ends the session; the desktop host then releases the card.
 *
 * <p>Each refusal is logged with the condition that failed, the uid and the pids involved,
 * once per condition and uid a minute (reader mode asks again every second); nothing about
 * a card is known here.
 */
final class ProtectedNfcPolicy {
    private static final long LOG_INTERVAL_MS = 60_000;

    private final PackageManagerService mPm;
    private final ActivityTaskManagerService mAtm;
    // Only the private capture server thread reads and writes these.
    private final Map<Long, ApkPackage> mSessions = new HashMap<>();
    private final Map<String, Long> mLogged = new HashMap<>();

    ProtectedNfcPolicy(PackageManagerService pm, ActivityTaskManagerService atm) {
        mPm = pm;
        mAtm = atm;
    }

    /** Whether {@code kind} is one of the NFC policy questions. */
    static boolean handles(int kind) {
        return kind == Zygote.CapturePolicy.NFC_START || kind == Zygote.CapturePolicy.NFC_CHECK
                || kind == Zygote.CapturePolicy.NFC_FINISH;
    }

    boolean allowed(int uid, int kind, long high, long low, long session) {
        if (kind == Zygote.CapturePolicy.NFC_START) {
            if (session == 0 || mSessions.containsKey(session)) {
                return refuse(uid, "start: the session id is missing or already in use");
            }
            String installation = new UUID(high, low).toString();
            for (ApkPackage pkg : mPm.packages()) {
                if (pkg.uid() != uid || !installation.equals(pkg.enabledStateOwner())) continue;
                String failed = failedCondition(pkg, uid);
                if (failed != null) return refuse(uid, "start: " + failed);
                mSessions.put(session, pkg);
                note(uid, "start: allowed for " + pkg.packageName);
                return true;
            }
            return refuse(uid, "start: no current installation " + installation + " with this uid");
        }
        ApkPackage pkg = mSessions.get(session);
        if (pkg == null || pkg.uid() != uid) {
            return kind == Zygote.CapturePolicy.NFC_FINISH ? false
                    : refuse(uid, "check: no such session for this uid");
        }
        if (kind == Zygote.CapturePolicy.NFC_CHECK) {
            String failed = failedCondition(pkg, uid);
            if (failed == null) return true;
            mSessions.remove(session);
            return refuse(uid, "check: " + failed);
        }
        mSessions.remove(session);
        return kind == Zygote.CapturePolicy.NFC_FINISH;
    }

    /** The capture policy channel closed: every session ends. */
    void reset() {
        mSessions.clear();
    }

    /** The first condition {@code pkg} fails for reader mode now, or null. */
    private String failedCondition(ApkPackage pkg, int uid) {
        if (mPm.get(pkg.packageName) != pkg) return "the package is no longer the installed one";
        if (mPm.isRemovalPending(pkg.packageName)) return "the package is being removed";
        if (mPm.checkUidPermission(Manifest.permission.NFC, uid)
                != PackageManager.PERMISSION_GRANTED) {
            return "android.permission.NFC is not granted (declared in the manifest?)";
        }
        int top = mAtm.topResumedUid();
        if (top != uid) return "not the top resumed activity (top uid " + top + ")";
        // The Windows foreground window is checked by the desktop host, which sees
        // it and knows the exact requesting process; this AppContainer may not open
        // another container's process (WindowsHost.foregroundProcess is null here).
        return null;
    }

    private boolean refuse(int uid, String reason) {
        note(uid, "refused: " + reason);
        return false;
    }

    private void note(int uid, String message) {
        String key = uid + " " + message;
        long now = android.os.SystemClock.elapsedRealtime();
        Long last = mLogged.get(key);
        if (last != null && now - last < LOG_INTERVAL_MS) return;
        if (mLogged.size() > 256) mLogged.clear();
        mLogged.put(key, now);
        // logcat (system_server.logcat), where the runtime's other NFC lines go;
        // SystemServer.log writes to system_server.log instead.
        android.util.Log.i("Nfc", "uid " + uid + " " + message);
    }
}
