/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package android.nfc;

import android.app.Activity;
import android.app.Application;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.nfc.tech.TagTechnology;
import android.os.Bundle;
import android.util.Log;

import java.lang.ref.WeakReference;
import java.util.Arrays;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.Map;

/**
 * Gesher's link between android.nfc and the PC's contactless reader
 * (docs/decisions/0099-nfc-reader-mode-over-pcsc.md): the NFC permission as Android's NFC
 * service checks it; reader mode and foreground dispatch for the resumed activity that
 * enabled them, as Android's NfcActivityManager does (polling stops when it pauses and
 * starts again when it resumes); and the tags a session delivers. A session holds one tag:
 * after delivering it, Gesher only checks that the card is still in the field, and polls
 * again once it left, as Android does.
 *
 * <p>What reader mode runs on is a {@link Backend}: {@code com.gesher.server.WindowsNfc} in
 * production. Tests construct an adapter over their own backend; nothing selects a
 * synthetic backend at run time.
 *
 * @hide
 */
public final class NfcHost {
    static final String TAG = "Nfc";

    // Results: pcsc.h's SCARD_* codes and nfc_session.h's HRESULTs.
    public static final int SUCCESS = 0;
    public static final int INVALID_PARAMETER = 0x80100004;
    public static final int TIMEOUT = 0x8010000A;
    public static final int NO_SMARTCARD = 0x8010000C;
    public static final int RESET_CARD = 0x80100068;
    public static final int REMOVED_CARD = 0x80100069;
    public static final int NO_READERS = 0x8010002E;
    public static final int ACCESS_DENIED = 0x80070005;
    public static final int BROKER_LOST = 0x8007006D;

    /**
     * nfc_refusal.h's reasons (0x80040A01..0x80040A09), why the broker refused or
     * ended a session (e.g. 0x80040A09: the app's window is not the foreground).
     */
    public static boolean isRefusal(int status) {
        return status >= 0x80040A01 && status <= 0x80040A09;
    }

    // nfc_reader.h's CardType for the tags a session delivers.
    public static final int CARD_ISO_DEP = 1;
    public static final int CARD_CALYPSO = 3;

    /** IsoDep's limit without extended-length APDUs (nfc_reader.h's kMaxTransceiveLength). */
    public static final int MAX_TRANSCEIVE_LENGTH = 261;

    private static final int POLL_MS = 250;
    private static final int RETRY_MS = 1000;
    // NfcAdapter.EXTRA_READER_PRESENCE_CHECK_DELAY when the app gives none: Android's
    // NFC service's default.
    private static final int DEFAULT_PRESENCE_CHECK_MS = 125;

    /** What reader mode runs on. */
    public interface Backend {
        /** NfcAdapter.isEnabled: a reader counted as NFC is there. */
        boolean enabled();

        /** A session for NfcAdapter.FLAG_READER_* {@code flags}, or null with status[0]. */
        Session open(int flags, int[] status);
    }

    /** One reader-mode session (nfc_session.h's Session). */
    public interface Session {
        /** found[0] = serial, found[1] = card type; bytes[0] = id, bytes[1] = historical. */
        int next(int timeoutMs, long[] found, Object[] bytes);

        byte[] transceive(long serial, byte[] command, int[] status);

        int present(long serial);

        void release(long serial);

        void close();
    }

    private final Backend mBackend;
    private final Object mLock = new Object();
    // Guarded by mLock.
    private final Map<Activity, State> mStates = new IdentityHashMap<>();
    private final Map<Application, Boolean> mWatched = new IdentityHashMap<>();
    private Poller mPoller;

    NfcHost(Backend backend) {
        mBackend = backend;
    }

    boolean enabled() {
        try {
            return mBackend.enabled();
        } catch (RuntimeException e) {
            Log.w(TAG, "NFC state unknown: " + e);
            return false;
        }
    }

    // --- permissions ----------------------------------------------------------------------

