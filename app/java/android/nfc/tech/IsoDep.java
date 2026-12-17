/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package android.nfc.tech;

import android.nfc.NfcHost;
import android.nfc.Tag;
import android.nfc.TagLostException;

import java.io.IOException;

/**
 * ISO-DEP (ISO/IEC 14443-4) on a tag the PC's contactless reader found
 * (docs/decisions/0099-nfc-reader-mode-over-pcsc.md): APDUs go to the card through the
 * PC/SC reader and its answer, data and status word, comes back. Over a T=0 link Gesher
 * carries the APDU as ISO/IEC 7816-3 does (GET RESPONSE for 61xx, the length 6Cxx names),
 * so the app receives the whole answer an ISO-DEP link gives. Commands the reader rather
 * than the card would execute (class byte FF) and APDUs longer than 261 bytes are refused
 * with an IOException; extended-length APDUs are not supported.
 *
 * <p>The transceive timeout is the reader's: PC/SC gives no portable way to bound one
 * exchange, so {@link #setTimeout} records the value for {@link #getTimeout} and
 * Gesher imposes no limit of its own (0 until the app sets one).
 */
public final class IsoDep implements TagTechnology {
    private final Tag mTag;
    private boolean mConnected;
    private int mTimeout;

    /** The IsoDep of {@code tag}, or null when it has none. */
    public static IsoDep get(Tag tag) {
        if (tag == null || !tag.hasTech(TagTechnology.ISO_DEP)) return null;
        return new IsoDep(tag);
    }

    /** @hide */
    public IsoDep(Tag tag) {
        mTag = tag;
    }

    @Override
    public Tag getTag() {
        return mTag;
    }

    @Override
    public void connect() throws IOException {
        if (!mTag.isLocal()) throw new IOException("Tag is not available to this process");
        if (mTag.present() != NfcHost.SUCCESS) throw new IOException();
        if (!mConnected && !mTag.setConnectedTechnology(TagTechnology.ISO_DEP)) {
            throw new IOException("Only one TagTechnology can be connected at a time.");
        }
        mConnected = true;
    }

    /** @hide */
    @Override
    public void reconnect() throws IOException {
        if (!mConnected) throw new IllegalStateException("Technology not connected yet");
        if (mTag.present() != NfcHost.SUCCESS) {
            mConnected = false;
            mTag.setTechnologyDisconnected();
            throw new IOException();
        }
    }

    @Override
    public void close() throws IOException {
        // The card stays this session's tag while it is in the field, as on Android.
        if (mConnected) mTag.setTechnologyDisconnected();
        mConnected = false;
    }

    /** Whether connect() succeeded and the card is still in the field. */
    @Override
    public boolean isConnected() {
        return mConnected && mTag.present() == NfcHost.SUCCESS;
    }

    /**
     * One APDU to the card; its answer (data and SW1 SW2) back.
     *
     * @throws TagLostException when the card left the field or its session ended
     * @throws IOException when the APDU is refused (too long, class FF) or the reader failed
     */
    public byte[] transceive(byte[] data) throws IOException {
        if (!mConnected || mTag.getConnectedTechnology() != TagTechnology.ISO_DEP) {
            throw new IllegalStateException("Call connect() first!");
        }
        if (data == null) throw new NullPointerException("data");
        if (data.length > getMaxTransceiveLength()) {
            throw new IOException("Transceive length exceeds supported maximum");
        }
        int[] status = new int[1];
        byte[] response = mTag.transceive(data, status);
        if (status[0] == NfcHost.SUCCESS && response != null) return response;
        switch (status[0]) {
            case NfcHost.REMOVED_CARD:
            case NfcHost.RESET_CARD:
            case NfcHost.NO_SMARTCARD:
            case NfcHost.BROKER_LOST:
            case NfcHost.ACCESS_DENIED:
                throw new TagLostException("Tag was lost.");
            default:
                // The broker ended the session for a reason of its own: the tag is gone.
                if (NfcHost.isRefusal(status[0])) throw new TagLostException("Tag was lost.");
                throw new IOException("Transceive failed");
        }
    }

    public int getMaxTransceiveLength() {
        return NfcHost.MAX_TRANSCEIVE_LENGTH;
    }

    /** Records the timeout; the reader's own timing applies (see the class comment). */
    public void setTimeout(int timeout) {
        if (timeout < 0) throw new IllegalArgumentException("The supplied timeout is not valid");
        mTimeout = timeout;
    }

    public int getTimeout() {
        return mTimeout;
    }

    /**
     * The historical bytes of a PC/SC Part 3 ISO-DEP card's answer; null for a Calypso
     * card, whose reader answer carries no ATS.
     */
    public byte[] getHistoricalBytes() {
        return mTag.getHistoricalBytes();
    }

    /** Null: the reader does not report an ATTRIB answer. */
    public byte[] getHiLayerResponse() {
        return null;
    }

    public boolean isExtendedLengthApduSupported() {
        return false;
    }
}
