/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package android.nfc;

import android.os.Parcel;
import android.os.Parcelable;

/**
 * A tag the PC's contactless reader found (docs/decisions/0099-nfc-reader-mode-over-pcsc.md).
 * Gesher delivers ISO-DEP cards (PC/SC Part 3 ISO/IEC 14443-4 cards and Calypso cards) as
 * {@code android.nfc.tech.IsoDep}, and nothing else: their PC/SC answer does not say
 * whether the card answered over Type A or Type B, so no NfcA/NfcB is claimed. The id is
 * what the reader reports for the card (its UID, or a Type B PUPI); it is empty when the
 * reader does not report one, never invented.
 *
 * <p>Only the process whose session delivered the tag can use it. A tag parceled within
 * that process (a foreground dispatch intent) finds its session again; elsewhere its
 * technologies fail to connect.
 */
public final class Tag implements Parcelable {
    private static final String[] TECH_NAMES = {
        null, "android.nfc.tech.NfcA", "android.nfc.tech.NfcB", "android.nfc.tech.IsoDep",
        "android.nfc.tech.NfcF", "android.nfc.tech.NfcV", "android.nfc.tech.Ndef",
        "android.nfc.tech.NdefFormatable", "android.nfc.tech.MifareClassic",
        "android.nfc.tech.MifareUltralight", "android.nfc.tech.NfcBarcode",
    };

    private final byte[] mId;
    private final int[] mTechList;
    private final String[] mTechStringList;
    private final long mSerial;
    private final byte[] mHistorical;  // ISO-DEP (PC/SC Part 3): the ATR's historical bytes
    private final long mGeneration;
    private final int mPid;
    private final transient NfcHost.Owner mOwner;
    private int mConnectedTechnology = -1;  // guarded by this

    Tag(byte[] id, int[] techList, long serial, byte[] historical, long generation,
            NfcHost.Owner owner) {
        this(id, techList, serial, historical, generation, android.os.Process.myPid(), owner);
    }

    private Tag(byte[] id, int[] techList, long serial, byte[] historical, long generation,
            int pid, NfcHost.Owner owner) {
        mId = id == null ? new byte[0] : id.clone();
        mTechList = techList.clone();
        mTechStringList = new String[techList.length];
        for (int i = 0; i < techList.length; i++) {
            int tech = techList[i];
            mTechStringList[i] = tech > 0 && tech < TECH_NAMES.length ? TECH_NAMES[tech] : null;
        }
        mSerial = serial;
        mHistorical = historical == null ? null : historical.clone();
        mGeneration = generation;
        mPid = pid;
        mOwner = owner;
    }

    /** The tag's identifier as the reader reports it; empty when it reports none. */
    public byte[] getId() {
        return mId.clone();
    }

    /** The technologies this tag supports, as {@code android.nfc.tech} class names. */
    public String[] getTechList() {
        return mTechStringList.clone();
    }

    /** @hide */
    public boolean hasTech(int tech) {
        for (int t : mTechList) {
            if (t == tech) return true;
        }
        return false;
    }

    /** @hide ISO-DEP: the historical bytes, or null when the card gave none Gesher can report. */
    public byte[] getHistoricalBytes() {
        return mHistorical == null ? null : mHistorical.clone();
    }

    /** @hide */
    public synchronized int getConnectedTechnology() {
        return mConnectedTechnology;
    }

    /** @hide Only one technology is connected at a time. */
    public synchronized boolean setConnectedTechnology(int technology) {
        if (mConnectedTechnology != -1) return false;
        mConnectedTechnology = technology;
        return true;
    }

    /** @hide */
    public synchronized void setTechnologyDisconnected() {
        mConnectedTechnology = -1;
    }

    /** @hide Whether the card is still in the field and held for this process. */
    public int present() {
        NfcHost.Owner owner = owner();
        return owner == null ? NfcHost.REMOVED_CARD : owner.present(mSerial);
    }

    /** @hide One APDU to the card: its answer, or null with status[0] the failure. */
    public byte[] transceive(byte[] command, int[] status) {
        NfcHost.Owner owner = owner();
        if (owner == null) {
            status[0] = NfcHost.REMOVED_CARD;
            return null;
        }
        return owner.transceive(mSerial, command, status);
    }

    /** @hide Whether this process's session delivered the tag. */
    public boolean isLocal() {
        return owner() != null;
    }

    private NfcHost.Owner owner() {
        if (mPid != android.os.Process.myPid()) return null;
        if (mOwner != null) return NfcHost.owner(mGeneration) == mOwner ? mOwner : null;
        return NfcHost.owner(mGeneration);
    }

    @Override
    public String toString() {
        StringBuilder sb = new StringBuilder("TAG: Tech [");
        for (int i = 0; i < mTechStringList.length; i++) {
            if (i > 0) sb.append(", ");
            sb.append(mTechStringList[i]);
        }
        return sb.append("]").toString();
    }

    @Override
    public int describeContents() {
        return 0;
    }

    @Override
    public void writeToParcel(Parcel dest, int flags) {
        dest.writeByteArray(mId);
        dest.writeIntArray(mTechList);
        dest.writeLong(mSerial);
        dest.writeByteArray(mHistorical);
        dest.writeLong(mGeneration);
        dest.writeInt(mPid);
    }

    public static final Creator<Tag> CREATOR = new Creator<Tag>() {
        @Override
        public Tag createFromParcel(Parcel in) {
            byte[] id = in.createByteArray();
            int[] techs = in.createIntArray();
            long serial = in.readLong();
            byte[] historical = in.createByteArray();
            long generation = in.readLong();
            int pid = in.readInt();
            return new Tag(id, techs == null ? new int[0] : techs, serial, historical, generation,
                    pid, null);
        }

        @Override
        public Tag[] newArray(int size) {
            return new Tag[size];
        }
    };
}