    /** The NFC permission, as Android's NFC service enforces it for reader mode and tags. */
    static void enforceNfc(Context context) {
        if (context == null) return;  // A bare runtime or a test without an app.
        int granted;
        try {
            granted = context.checkSelfPermission(android.Manifest.permission.NFC);
        } catch (RuntimeException e) {
            granted = PackageManager.PERMISSION_DENIED;
        }
        if (granted != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("NFC permission required");
        }
    }

    // --- the resumed activity's reader mode and foreground dispatch ------------------------

    private static final class State {
        NfcAdapter.ReaderCallback callback;
        int flags;
        Bundle extras;
        PendingIntent dispatch;
        IntentFilter[] filters;
        String[][] techLists;
        boolean resumed;

        boolean wantsTags() {
            return callback != null || dispatch != null;
        }
    }

    void enableReaderMode(Activity activity, NfcAdapter.ReaderCallback callback, int flags,
            Bundle extras) {
        synchronized (mLock) {
            State state = state(activity);
            state.callback = callback;
            state.flags = flags;
            state.extras = extras;
            update();
        }
    }

    void disableReaderMode(Activity activity) {
        synchronized (mLock) {
            State state = mStates.get(activity);
            if (state == null) return;
            state.callback = null;
            state.flags = 0;
            state.extras = null;
            forget(activity, state);
            update();
        }
    }

    void enableForegroundDispatch(Activity activity, PendingIntent intent, IntentFilter[] filters,
            String[][] techLists) {
        synchronized (mLock) {
            State state = state(activity);
            state.dispatch = intent;
            state.filters = filters == null ? null : filters.clone();
            state.techLists = techLists == null || techLists.length == 0 ? null : techLists.clone();
            update();
        }
    }

    void disableForegroundDispatch(Activity activity) {
        synchronized (mLock) {
            State state = mStates.get(activity);
            if (state == null) return;
            state.dispatch = null;
            state.filters = null;
            state.techLists = null;
            forget(activity, state);
            update();
        }
    }

    private State state(Activity activity) {
        State state = mStates.get(activity);
        if (state == null) {
            state = new State();
            state.resumed = resumed(activity);
            mStates.put(activity, state);
            watch(activity);
        }
        return state;
    }

    private void forget(Activity activity, State state) {
        if (!state.wantsTags()) mStates.remove(activity);
    }

    private static boolean resumed(Activity activity) {
        try {
            return activity.isResumed();
        } catch (RuntimeException | LinkageError e) {
            return false;
        }
    }

    private void watch(Activity activity) {
        Application application = activity.getApplication();
        if (application == null || mWatched.containsKey(application)) return;
        mWatched.put(application, Boolean.TRUE);
        application.registerActivityLifecycleCallbacks(new Application.ActivityLifecycleCallbacks() {
            @Override
            public void onActivityResumed(Activity a) {
                resumedChanged(a, true);
            }

            @Override
            public void onActivityPaused(Activity a) {
                resumedChanged(a, false);
            }

            @Override
            public void onActivityDestroyed(Activity a) {
                synchronized (mLock) {
                    if (mStates.remove(a) != null) update();
                }
            }

            @Override
            public void onActivityCreated(Activity a, Bundle saved) {
            }

            @Override
            public void onActivityStarted(Activity a) {
            }

            @Override
            public void onActivityStopped(Activity a) {
            }

            @Override
            public void onActivitySaveInstanceState(Activity a, Bundle out) {
            }
        });
    }

    private void resumedChanged(Activity activity, boolean resumed) {
        synchronized (mLock) {
            State state = mStates.get(activity);
            if (state == null) return;
            state.resumed = resumed;
            // Android ends foreground dispatch when its activity pauses.
            if (!resumed && state.dispatch != null) {
                state.dispatch = null;
                state.filters = null;
                state.techLists = null;
                forget(activity, state);
            }
            update();
        }
    }

