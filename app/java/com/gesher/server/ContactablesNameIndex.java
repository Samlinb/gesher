/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.database.Cursor;
import android.database.sqlite.SQLiteDatabase;
import android.provider.ContactsContract.CommonDataKinds.Nickname;
import android.provider.ContactsContract.CommonDataKinds.Organization;
import android.provider.ContactsContract.CommonDataKinds.StructuredName;

import com.gesher.server.contacts.ContactablesNameTokens;
import com.gesher.server.contacts.LocaleSet;

/** Derived FTS4 name index used only by data/contactables/filter. */
final class ContactablesNameIndex {
    private ContactablesNameTokens mTokens;
    private String mLocale;

    static void create(SQLiteDatabase db) {
        db.execSQL("CREATE VIRTUAL TABLE contactables_name_index USING fts4(name)");
        db.execSQL("CREATE TABLE contactables_name_dirty (contact_id INTEGER PRIMARY KEY)");
        db.execSQL("CREATE TABLE contactables_name_metadata (key TEXT PRIMARY KEY, value TEXT)");
        // Record source changes in the same transaction, including changes
        // later rolled back by applyBatch. A raw delete is recorded before its
        // data rows cascade, while the old contact_id is still available.
        for (String operation : new String[] {"INSERT", "UPDATE", "DELETE"}) {
            StringBuilder body = new StringBuilder();
            if (!operation.equals("INSERT")) body.append(markDataRow("old"));
            if (!operation.equals("DELETE")) body.append(markDataRow("new"));
            db.execSQL("CREATE TRIGGER contactables_name_data_" + operation.toLowerCase(java.util.Locale.ROOT)
                    + " AFTER " + operation + " ON data BEGIN " + body + " END");
        }
        for (String operation : new String[] {"INSERT", "UPDATE", "DELETE"}) {
            StringBuilder body = new StringBuilder();
            if (!operation.equals("INSERT")) body.append(markContact("old.contact_id"));
            if (!operation.equals("DELETE")) body.append(markContact("new.contact_id"));
            db.execSQL("CREATE TRIGGER contactables_name_raw_" + operation.toLowerCase(java.util.Locale.ROOT)
                    + (operation.equals("DELETE") ? " BEFORE " : " AFTER ") + operation
                    + " ON raw_contacts BEGIN " + body + " END");
        }
        db.execSQL("CREATE TRIGGER contactables_name_contact_delete AFTER DELETE ON contacts BEGIN "
                + "DELETE FROM contactables_name_index WHERE docid = old._id;"
                + "DELETE FROM contactables_name_dirty WHERE contact_id = old._id; END");
    }

    private static String markDataRow(String row) {
        return "INSERT OR IGNORE INTO contactables_name_dirty(contact_id) SELECT contact_id"
                + " FROM raw_contacts WHERE _id = " + row + ".raw_contact_id AND contact_id IS NOT NULL"
                + " AND NOT EXISTS (SELECT 1 FROM contactables_name_dirty WHERE contact_id = raw_contacts.contact_id);";
    }

    private static String markContact(String expression) {
        // Foreign-key actions may impose the enclosing statement's conflict
        // policy. Do not depend on OR IGNORE alone for repeated dirty IDs.
        return "INSERT OR IGNORE INTO contactables_name_dirty(contact_id) SELECT " + expression
                + " WHERE " + expression + " IS NOT NULL AND NOT EXISTS"
                + " (SELECT 1 FROM contactables_name_dirty WHERE contact_id = " + expression + ");";
    }

    /** Keep an existing index consistent with source rows before their commit. */
    void onMutation(SQLiteDatabase db) {
        // Before the first filtered query there cannot be a cursor depending
        // on this index. Its initial population can remain lazy.
        try (Cursor state = db.rawQuery("SELECT 1 FROM contactables_name_metadata WHERE key = 'locale'", null)) {
            if (!state.moveToFirst()) return;
        }
        prepare(db, "");
    }

