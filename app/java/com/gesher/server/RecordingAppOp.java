/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.app.ActivityThread;
import android.app.AppOpsManager;
import android.content.Context;
import android.os.Binder;
import android.os.IBinder;
import android.os.Process;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.util.Log;

import com.android.internal.app.IAppOpsCallback;
import com.android.internal.app.IAppOpsService;

import java.util.function.BooleanSupplier;

/**
 * OP_RECORD_AUDIO for one started recorder of this app process (docs/appops.md
 * "Microphone"; compat/media/audio/record_op.h). Gesher captures in the app's own process,
 * so this stands in for audioserver's AudioPolicyService::startInput/stopInput
 * (ServiceUtilities startRecording/finishRecording through PermissionChecker) and its
 * OpRecordAudioMonitor:
 *
 * <ul>
 * <li>A start without RECORD_AUDIO, or whose op is MODE_ERRORED, is denied (a hard
 * denial: the recorder does not start).
 * <li>Otherwise the op is started. When it is not allowed (MODE_IGNORED, or MODE_FOREGROUND
 * while the UID is in the background) the start is a soft denial: the recorder runs and
 * captures silence.
 * <li>Mode changes, foreground changes included, mute or unmute the recorder. As
 * AudioPolicyService::setAppState_l starts recording on unsilencing and finishes it on
 * silencing, the op is active exactly while the recorder delivers real input: a recorder
 * whose start was not accepted starts the op once it is allowed, and AppOpsService pauses
 * and resumes an accepted start itself.
 * <li>{@link #finish} finishes the op. The process's death ends it through the client
 * token and the UID's process death.
 * </ul>
 */
public final class RecordingAppOp extends IAppOpsCallback.Stub {
    private static final String TAG = "RecordingAppOp";
    /** This process's AppOps client token for its recordings (AppOpsManager's client ID). */
    private static final IBinder sToken = new Binder();

    /** Where a session's muted state goes: the native capture stream. */
    public interface MuteSink {
        void muted(long cookie, boolean muted);
    }

    private final long mCookie;
    private final IAppOpsService mService;
    private final IBinder mToken;
    private final int mUid;
    private final String mPackage;
    private final BooleanSupplier mPermission;
    private final MuteSink mSink;
    // Guarded by this.
    private boolean mWatching, mStarted, mFinished;
    private Boolean mMuted;

    private RecordingAppOp(long cookie, IAppOpsService service, IBinder token, int uid,
            String packageName, BooleanSupplier permission, MuteSink sink) {
        mCookie = cookie;
        mService = service;
        mToken = token;
        mUid = uid;
        mPackage = packageName;
        mPermission = permission;
        mSink = sink;
    }

    /**
     * Called by the capture engine as a recorder starts (audio_record_jni.cc): the started
     * session, or null when the start is denied.
     */
    public static RecordingAppOp start(long cookie) {
        IBinder binder = ServiceManager.checkService(Context.APP_OPS_SERVICE);
        String packageName = ActivityThread.currentOpPackageName();
        if (binder == null || packageName == null) {
            Log.w(TAG, "no AppOps service or package: recording is denied");
            return null;
        }
        RecordingAppOp op = new RecordingAppOp(cookie, IAppOpsService.Stub.asInterface(binder),
                sToken, Process.myUid(), packageName, AudioService::recordAudioAllowed,
                RecordingAppOp::nativeSetMuted);
        return op.begin() ? op : null;
    }

    /** The muted state of the native stream {@code cookie}. */
    private static native void nativeSetMuted(long cookie, boolean muted);

    // These calls run with the app process's own identity: the op belongs to the app.
    synchronized boolean begin() {
        try {
            // PermissionChecker.checkPermissionForStartDataDeliveryFromDatasource: the
            // permission first, then the op's start.
            if (!mPermission.getAsBoolean()) {
                Log.w(TAG, mPackage + " does not hold RECORD_AUDIO: recording is denied");
                return false;
            }
            mService.startWatchingModeWithFlags(AppOpsManager.OP_RECORD_AUDIO, mPackage,
                    AppOpsManager.WATCH_FOREGROUND_CHANGES, this);
            mWatching = true;
            int mode = startOp();
            if (mode == AppOpsManager.MODE_ERRORED) {
                Log.w(TAG, "OP_RECORD_AUDIO is denied for " + mPackage);
                stopWatching();
                return false;
            }
            mStarted = mode == AppOpsManager.MODE_ALLOWED;
            report(!mStarted);
            return true;
        } catch (RemoteException | RuntimeException e) {
            Log.w(TAG, "starting OP_RECORD_AUDIO for " + mPackage + ": " + e);
            stopWatching();
            return false;
        }
    }

    private int startOp() throws RemoteException {
        return mService.startOperation(mToken, AppOpsManager.OP_RECORD_AUDIO, mUid, mPackage,
                null, false, false, "recording", false, AppOpsManager.ATTRIBUTION_FLAGS_NONE,
                AppOpsManager.ATTRIBUTION_CHAIN_ID_NONE).getOpMode();
    }

    private void report(boolean muted) {
        if (mMuted != null && mMuted == muted) return;
        mMuted = muted;
        mSink.muted(mCookie, muted);
    }

    /** OpRecordAudioMonitor: the op's mode decides whether the recorder is silenced. */
    @Override
    public synchronized void opChanged(int op, int uid, String packageName,
            String persistentDeviceId) {
        if (mFinished || uid != mUid) return;
        try {
            boolean allowed = mService.checkOperation(AppOpsManager.OP_RECORD_AUDIO, mUid,
                    mPackage) == AppOpsManager.MODE_ALLOWED;
            if (allowed && !mStarted) {
                mStarted = startOp() == AppOpsManager.MODE_ALLOWED;
                allowed = mStarted;
            }
            report(!allowed);
        } catch (RemoteException | RuntimeException e) {
            Log.w(TAG, "checking OP_RECORD_AUDIO for " + mPackage + ": " + e);
            report(true);
        }
    }

    /** The recorder stopped, failed or was released (audio_record_jni.cc). */
    public synchronized void finish() {
        if (mFinished) return;
        mFinished = true;
        stopWatching();
        if (!mStarted) return;
        try {
            mService.finishOperation(mToken, AppOpsManager.OP_RECORD_AUDIO, mUid, mPackage, null);
        } catch (RemoteException | RuntimeException e) {
            Log.w(TAG, "finishing OP_RECORD_AUDIO for " + mPackage + ": " + e);
        }
    }

    private void stopWatching() {
        if (!mWatching) return;
        mWatching = false;
        try {
            mService.stopWatchingMode(this);
        } catch (RemoteException | RuntimeException e) {
            Log.w(TAG, "stopping the OP_RECORD_AUDIO watch: " + e);
        }
    }
}