    /** Polls for the resumed activity that wants tags, with its flags; or stops. */
    private void update() {
        Activity target = null;
        State chosen = null;
        for (Map.Entry<Activity, State> entry : mStates.entrySet()) {
            if (entry.getValue().resumed && entry.getValue().wantsTags()) {
                target = entry.getKey();
                chosen = entry.getValue();
                break;
            }
        }
        int flags = 0;
        int presence = DEFAULT_PRESENCE_CHECK_MS;
        if (chosen != null) {
            // Reader mode takes the activity's polling; foreground dispatch polls as the
            // NFC service does by default (both ISO-DEP types here).
            flags = chosen.callback != null ? chosen.flags
                    : NfcAdapter.FLAG_READER_NFC_A | NfcAdapter.FLAG_READER_NFC_B;
            if (chosen.callback != null && chosen.extras != null) {
                int delay = chosen.extras.getInt(NfcAdapter.EXTRA_READER_PRESENCE_CHECK_DELAY, 0);
                if (delay > 0) presence = delay;
            }
        }
        Poller current = mPoller;
        if (current != null && current.activity == target && current.flags == flags
                && current.presenceMs == presence) {
            return;
        }
        if (current != null) {
            current.stop();
            mPoller = null;
        }
        if (target != null) {
            mPoller = new Poller(target, flags, presence);
            mPoller.start();
        }
    }

    private State snapshot(Activity activity) {
        synchronized (mLock) {
            State state = mStates.get(activity);
            if (state == null || !state.resumed) return null;
            State copy = new State();
            copy.callback = state.callback;
            copy.dispatch = state.dispatch;
            copy.filters = state.filters;
            copy.techLists = state.techLists;
            return copy;
        }
    }

    // --- tags -----------------------------------------------------------------------------

    /** What a Tag needs from the session that delivered it. */
    interface Owner {
        int present(long serial);

        byte[] transceive(long serial, byte[] command, int[] status);
    }

    // Live pollers by generation, so a Tag parceled within this process (a foreground
    // dispatch intent) finds its session again. Guarded by itself.
    private static final Map<Long, WeakReference<Owner>> sOwners = new HashMap<>();
    private static long sGeneration;

    static Owner owner(long generation) {
        synchronized (sOwners) {
            WeakReference<Owner> owner = sOwners.get(generation);
            return owner == null ? null : owner.get();
        }
    }

    private final class Poller implements Runnable, Owner {
        final Activity activity;
        final int flags;
        final int presenceMs;
        final long generation;
        private volatile boolean mStopped;
        private Thread mThread;
        // The last failure logged: a retry every second logs a status only when it changes.
        private int mLogged = SUCCESS;
        private Session mSession;  // guarded by this

        Poller(Activity activity, int flags, int presenceMs) {
            this.activity = activity;
            this.flags = flags;
            this.presenceMs = presenceMs;
            synchronized (sOwners) {
                generation = ++sGeneration;
                sOwners.put(generation, new WeakReference<>(this));
            }
        }

        void start() {
            mThread = new Thread(this, "NfcReaderMode");
            mThread.setDaemon(true);
            mThread.start();
        }

        /**
         * Its tags are lost at once; the polling thread ends the session within one poll
         * or presence check, which releases the card (reset when held exclusively). The
         * caller (an activity's pause, on the main thread) never waits for the reader.
         */
        void stop() {
            mStopped = true;
            synchronized (sOwners) {
                sOwners.remove(generation);
            }
        }

        @Override
        public void run() {
            while (!mStopped) {
                int[] status = new int[1];
                Session session;
                try {
                    session = mBackend.open(flags, status);
                } catch (RuntimeException e) {
                    Log.w(TAG, "Reader mode not started: " + e);
                    session = null;
                }
                if (session == null) {
                    logOnce("Reader mode not started", status[0]);
                    if (!pause(RETRY_MS)) return;
                    continue;
                }
                synchronized (this) {
                    if (mStopped) {
                        session.close();
                        return;
                    }
                    mSession = session;
                }
                poll(session);
                synchronized (this) {
                    if (mSession == session) mSession = null;
                }
                session.close();
                if (!pause(RETRY_MS)) return;
            }
        }

