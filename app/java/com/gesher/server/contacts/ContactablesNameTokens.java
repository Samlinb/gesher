/*
 * Copyright (C) 2009-2018 The Android Open Source Project
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server.contacts;

import android.content.ContentValues;
import android.database.Cursor;
import android.icu.text.Collator;
import android.provider.ContactsContract.CommonDataKinds.Nickname;
import android.provider.ContactsContract.CommonDataKinds.Organization;
import android.provider.ContactsContract.CommonDataKinds.StructuredName;
import android.provider.ContactsContract.FullNameStyle;
import android.provider.ContactsContract.PhoneticNameStyle;
import android.text.TextUtils;

import java.util.ArrayList;
import java.util.List;
import java.util.regex.Pattern;

/**
 * The name column of AOSP android-16.0.0_r4's SearchIndexManager, isolated to
 * Contactables. Tokenization, name normalization, index size and the fields
 * contributed by the three DataRowHandlers follow that implementation.
 *
 * Android's java.text collator delegates to android.icu. Use that implementation
 * directly with a fixed locale so the query and a whole index build share the
 * same collation even if the system locale changes during the operation.
 */
public final class ContactablesNameTokens {
    private static final Pattern FTS_TOKEN_SEPARATOR = Pattern.compile("[^\u0080-\uffff\\p{Alnum}_]");
    private static final int MAX_INDEX_LENGTH = 1024 * 10;
    private static final char[] HEX = "0123456789ABCDEF".toCharArray();

    private final Collator mCollator;
    private final NameSplitter mSplitter;
    private final NameLookupBuilder mNames;
    private final StringBuilder mIndex = new StringBuilder();
    private boolean mFull;

    public ContactablesNameTokens(LocaleSet locales) {
        mCollator = Collator.getInstance(locales.getPrimaryLocale());
        mCollator.setStrength(Collator.PRIMARY);
        mCollator.setDecomposition(Collator.CANONICAL_DECOMPOSITION);
        // Search tokenization does not use honorific dictionaries. The only
        // split performed by NameLookupBuilder is the upstream Korean split.
        mSplitter = new NameSplitter(null, null, null, null, locales.getPrimaryLocale());
        mNames = new NameLookupBuilder(mSplitter, ContactLocaleUtils.forLocales(locales));
    }

    /** SearchIndexManager.getFtsMatchQuery(..., UNSCOPED_NORMALIZING). */
    public String matchQuery(String filter) {
        StringBuilder result = new StringBuilder();
        for (String token : splitIntoFtsTokens(filter)) {
            if (result.length() != 0) result.append(' ');
            // Keep an empty normalized token (for example "_") as "*", just
            // as AOSP does. SQLite interprets the resulting MATCH expression.
            result.append(normalize(token)).append('*');
        }
        return result.toString();
    }

    public String build(Cursor rows) {
        mIndex.setLength(0);
        mFull = false;
        while (rows.moveToNext()) {
            String mimetype = value(rows, "mimetype");
            if (StructuredName.CONTENT_ITEM_TYPE.equals(mimetype)) {
                appendStructuredName(rows);
            } else if (Nickname.CONTENT_ITEM_TYPE.equals(mimetype)) {
                appendName(value(rows, Nickname.NAME));
            } else if (Organization.CONTENT_ITEM_TYPE.equals(mimetype)) {
                appendName(value(rows, Organization.TITLE));
                appendName(value(rows, Organization.COMPANY));
            }
        }
        return mIndex.toString();
    }

