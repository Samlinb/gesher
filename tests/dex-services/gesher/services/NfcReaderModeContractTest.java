/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.app.Activity;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.pm.PackageManager;
import android.nfc.NfcAdapter;
import android.nfc.NfcHost;
import android.nfc.Tag;
import android.nfc.TagLostException;
import android.nfc.cardemulation.CardEmulation;
import android.nfc.tech.IsoDep;
import android.os.Looper;
import android.os.Parcel;

import java.io.IOException;
import java.lang.reflect.Field;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

/**
 * NFC reader mode's Android contracts (docs/decisions/0099-nfc-reader-mode-over-pcsc.md)
 * over a backend that exists only in this test: the adapter without a reader, the NFC
 * permission, polling only for a resumed activity, IsoDep's connect/transceive/close and
 * its failures, tags lost when reader mode stops, and the in-process Tag parcel. The
 * production backend (com.gesher.server.WindowsNfc over winscard or the broker) is not
 * selectable here or anywhere else at run time; CI runners have no reader.
 */
public final class NfcReaderModeContractTest {
    private static int checks;

    private static void check(boolean condition, String name) {
        if (!condition) throw new AssertionError(name);
        checks++;
    }

    interface Operation {
        void run() throws Exception;
    }

    private static void expect(Class<? extends Throwable> type, Operation operation, String name) {
        try {
            operation.run();
        } catch (Throwable thrown) {
            if (type.isInstance(thrown)) {
                checks++;
                return;
            }
            throw new AssertionError(name + ": " + thrown, thrown);
        }
        throw new AssertionError(name + ": nothing thrown");
    }

    private static boolean await(java.util.function.BooleanSupplier condition) throws InterruptedException {
        for (int i = 0; i < 200; i++) {
            if (condition.getAsBoolean()) return true;
            Thread.sleep(10);
        }
        return condition.getAsBoolean();
    }

    // A card in the field of one reader: delivered once per session, T=1-like echo + 90 00.
    static final class FakeBackend implements NfcHost.Backend {
        volatile boolean enabled = true;
        volatile boolean present = true;
        volatile int openStatus = NfcHost.SUCCESS;
        // A transceive the broker answers with this instead (nfc_refusal.h's reasons).
        volatile int transceiveStatus = NfcHost.SUCCESS;
        volatile int type = NfcHost.CARD_ISO_DEP;
        volatile int lastFlags = -1;
        final AtomicInteger opens = new AtomicInteger();
        final AtomicInteger closes = new AtomicInteger();
        final List<byte[]> sent = Collections.synchronizedList(new ArrayList<>());
        static final long SERIAL = 7;
        static final byte[] ID = {1, 2, 3, 4};
        static final byte[] HISTORICAL = {0x11, 0x22, 0x33};

        @Override
        public boolean enabled() {
            return enabled;
        }

        @Override
        public NfcHost.Session open(int flags, int[] status) {
            lastFlags = flags;
            opens.incrementAndGet();
            if (openStatus != NfcHost.SUCCESS) {
                status[0] = openStatus;
                return null;
            }
            return new NfcHost.Session() {
                private boolean delivered;
                private volatile boolean closed;

                @Override
                public int next(int timeoutMs, long[] found, Object[] bytes) {
                    if (closed) return NfcHost.BROKER_LOST;
                    if (!present || delivered
                            || (flags & (NfcAdapter.FLAG_READER_NFC_A | NfcAdapter.FLAG_READER_NFC_B)) == 0) {
                        try {
                            Thread.sleep(Math.min(timeoutMs, 20));
                        } catch (InterruptedException e) {
                            Thread.currentThread().interrupt();
                        }
                        return NfcHost.TIMEOUT;
                    }
                    delivered = true;
                    found[0] = SERIAL;
                    found[1] = type;
                    bytes[0] = ID.clone();
                    bytes[1] = type == NfcHost.CARD_ISO_DEP ? HISTORICAL.clone() : null;
                    return NfcHost.SUCCESS;
                }

                @Override
                public byte[] transceive(long serial, byte[] command, int[] status) {
                    if (closed || serial != SERIAL || !present) {
                        status[0] = NfcHost.REMOVED_CARD;
                        return null;
                    }
                    if (command.length > 0 && command[0] == (byte) 0xFF) {
                        status[0] = NfcHost.INVALID_PARAMETER;  // nfc_reader.cc refuses class FF
                        return null;
                    }
                    if (transceiveStatus != NfcHost.SUCCESS) {
                        status[0] = transceiveStatus;
                        return null;
                    }
                    sent.add(command.clone());
                    status[0] = NfcHost.SUCCESS;
                    byte[] response = Arrays.copyOf(command, command.length + 2);
                    response[command.length] = (byte) 0x90;
                    return response;
                }

                @Override
                public int present(long serial) {
                    return !closed && serial == SERIAL && present ? NfcHost.SUCCESS : NfcHost.REMOVED_CARD;
                }

                @Override
                public void release(long serial) {
                }

                @Override
                public void close() {
                    if (!closed) {
                        closed = true;
                        closes.incrementAndGet();
                    }
                }
            };
        }
    }

