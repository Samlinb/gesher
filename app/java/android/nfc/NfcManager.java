/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package android.nfc;

import android.content.Context;

/** {@code Context.NFC_SERVICE}: the device's {@link NfcAdapter}, null without NFC. */
public final class NfcManager {
    private final Context mContext;

    public NfcManager(Context context) {
        mContext = context;
    }

    public NfcAdapter getDefaultAdapter() {
        return mContext == null ? NfcAdapter.getDefaultAdapter()
                : NfcAdapter.getDefaultAdapter(mContext);
    }
}