        private void poll(Session session) {
            while (!mStopped) {
                long[] found = new long[2];
                Object[] bytes = new Object[2];
                int rc = session.next(POLL_MS, found, bytes);
                if (rc == TIMEOUT || rc == NO_READERS) continue;
                if (rc != SUCCESS) {
                    // The broker refused or went away, or the Smart Card service stopped:
                    // start a new session later, if this activity still wants tags.
                    logOnce("Reader mode interrupted", rc);
                    return;
                }
                mLogged = SUCCESS;
                long serial = found[0];
                int type = (int) found[1];
                byte[] historical = type == CARD_ISO_DEP ? (byte[]) bytes[1] : null;
                Tag tag = new Tag((byte[]) bytes[0], new int[] {TagTechnology.ISO_DEP}, serial,
                        historical, generation, this);
                deliver(tag);
                // The card stays this session's tag until it leaves the field.
                while (!mStopped && session.present(serial) == SUCCESS) {
                    if (!pause(presenceMs)) return;
                }
            }
        }

        private void deliver(Tag tag) {
            State state = snapshot(activity);
            if (state == null || mStopped) return;
            if (state.callback != null) {
                try {
                    state.callback.onTagDiscovered(tag);
                } catch (RuntimeException e) {
                    // As a binder thread would: logged, the process goes on.
                    Log.e(TAG, "ReaderCallback.onTagDiscovered threw", e);
                }
            } else if (state.dispatch != null) {
                dispatch(state, tag);
            }
        }

        // NfcDispatcher's foreground override: TECH_DISCOVERED when a tech list matches,
        // else TAG_DISCOVERED when the filters accept it (or none was given). This
        // session finds no NDEF message, so NDEF_DISCOVERED is never sent.
        private void dispatch(State state, Tag tag) {
            Intent intent = new Intent();
            intent.putExtra(NfcAdapter.EXTRA_TAG, tag);
            intent.putExtra(NfcAdapter.EXTRA_ID, tag.getId());
            boolean send = false;
            if (techMatch(tag, state.techLists)) {
                intent.setAction(NfcAdapter.ACTION_TECH_DISCOVERED);
                send = true;
            } else {
                intent.setAction(NfcAdapter.ACTION_TAG_DISCOVERED);
                send = filterMatch(intent, state.filters, state.techLists != null);
            }
            if (!send) return;
            try {
                state.dispatch.send(activity, Activity.RESULT_OK, intent);
            } catch (PendingIntent.CanceledException e) {
                Log.w(TAG, "Foreground dispatch intent was cancelled");
            }
        }

        @Override
        public int present(long serial) {
            Session session;
            synchronized (this) {
                session = mStopped ? null : mSession;
            }
            return session == null ? REMOVED_CARD : session.present(serial);
        }

        @Override
        public byte[] transceive(long serial, byte[] command, int[] status) {
            Session session;
            synchronized (this) {
                session = mStopped ? null : mSession;
            }
            if (session == null) {
                status[0] = REMOVED_CARD;
                return null;
            }
            return session.transceive(serial, command, status);
        }

        private void logOnce(String what, int status) {
            if (status == mLogged) return;
            mLogged = status;
            Log.i(TAG, what + ": 0x" + Integer.toHexString(status));
        }

        private boolean pause(int ms) {
            try {
                Thread.sleep(ms);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return false;
            }
            return !mStopped;
        }
    }

    static boolean techMatch(Tag tag, String[][] techLists) {
        if (techLists == null) return false;
        String[] techs = tag.getTechList();
        for (String[] list : techLists) {
            if (list == null || list.length == 0) continue;
            boolean all = true;
            for (String tech : list) {
                if (!Arrays.asList(techs).contains(tech)) {
                    all = false;
                    break;
                }
            }
            if (all) return true;
        }
        return false;
    }

    static boolean filterMatch(Intent intent, IntentFilter[] filters, boolean hasTechFilter) {
        if (filters == null) return !hasTechFilter;
        for (IntentFilter filter : filters) {
            if (filter != null && filter.match(null, intent, false, TAG) >= 0) return true;
        }
        return false;
    }
}