    // A context whose app holds (or lacks) android.permission.NFC.
    static final class PermissionContext extends ContextWrapper {
        private final boolean mGranted;

        PermissionContext(boolean granted) {
            super(null);
            mGranted = granted;
        }

        @Override
        public int checkSelfPermission(String permission) {
            return mGranted && android.Manifest.permission.NFC.equals(permission)
                    ? PackageManager.PERMISSION_GRANTED : PackageManager.PERMISSION_DENIED;
        }
    }

    private static Activity activity(boolean granted, boolean resumed) throws Exception {
        Activity activity = new Activity();
        Field base = ContextWrapper.class.getDeclaredField("mBase");
        base.setAccessible(true);
        base.set(activity, new PermissionContext(granted));
        Field state = Activity.class.getDeclaredField("mResumed");
        state.setAccessible(true);
        state.setBoolean(activity, resumed);
        return activity;
    }

    private static void noHardware() {
        check(NfcAdapter.getDefaultAdapter(new ContextWrapper(null)) == null,
                "no android.hardware.nfc: no adapter");
        expect(IllegalArgumentException.class, () -> NfcAdapter.getDefaultAdapter(null), "null context");
        FakeBackend backend = new FakeBackend();
        NfcAdapter adapter = new NfcAdapter(null, backend);
        expect(UnsupportedOperationException.class, () -> CardEmulation.getInstance(adapter),
                "no card emulation behind a reader-mode adapter");
        check(adapter.isEnabled(), "enabled while the backend has a reader");
        backend.enabled = false;
        check(!adapter.isEnabled(), "disabled when the reader is gone");
        check(Tag.class.getConstructors().length == 0, "no public constructor fabricates a tag");
    }

    private static void permission() throws Exception {
        FakeBackend backend = new FakeBackend();
        NfcAdapter adapter = new NfcAdapter(null, backend);
        Activity denied = activity(false, true);
        expect(SecurityException.class, () -> adapter.enableReaderMode(denied, tag -> { },
                NfcAdapter.FLAG_READER_NFC_A, null), "reader mode needs android.permission.NFC");
        Thread.sleep(100);
        check(backend.opens.get() == 0, "no session without the permission");
        expect(NullPointerException.class, () -> adapter.enableReaderMode(null, tag -> { },
                NfcAdapter.FLAG_READER_NFC_A, null), "null activity");
    }

    private static void notResumed() throws Exception {
        FakeBackend backend = new FakeBackend();
        NfcAdapter adapter = new NfcAdapter(null, backend);
        Activity paused = activity(true, false);
        adapter.enableReaderMode(paused, tag -> { }, NfcAdapter.FLAG_READER_NFC_A, null);
        Thread.sleep(150);
        check(backend.opens.get() == 0, "no polling for an activity that is not resumed");
        adapter.disableReaderMode(paused);
        expect(NullPointerException.class, () -> adapter.enableForegroundDispatch(paused, null,
                null, null), "foreground dispatch needs an intent");
    }