    /** Called while the provider holds mDbLock, before executing the filter query. */
    String prepare(SQLiteDatabase db, String filter) {
        LocaleSet locales = LocaleSet.snapshot();
        String locale = locales.getPrimaryLocale().toLanguageTag() + ";" + locales.getAllLocales().toLanguageTags();
        if (!locale.equals(mLocale)) {
            mTokens = new ContactablesNameTokens(locales);
            mLocale = locale;
        }
        try (Cursor state = db.rawQuery("SELECT (SELECT value FROM contactables_name_metadata WHERE key = 'locale'),"
                + " EXISTS(SELECT 1 FROM contactables_name_dirty)", null)) {
            if (state.moveToFirst() && locale.equals(state.getString(0)) && state.getInt(1) == 0) {
                return mTokens.matchQuery(filter);
            }
        }
        db.beginTransaction();
        try {
            String indexedLocale = null;
            try (Cursor c = db.rawQuery("SELECT value FROM contactables_name_metadata WHERE key = 'locale'", null)) {
                if (c.moveToFirst()) indexedLocale = c.getString(0);
            }
            if (!locale.equals(indexedLocale)) {
                db.execSQL("DELETE FROM contactables_name_index");
                db.execSQL("DELETE FROM contactables_name_dirty");
                db.execSQL("INSERT INTO contactables_name_dirty(contact_id) SELECT _id FROM contacts WHERE is_user_profile = 0");
            }
            try (Cursor dirty = db.rawQuery("SELECT contact_id FROM contactables_name_dirty ORDER BY contact_id", null)) {
                while (dirty.moveToNext()) rebuildContact(db, dirty.getLong(0));
            }
            db.execSQL("DELETE FROM contactables_name_dirty");
            if (!locale.equals(indexedLocale)) {
                db.execSQL("INSERT OR REPLACE INTO contactables_name_metadata(key, value) VALUES ('locale', ?)",
                        new Object[] {locale});
            }
            db.setTransactionSuccessful();
        } finally {
            db.endTransaction();
        }
        return mTokens.matchQuery(filter);
    }

    private void rebuildContact(SQLiteDatabase db, long contactId) {
        db.execSQL("DELETE FROM contactables_name_index WHERE docid = ?", new Object[] {contactId});
        // Preserve SearchIndexManager's ordering and cap when a contact has
        // many contributed name rows: nickname, organization, structured name;
        // then is_super_primary and the data row id.
        String sql = "SELECT mimetypes.mimetype AS mimetype, data.data1, data.data2, data.data3,"
                + " data.data4, data.data5, data.data6, data.data7, data.data8, data.data9, data.data10, data.data11"
                + " FROM data JOIN mimetypes ON data.mimetype_id = mimetypes._id"
                + " JOIN raw_contacts ON data.raw_contact_id = raw_contacts._id"
                + " JOIN contacts ON raw_contacts.contact_id = contacts._id"
                + " WHERE contacts._id = ? AND contacts.is_user_profile = 0 AND raw_contacts.deleted = 0"
                + " AND mimetypes.mimetype IN (?, ?, ?)"
                + " ORDER BY CASE mimetypes.mimetype WHEN ? THEN -4 WHEN ? THEN -3 ELSE data.mimetype_id END,"
                + " data.is_super_primary, data._id";
        try (Cursor rows = db.rawQuery(sql, new String[] {Long.toString(contactId),
                StructuredName.CONTENT_ITEM_TYPE, Nickname.CONTENT_ITEM_TYPE, Organization.CONTENT_ITEM_TYPE,
                Nickname.CONTENT_ITEM_TYPE, Organization.CONTENT_ITEM_TYPE})) {
            String name = mTokens.build(rows);
            if (!name.isEmpty()) {
                db.execSQL("INSERT INTO contactables_name_index(docid, name) VALUES (?, ?)",
                        new Object[] {contactId, name});
            }
        }
    }
}
