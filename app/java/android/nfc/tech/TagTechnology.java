/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package android.nfc.tech;

import android.nfc.Tag;

import java.io.Closeable;
import java.io.IOException;

/** Common interface of the tag technologies (Android's android.nfc.tech.TagTechnology). */
public interface TagTechnology extends Closeable {
    /** @hide */
    int NFC_A = 1;
    /** @hide */
    int NFC_B = 2;
    /** @hide */
    int ISO_DEP = 3;
    /** @hide */
    int NFC_F = 4;
    /** @hide */
    int NFC_V = 5;
    /** @hide */
    int NDEF = 6;
    /** @hide */
    int NDEF_FORMATABLE = 7;
    /** @hide */
    int MIFARE_CLASSIC = 8;
    /** @hide */
    int MIFARE_ULTRALIGHT = 9;
    /** @hide */
    int NFC_BARCODE = 10;

    Tag getTag();

    void connect() throws IOException;

    /** @hide */
    void reconnect() throws IOException;

    @Override
    void close() throws IOException;

    boolean isConnected();
}