    private static void readerMode() throws Exception {
        FakeBackend backend = new FakeBackend();
        NfcAdapter adapter = new NfcAdapter(null, backend);
        Activity activity = activity(true, true);
        AtomicReference<Tag> delivered = new AtomicReference<>();
        AtomicInteger deliveries = new AtomicInteger();
        adapter.enableReaderMode(activity, tag -> {
            delivered.set(tag);
            deliveries.incrementAndGet();
        }, NfcAdapter.FLAG_READER_NFC_B | NfcAdapter.FLAG_READER_NO_PLATFORM_SOUNDS, null);
        check(await(() -> delivered.get() != null), "tag delivered to the reader callback");
        check(backend.lastFlags == (NfcAdapter.FLAG_READER_NFC_B | NfcAdapter.FLAG_READER_NO_PLATFORM_SOUNDS),
                "the session polls with the app's flags");
        Tag tag = delivered.get();
        check(Arrays.equals(tag.getTechList(), new String[] {"android.nfc.tech.IsoDep"}),
                "IsoDep only: no NfcA/NfcB claimed");
        check(Arrays.equals(tag.getId(), FakeBackend.ID), "the reader's id");
        check(tag.toString().equals("TAG: Tech [android.nfc.tech.IsoDep]"), "Tag.toString");
        IsoDep isoDep = IsoDep.get(tag);
        check(isoDep != null && isoDep.getTag() == tag, "IsoDep.get");
        check(isoDep.getMaxTransceiveLength() == 261 && !isoDep.isExtendedLengthApduSupported(),
                "261 bytes, no extended length");
        check(Arrays.equals(isoDep.getHistoricalBytes(), FakeBackend.HISTORICAL)
                && isoDep.getHiLayerResponse() == null, "historical bytes, no ATTRIB answer");
        check(!isoDep.isConnected(), "not connected before connect()");
        expect(IllegalStateException.class, () -> isoDep.transceive(new byte[] {0, (byte) 0xA4, 4, 0}),
                "transceive before connect");
        isoDep.connect();
        check(isoDep.isConnected(), "connected");
        byte[] select = {0x00, (byte) 0xA4, 0x04, 0x00, 0x02, 0x3F, 0x00, 0x00};
        byte[] answer = isoDep.transceive(select);
        check(answer.length == select.length + 2 && answer[select.length] == (byte) 0x90,
                "the card's answer with its status word");
        int sent = backend.sent.size();
        expect(IOException.class, () -> isoDep.transceive(new byte[262]), "longer than 261 bytes");
        check(backend.sent.size() == sent, "an oversized APDU never reaches the reader");
        try {
            isoDep.transceive(new byte[] {(byte) 0xFF, (byte) 0xCA, 0, 0, 0});
            throw new AssertionError("class FF accepted");
        } catch (TagLostException lost) {
            throw new AssertionError("class FF reported as a lost tag");
        } catch (IOException refused) {
            checks++;
        }
        isoDep.setTimeout(5000);
        check(isoDep.getTimeout() == 5000, "the timeout the app set");
        isoDep.close();
        check(!isoDep.isConnected(), "closed");
        isoDep.connect();
        Thread.sleep(200);
        check(deliveries.get() == 1, "the card in the field is delivered once");

        // An in-process parcel (a foreground dispatch intent) resolves the same session.
        Parcel parcel = Parcel.obtain();
        try {
            tag.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            Tag copy = Tag.CREATOR.createFromParcel(parcel);
            check(Arrays.equals(copy.getId(), tag.getId())
                    && Arrays.equals(copy.getTechList(), tag.getTechList()), "tag parcel fields");
            IsoDep again = IsoDep.get(copy);
            isoDep.close();
            again.connect();
            check(again.transceive(select).length == select.length + 2, "the parceled tag works here");
            again.close();
        } finally {
            parcel.recycle();
        }
        isoDep.connect();

        // The broker ended the session with a reason (here: the app's window is not
        // Windows' foreground): the tag is lost, as with the policy's E_ACCESSDENIED.
        check(NfcHost.isRefusal(0x80040A09) && NfcHost.isRefusal(0x80040A01)
                && !NfcHost.isRefusal(0x80040A0A) && !NfcHost.isRefusal(NfcHost.ACCESS_DENIED),
                "refusal codes: nfc_refusal.h's range");
        backend.transceiveStatus = 0x80040A09;
        expect(TagLostException.class, () -> isoDep.transceive(select),
                "a broker's refusal reason: TagLostException");
        backend.transceiveStatus = NfcHost.SUCCESS;
        isoDep.close();
        isoDep.connect();

        backend.present = false;
        expect(TagLostException.class, () -> isoDep.transceive(select), "removed card: TagLostException");
        check(!isoDep.isConnected(), "removed card: not connected");
        backend.present = true;

        adapter.disableReaderMode(activity);
        check(await(() -> backend.closes.get() == 1), "disabling reader mode ends the session");
        expect(TagLostException.class, () -> isoDep.transceive(select), "a stopped session's tag is lost");
        expect(IOException.class, () -> IsoDep.get(tag).connect(), "a stopped session's tag cannot connect");
    }