    private void appendStructuredName(Cursor row) {
        String display = value(row, StructuredName.DISPLAY_NAME);
        int styleColumn = row.getColumnIndexOrThrow(StructuredName.FULL_NAME_STYLE);
        int style = row.getInt(styleColumn);
        int phoneticStyleColumn = row.getColumnIndexOrThrow(StructuredName.PHONETIC_NAME_STYLE);
        int phoneticStyle = row.getInt(phoneticStyleColumn);
        ContentValues values = new ContentValues();
        boolean hasStructured = false;
        for (int i = 2; i <= 11; i++) {
            String column = "data" + i;
            String part = value(row, column);
            values.put(column, part);
            if (i <= 6 && !TextUtils.isEmpty(part)) hasStructured = true;
        }
        if (TextUtils.isEmpty(display)) {
            // Older Gesher databases may contain only the structured fields.
            // Derive the same joined display name AOSP derives when inserting
            // those fields, without changing their stored values.
            NameSplitter.Name name = new NameSplitter.Name();
            name.fromValues(values);
            name.fullNameStyle = FullNameStyle.UNDEFINED;
            name.phoneticNameStyle = PhoneticNameStyle.UNDEFINED;
            mSplitter.guessNameStyle(name);
            style = mSplitter.getAdjustedFullNameStyle(name.fullNameStyle);
            name.fullNameStyle = style;
            display = mSplitter.join(name, true, true);
            phoneticStyle = name.phoneticNameStyle;
        } else if (!hasStructured) {
            // AOSP's display-only insertion path splits the display value and
            // derives its styles even when a caller also supplied a style.
            NameSplitter.Name name = new NameSplitter.Name();
            mSplitter.split(name, display);
            style = name.fullNameStyle;
            phoneticStyle = PhoneticNameStyle.UNDEFINED;
        } else {
            if (row.isNull(styleColumn)) style = mSplitter.guessFullNameStyle(display);
            if (row.isNull(phoneticStyleColumn)) {
                NameSplitter.Name name = new NameSplitter.Name();
                name.fromValues(values);
                name.phoneticNameStyle = PhoneticNameStyle.UNDEFINED;
                mSplitter.guessNameStyle(name);
                phoneticStyle = name.phoneticNameStyle;
            }
        }
        mNames.appendToSearchIndex(this, display, mSplitter.getAdjustedFullNameStyle(style));

        String family = value(row, StructuredName.PHONETIC_FAMILY_NAME);
        String middle = value(row, StructuredName.PHONETIC_MIDDLE_NAME);
        String given = value(row, StructuredName.PHONETIC_GIVEN_NAME);
        if (!TextUtils.isEmpty(family) || !TextUtils.isEmpty(middle) || !TextUtils.isEmpty(given)) {
            StringBuilder joined = new StringBuilder();
            for (String part : new String[] {family, middle, given}) {
                if (!TextUtils.isEmpty(part)) {
                    appendName(part);
                    joined.append(part);
                }
            }
            String phonetic = joined.toString().trim();
            if (phoneticStyle == PhoneticNameStyle.UNDEFINED) {
                phoneticStyle = mSplitter.guessPhoneticNameStyle(phonetic);
            }
            appendName(phonetic);
            mNames.appendNameShorthandLookup(this, phonetic, phoneticStyle);
        }
    }

    /** SearchIndexManager.IndexBuilder.appendName. */
    public void appendName(String name) {
        if (TextUtils.isEmpty(name)) return;
        appendNameInternal(name);
        List<String> parts = splitIntoFtsTokens(name);
        if (parts.size() > 1) {
            for (String part : parts) appendNameInternal(part);
        }
    }

    private void appendNameInternal(String name) {
        if (mIndex.length() != 0) appendCapped(" ");
        appendCapped(normalize(name));
    }

    private void appendCapped(String value) {
        if (mFull || mIndex.length() + value.length() > MAX_INDEX_LENGTH) {
            mFull = true;
        } else {
            mIndex.append(value);
        }
    }

    /** NameNormalizer.normalize and Hex.encodeHex(..., true). */
    private String normalize(String name) {
        StringBuilder letters = new StringBuilder(name.length());
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            if (Character.isLetterOrDigit(c)) letters.append(c);
        }
        byte[] key = mCollator.getCollationKey(letters.toString()).toByteArray();
        int length = key.length;
        if (length > 0 && key[length - 1] == 0) length--;
        char[] encoded = new char[length * 2];
        for (int i = 0; i < length; i++) {
            int value = key[i] & 0xff;
            encoded[i * 2] = HEX[value >>> 4];
            encoded[i * 2 + 1] = HEX[value & 0x0f];
        }
        return new String(encoded);
    }

    private static List<String> splitIntoFtsTokens(String value) {
        ArrayList<String> result = new ArrayList<>();
        for (String token : FTS_TOKEN_SEPARATOR.split(value)) {
            if (!token.isEmpty()) result.add(token);
        }
        return result;
    }

    private static String value(Cursor row, String column) {
        return row.getString(row.getColumnIndexOrThrow(column));
    }
}