    private static void otherProcessTag() throws Exception {
        Parcel parcel = Parcel.obtain();
        try {
            parcel.writeByteArray(new byte[] {9, 9});
            parcel.writeIntArray(new int[] {3});
            parcel.writeLong(1);
            parcel.writeByteArray(null);
            parcel.writeLong(1);
            parcel.writeInt(android.os.Process.myPid() + 1);
            parcel.setDataPosition(0);
            Tag foreign = Tag.CREATOR.createFromParcel(parcel);
            IsoDep isoDep = IsoDep.get(foreign);
            check(isoDep != null, "a foreign tag still names IsoDep");
            expect(IOException.class, isoDep::connect, "another process's tag does not connect here");
        } finally {
            parcel.recycle();
        }
    }

    private static void calypsoAndFlags() throws Exception {
        FakeBackend backend = new FakeBackend();
        backend.type = NfcHost.CARD_CALYPSO;
        NfcAdapter adapter = new NfcAdapter(null, backend);
        Activity activity = activity(true, true);
        AtomicReference<Tag> delivered = new AtomicReference<>();
        adapter.enableReaderMode(activity, delivered::set, NfcAdapter.FLAG_READER_NFC_A, null);
        check(await(() -> delivered.get() != null), "Calypso card delivered");
        check(IsoDep.get(delivered.get()).getHistoricalBytes() == null,
                "Calypso: no historical bytes (the reader's answer is no ATS)");
        adapter.disableReaderMode(activity);
        check(await(() -> backend.closes.get() == 1), "Calypso session ended");

        FakeBackend fOnly = new FakeBackend();
        NfcAdapter other = new NfcAdapter(null, fOnly);
        AtomicReference<Tag> none = new AtomicReference<>();
        other.enableReaderMode(activity, none::set, NfcAdapter.FLAG_READER_NFC_F, null);
        Thread.sleep(200);
        check(none.get() == null, "NFC-F only: no tag");
        other.disableReaderMode(activity);
    }

    private static void refusedSession() throws Exception {
        FakeBackend backend = new FakeBackend();
        backend.openStatus = NfcHost.ACCESS_DENIED;
        NfcAdapter adapter = new NfcAdapter(null, backend);
        Activity activity = activity(true, true);
        AtomicReference<Tag> delivered = new AtomicReference<>();
        adapter.enableReaderMode(activity, delivered::set, NfcAdapter.FLAG_READER_NFC_A, null);
        check(await(() -> backend.opens.get() >= 1), "session asked for");
        Thread.sleep(100);
        check(delivered.get() == null, "a refused session delivers nothing");
        adapter.disableReaderMode(activity);
    }

    private static void features() {
        try {
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features = new android.util.ArrayMap<>();
            com.gesher.server.PackageManagerService.addNfcFeatures(features, -1);
            com.gesher.server.PackageManagerService.addNfcFeatures(features, 0);
            check(features.isEmpty(), "no reader counted as NFC, or unknown: no NFC feature");
            com.gesher.server.PackageManagerService.addNfcFeatures(features, 1);
            check(features.containsKey(PackageManager.FEATURE_NFC)
                    && !features.containsKey(PackageManager.FEATURE_NFC_HOST_CARD_EMULATION),
                    "a counted reader: android.hardware.nfc only, no card emulation");
        } catch (LinkageError hostOnly) {
            // The host run of this fixture has no PackageManagerService; ART does.
            System.out.println("NfcReaderModeContractTest: feature checks need Gesher's runtime");
        }
    }

    public static void main(String[] args) throws Exception {
        try {
            System.loadLibrary("android_runtime");
        } catch (UnsatisfiedLinkError hostOnly) {
            // The host run uses Parcel without natives.
        }
        if (Looper.myLooper() == null) Looper.prepare();  // Activity's Handler
        noHardware();
        permission();
        notResumed();
        readerMode();
        otherProcessTag();
        calypsoAndFlags();
        refusedSession();
        features();
        System.out.println("NfcReaderModeContractTest all passed: " + checks + " checks");
    }
}
